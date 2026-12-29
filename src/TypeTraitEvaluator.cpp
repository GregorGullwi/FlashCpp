#include "TypeTraitEvaluator.h"

#include <algorithm>
#include <ranges>
#include <unordered_set>
#include <vector>

#include "CanonicalConstructorSelection.h"
#include "CanonicalTypeAdapter.h"
#include "ExpressionStructure.h"
#include "FlatHashTable.h"
#include "FrontendContext.h"
#include "MigrationStats.h"
#include "OverloadResolution.h"
#include "SemanticAnalysis.h"
#include "StructHierarchyWalk.h"
#include "CanonicalShapeTelemetry.h"
#include "StructInfoSet.h"
#include "TypeVisitSets.h"

// Canonical probe shared with overload resolution. Defined here because this
// unit can include both OverloadResolution.h and the constructor-selection
// service without creating a header cycle. The answer is deliberately a
// yes/no/existence triple, and the selected canonical constructor identity is
// reported so the caller can record which constructor the conversion sequence
// contains. Two different converting constructors stay unordered: the identity
// only lets [over.ics.rank]/3.3 compare the second standard conversion
// sequences of sequences that share this constructor.
std::optional<bool> tryHasCanonicalImplicitConvertingConstructorForArgument(const TypeSpecifierNode& target_type,
	const TypeSpecifierNode& source_type, const ASTNode* argument_node, UserDefinedConversionIdentity* selected_identity) {
	FrontendContext& context = requireFrontendContext();
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_target = target_type;
	TypeSpecifierNode canonical_source = source_type;
	tryBindPublishedTypeEntity(canonical_target);
	tryBindPublishedTypeEntity(canonical_source);
	const CanonicalTypeImport target_import = importCanonicalTypeWithClassFallback(table, canonical_target);
	const CanonicalTypeImport source_import = importCanonicalTypeWithClassFallback(table, canonical_source);
	if (target_import.status != CanonicalTypeImportStatus::Supported || source_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const TypeId target_class = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, target_import.type)).first;
	const CanonicalTypeKind target_kind = table.node(target_class).kind;
	if (target_kind != CanonicalTypeKind::Record && target_kind != CanonicalTypeKind::TemplateSpecialization) {
		return false;
	}
	if (!table.hasRecordConstructors(target_class)) {
		return std::nullopt;
	}
	const ValueCategory source_value_category = table.node(source_import.type).kind == CanonicalTypeKind::LValueReference
		? ValueCategory::LValue
		: ValueCategory::PRValue;
	const bool is_null_pointer_constant = argument_node != nullptr && isIntegerLiteralZeroNullPointerConstant(*argument_node) &&
		(source_type.category() == TypeCategory::Nullptr || isIntegralType(source_type.category()));
	const CanonicalConstructorArgument argument{source_import.type, source_value_category, is_null_pointer_constant, CanonicalDefaultException::Unknown};
	const CanonicalConstructorSelection selection = selectCanonicalConstructor(table, target_class,
		std::span<const CanonicalConstructorArgument>(&argument, 1), CanonicalConstructorSelectionPolicy::AllowUserDefinedArgumentConversion |
			CanonicalConstructorSelectionPolicy::ExistenceOnly);
	if (selection.status == CanonicalConstructorSelectionStatus::Selected) {
		// The published declaration key must outlive this probe's import
		// transaction, which would otherwise roll it back on return.
		transaction.commit();
		if (selected_identity != nullptr) {
			selected_identity->owner = target_class;
			const TypeId declaration = tryMakeCanonicalConstructorDeclarationKey(table, target_class, selection.constructor_index);
			if (declaration) {
				selected_identity->kind = UserDefinedConversionIdentity::Kind::CanonicalConstructor;
				selected_identity->declaration = declaration;
			} else {
				// No canonical parameter shape: use the same within-snapshot
				// index the declaration bridge reports for this schema entry.
				if (selection.constructor_index >= kInvalidUserDefinedConversionOrdinal) {
					throw InternalError("canonical constructor index does not fit the conversion identity");
				}
				selected_identity->kind = UserDefinedConversionIdentity::Kind::CompatibilityConstructor;
				selected_identity->ordinal = static_cast<uint32_t>(selection.constructor_index);
			}
		}
		return true;
	}
	if (selection.status == CanonicalConstructorSelectionStatus::Unknown) {
		return std::nullopt;
	}
	return false;
}

namespace TypeTraitEval {

inline bool isScalarType(TypeCategory cat, bool is_reference, size_t pointer_depth) {
	if (is_reference)
		return false;
	if (pointer_depth > 0)
		return true;	 // Pointers are scalar
	return (cat == TypeCategory::Bool || cat == TypeCategory::Char || cat == TypeCategory::Short ||
			cat == TypeCategory::Int || cat == TypeCategory::Long || cat == TypeCategory::LongLong ||
			cat == TypeCategory::UnsignedChar || cat == TypeCategory::UnsignedShort ||
			cat == TypeCategory::UnsignedInt || cat == TypeCategory::UnsignedLong ||
			cat == TypeCategory::UnsignedLongLong || cat == TypeCategory::Float ||
			cat == TypeCategory::Double || cat == TypeCategory::LongDouble ||
			cat == TypeCategory::WChar || cat == TypeCategory::Char8 ||
			cat == TypeCategory::Char16 || cat == TypeCategory::Char32 ||
			cat == TypeCategory::Enum ||
			cat == TypeCategory::Nullptr || cat == TypeCategory::MemberObjectPointer ||
			cat == TypeCategory::MemberFunctionPointer);
}

inline bool isIntegral(TypeCategory cat) {
	return (cat == TypeCategory::Bool || cat == TypeCategory::Char ||
			cat == TypeCategory::UnsignedChar || cat == TypeCategory::Short ||
			cat == TypeCategory::UnsignedShort || cat == TypeCategory::Int ||
			cat == TypeCategory::UnsignedInt || cat == TypeCategory::Long ||
			cat == TypeCategory::UnsignedLong || cat == TypeCategory::LongLong ||
			cat == TypeCategory::UnsignedLongLong ||
			cat == TypeCategory::WChar || cat == TypeCategory::Char8 ||
			cat == TypeCategory::Char16 || cat == TypeCategory::Char32);
}

inline bool isFloatingPoint(TypeCategory cat) {
	return (cat == TypeCategory::Float || cat == TypeCategory::Double || cat == TypeCategory::LongDouble);
}

// Compatibility adapters. The signedness of a type is decided once, from its
// canonical builtin; these project a flat category onto the builtin that decides
// it so the legacy path cannot restate the policy. The projection is only used
// where a canonical import is unavailable.
inline bool isSigned(TypeCategory cat) {
	const std::optional<CanonicalBuiltinKind> builtin =
		canonicalBuiltinForSignedness(cat);
	return builtin.has_value() && canonicalBuiltinIsSigned(*builtin);
}

inline bool isUnsigned(TypeCategory cat) {
	const std::optional<CanonicalBuiltinKind> builtin =
		canonicalBuiltinForSignedness(cat);
	return builtin.has_value() && canonicalBuiltinIsUnsigned(*builtin);
}

} // namespace TypeTraitEval
std::optional<TypeId> tryCanonicalDefaultLiteralType(CanonicalTypeTable& table, const ASTNode& initializer);

bool isCanonicalNothrowLiteralExpression(const ASTNode& initializer) {
	const ExpressionNode* expression = initializer.get_if<ExpressionNode>();
	while (expression != nullptr) {
		if (const NumericLiteralNode* literal = std::get_if<NumericLiteralNode>(expression)) {
			return isArithmeticType(literal->type());
		}
		if (std::holds_alternative<BoolLiteralNode>(*expression)) {
			return true;
		}
		const UnaryOperatorNode* unary = std::get_if<UnaryOperatorNode>(expression);
		if (unary == nullptr || (unary->op() != "+" && unary->op() != "-")) {
			return false;
		}
		expression = unary->get_operand().get_if<ExpressionNode>();
	}
	return false;
}

// A class-typed default may be a constructor call that sema has not resolved
// yet. Resolve it from the constructed class's published schema when every
// argument is a scalar literal and exactly one public non-explicit constructor
// with a scalar parameter is viable. A null result leaves the exception fact
// unknown.
std::optional<bool> tryCanonicalConstructorCallDefaultNoexcept(CanonicalTypeTable& table, const ConstructorCallNode& call) {
	const std::optional<TypeId> imported = tryImportSupportedCanonicalWithClassFallback(table, call.type_node(), CanonicalTypeImportContext::Exact);
	if (!imported.has_value() || !table.hasRecordConstructors(*imported)) {
		return std::nullopt;
	}
	const auto& arguments = call.arguments();
	std::vector<CanonicalConstructorArgument> selection_arguments;
	selection_arguments.reserve(arguments.size());
	for (const ASTNode& argument : arguments) {
		const std::optional<TypeId> argument_type = tryCanonicalDefaultLiteralType(table, argument);
		const CanonicalDefaultException exception = isCanonicalNothrowLiteralExpression(argument)
			? CanonicalDefaultException::Nothrow
			: CanonicalDefaultException::Unknown;
		selection_arguments.push_back({argument_type.value_or(TypeId{}), ValueCategory::PRValue, false, exception});
	}
	const CanonicalConstructorSelection selection = selectCanonicalConstructor(
		table, *imported, selection_arguments,
		CanonicalConstructorSelectionPolicy::RequireCompleteSchema |
			CanonicalConstructorSelectionPolicy::LiteralArgumentsOnly |
			CanonicalConstructorSelectionPolicy::AllowUserDefinedArgumentConversion |
			CanonicalConstructorSelectionPolicy::AllowEllipsis);
	if (selection.status == CanonicalConstructorSelectionStatus::Unknown) {
		return std::nullopt;
	}
	if (selection.status == CanonicalConstructorSelectionStatus::NoMatch) {
		return selection.saw_known_throwing_candidate ? std::optional<bool>(false) : std::nullopt;
	}
	if (selection.saw_known_throwing_candidate && selection.selected_uses_class_parameter) {
		return std::nullopt;
	}
	if (!selection.is_noexcept || selection.omitted_defaults_known_throwing) {
		return false;
	}
	if (selection.omitted_default_count > 0 && !selection.omitted_defaults_nothrow) {
		return std::nullopt;
	}
	return true;
}

// A call default is nothrow when the resolved target is noexcept, its return
// type has no user-defined conversion, and every argument is a scalar literal.
bool isCanonicalNothrowCallDefault(const CallExprNode& call) {
	const FunctionDeclarationNode* function = call.callee().function_declaration_or_null();
	if (function == nullptr || !function->is_noexcept()) {
		return false;
	}
	const ASTNode& return_type_node = function->decl_node().type_node();
	if (!return_type_node.is<TypeSpecifierNode>() || is_struct_type(return_type_node.as<TypeSpecifierNode>().category())) {
		return false;
	}
	for (const ASTNode& argument : call.arguments()) {
		if (!isCanonicalNothrowLiteralExpression(argument)) {
			return false;
		}
	}
	return true;
}

// Prove both literal evaluation and builtin arithmetic parameter initialization.
// A class-typed default may also be a fully specified call to a noexcept
// constructor whose scalar literal arguments and destructor are nothrow.
// Other expressions and parameter families leave the exception fact unknown.
bool isCanonicalNothrowLiteralDefault(CanonicalTypeTable& table, TypeId parameter_type, const ASTNode& initializer) {
	TypeId parameter_type_without_reference = table.withoutTopLevelQualifiers(parameter_type);
	while (table.node(parameter_type_without_reference).kind == CanonicalTypeKind::LValueReference ||
		table.node(parameter_type_without_reference).kind == CanonicalTypeKind::RValueReference) {
		parameter_type_without_reference = table.withoutTopLevelQualifiers(table.node(parameter_type_without_reference).child);
	}
	const CanonicalTypeNode parameter = table.node(parameter_type_without_reference);
	const ExpressionNode* expression = initializer.get_if<ExpressionNode>();
	if (!isCanonicalClassTypeKind(parameter.kind) && expression != nullptr) {
		if (const CallExprNode* call = std::get_if<CallExprNode>(expression)) {
			return isCanonicalNothrowCallDefault(*call);
		}
	}
	if (parameter.kind == CanonicalTypeKind::Pointer) {
		if (expression == nullptr) {
			return false;
		}
		const NumericLiteralNode* literal = std::get_if<NumericLiteralNode>(expression);
		if (literal == nullptr) {
			return false;
		}
		const NumericLiteralValue value = literal->value();
		const auto* integral_value = std::get_if<unsigned long long>(&value);
		return integral_value != nullptr && *integral_value == 0;
	}
	if (isCanonicalClassTypeKind(parameter.kind)) {
		if (expression == nullptr || !table.hasRecordProperties(parameter_type_without_reference) ||
			!hasCanonicalRecordFact(table.recordProperties(parameter_type_without_reference).facts, CanonicalRecordFacts::NothrowDestructible)) {
			return false;
		}
		const ConstructorCallNode* constructor_call = std::get_if<ConstructorCallNode>(expression);
		if (constructor_call == nullptr) {
			return false;
		}
		const ConstructorDeclarationNode* constructor = constructor_call->resolved_constructor();
		if (constructor == nullptr) {
			return tryCanonicalConstructorCallDefaultNoexcept(table, *constructor_call).value_or(false);
		}
		if (!constructor->is_noexcept()) {
			return false;
		}
		const std::span<const ASTNode> parameters = constructor->parameter_nodes();
		const auto& arguments = constructor_call->arguments();
		if (arguments.size() != parameters.size()) {
			return false;  // omitted nested defaults may throw independently
		}
		for (size_t index = 0; index < arguments.size(); ++index) {
			if (!parameters[index].is<DeclarationNode>()) {
				return false;
			}
			const TypeSpecifierNode& nested_parameter = parameters[index].as<DeclarationNode>().type_specifier_node();
			if (is_struct_type(nested_parameter.category()) || !isCanonicalNothrowLiteralExpression(arguments[index])) {
				return false;
			}
		}
		return true;
	}
	if (parameter.kind != CanonicalTypeKind::Builtin || parameter.builtin == CanonicalBuiltinKind::Void ||
		parameter.builtin == CanonicalBuiltinKind::Nullptr || parameter.builtin == CanonicalBuiltinKind::Count) {
		return false;
	}
	return isCanonicalNothrowLiteralExpression(initializer);
}

// Read-only expression-fact lookup for recursive default analysis. A known
// throwing fact short-circuits deeper operator and call analysis; a nothrow
// fact settles the expression without re-walking its operands.
CanonicalDefaultException cachedExpressionExceptionFact(CanonicalTypeTable& table, const ASTNode& expression) {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr || !expression.is<ExpressionNode>()) {
		return CanonicalDefaultException::Unknown;
	}
	return table.expressionExceptionFact(context->dependentExpressions().intern(expression));
}

// Prove a default expression can throw when its call target is known not to be
// noexcept. Unresolved targets stay unknown so the compatibility path is not
// made less accurate for constructors whose defaults cannot yet be classified.
bool isCanonicalKnownThrowingDefault(CanonicalTypeTable& table, const ASTNode& initializer) {
	if (const CanonicalDefaultException cached = cachedExpressionExceptionFact(table, initializer);
		cached != CanonicalDefaultException::Unknown) {
		return cached == CanonicalDefaultException::KnownThrowing;
	}
	if (initializer.is<InitializerListNode>()) {
		for (const ASTNode& element : initializer.as<InitializerListNode>().initializers()) {
			if (isCanonicalKnownThrowingDefault(table, element)) {
				return true;
			}
		}
		return false;
	}
	const ExpressionNode* expression = initializer.get_if<ExpressionNode>();
	if (expression == nullptr) {
		return false;
	}
	if (std::holds_alternative<ThrowExpressionNode>(*expression) || std::holds_alternative<NewExpressionNode>(*expression)) {
		return true;
	}
	if (const CallExprNode* call = std::get_if<CallExprNode>(expression)) {
		const FunctionDeclarationNode* function = call->callee().function_declaration_or_null();
		if (function != nullptr && !function->is_noexcept()) {
			return true;
		}
		if (function == nullptr && call->call_kind() == CalleeKind::IndirectCall) {
			return true;
		}
		for (const ASTNode& argument : call->arguments()) {
			if (isCanonicalKnownThrowingDefault(table, argument)) {
				return true;
			}
		}
		return false;
	}
	if (const ConstructorCallNode* constructor_call = std::get_if<ConstructorCallNode>(expression)) {
		const ConstructorDeclarationNode* constructor = constructor_call->resolved_constructor();
		if (constructor != nullptr) {
			if (!constructor->is_noexcept()) {
				return true;
			}
		} else {
			const std::optional<TypeId> constructed = tryImportSupportedCanonicalWithClassFallback(
				table, constructor_call->type_node(), CanonicalTypeImportContext::Exact);
			if (constructed.has_value() && table.hasRecordProperties(*constructed) &&
				!hasCanonicalRecordFact(table.recordProperties(*constructed).facts, CanonicalRecordFacts::NothrowDestructible)) {
				return true;
			}
			if (const std::optional<bool> noexcept_result = tryCanonicalConstructorCallDefaultNoexcept(table, *constructor_call);
				noexcept_result.has_value() && !*noexcept_result) {
				return true;
			}
		}
		for (const ASTNode& argument : constructor_call->arguments()) {
			if (isCanonicalKnownThrowingDefault(table, argument)) {
				return true;
			}
		}
		return false;
	}
	if (const BinaryOperatorNode* binary = std::get_if<BinaryOperatorNode>(expression)) {
		if (const StructMemberFunction* member = binary->resolved_member_operator_overload();
			member != nullptr && member->function_decl.is<FunctionDeclarationNode>() && !member->function_decl.as<FunctionDeclarationNode>().is_noexcept()) {
			return true;
		}
		if (const FunctionDeclarationNode* function = binary->resolved_free_function_operator_overload();
			function != nullptr && !function->is_noexcept()) {
			return true;
		}
		return isCanonicalKnownThrowingDefault(table, binary->get_lhs()) || isCanonicalKnownThrowingDefault(table, binary->get_rhs());
	}
	if (const UnaryOperatorNode* unary = std::get_if<UnaryOperatorNode>(expression)) {
		const FunctionDeclarationNode* function = unary->resolved_arithmetic_operator();
		if (function != nullptr && !function->is_noexcept()) {
			return true;
		}
		return isCanonicalKnownThrowingDefault(table, unary->get_operand());
	}
	if (const MemberAccessNode* member_access = std::get_if<MemberAccessNode>(expression)) {
		return isCanonicalKnownThrowingDefault(table, member_access->object());
	}
	if (const PointerToMemberAccessNode* member_access = std::get_if<PointerToMemberAccessNode>(expression)) {
		return isCanonicalKnownThrowingDefault(table, member_access->object()) || isCanonicalKnownThrowingDefault(table, member_access->member_pointer());
	}
	if (const ArraySubscriptNode* subscript = std::get_if<ArraySubscriptNode>(expression)) {
		return isCanonicalKnownThrowingDefault(table, subscript->array_expr()) || isCanonicalKnownThrowingDefault(table, subscript->index_expr());
	}
	if (const InitializerListConstructionNode* construction = std::get_if<InitializerListConstructionNode>(expression)) {
		for (const ASTNode& element : construction->elements()) {
			if (isCanonicalKnownThrowingDefault(table, element)) {
				return true;
			}
		}
		return false;
	}
	if (const TernaryOperatorNode* ternary = std::get_if<TernaryOperatorNode>(expression)) {
		return isCanonicalKnownThrowingDefault(table, ternary->condition()) || isCanonicalKnownThrowingDefault(table, ternary->true_expr()) ||
			isCanonicalKnownThrowingDefault(table, ternary->false_expr());
	}
	return false;
}

CanonicalDefaultException canonicalExpressionExceptionFact(CanonicalTypeTable& table, const ASTNode& expression) {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr || !expression.is<ExpressionNode>()) {
		return CanonicalDefaultException::Unknown;
	}
	const ExprId identity = context->dependentExpressions().intern(expression);
	const CanonicalDefaultException cached = table.expressionExceptionFact(identity);
	if (cached != CanonicalDefaultException::Unknown) {
		return cached;
	}
	CanonicalDefaultException fact = CanonicalDefaultException::Unknown;
	if (isCanonicalNothrowLiteralExpression(expression)) {
		fact = CanonicalDefaultException::Nothrow;
	} else if (isCanonicalKnownThrowingDefault(table, expression)) {
		fact = CanonicalDefaultException::KnownThrowing;
	}
	if (fact != CanonicalDefaultException::Unknown) {
		table.publishExpressionExceptionFact(identity, fact);
	}
	return fact;
}

std::optional<TypeId> tryCanonicalDefaultLiteralType(CanonicalTypeTable& table, const ASTNode& initializer) {
	const ExpressionNode* expression = initializer.get_if<ExpressionNode>();
	if (expression == nullptr) {
		return std::nullopt;
	}
	if (const NumericLiteralNode* literal = std::get_if<NumericLiteralNode>(expression)) {
		const std::optional<CanonicalBuiltinKind> builtin = canonicalBuiltinForSignedness(literal->type());
		if (builtin.has_value()) {
			return table.builtin(*builtin);
		}
		return std::nullopt;
	}
	if (std::holds_alternative<BoolLiteralNode>(*expression)) {
		return table.builtin(CanonicalBuiltinKind::Bool);
	}
	return std::nullopt;
}

// A class-typed default parameter performs an implicit conversion during
// parameter initialization. If a simple literal selects one canonical
// constructor and that constructor is not noexcept, the default is known to
// throw independently of the enclosing constructor's exception specification.
bool isCanonicalKnownThrowingConversionDefault(CanonicalTypeTable& table, TypeId parameter_type, const ASTNode& initializer) {
	parameter_type = table.withoutTopLevelQualifiers(parameter_type);
	if (!isCanonicalClassTypeKind(table.node(parameter_type).kind) || !table.hasRecordConstructors(parameter_type)) {
		return false;
	}
	const std::optional<TypeId> argument_type = tryCanonicalDefaultLiteralType(table, initializer);
	if (!argument_type.has_value()) {
		return false;
	}
	std::optional<bool> selected_nothrow;
	size_t match_count = 0;
	const size_t constructor_count = table.recordConstructorCount(parameter_type);
	for (size_t index = 0; index < constructor_count; ++index) {
		const CanonicalRecordConstructor candidate = table.recordConstructorAt(parameter_type, index);
		if (candidate.status == CanonicalRecordConstructorStatus::Deleted) {
			continue;
		}
		if (hasCanonicalRecordFunctionFlag(candidate.flags, CanonicalRecordFunctionFlags::Deleted)) {
			continue;
		}
		if (candidate.status != CanonicalRecordConstructorStatus::Complete) {
			if (canonicalConstructorArityMatches(candidate, 1)) {
				return false;
			}
			continue;
		}
		const bool variadic = hasCanonicalRecordFunctionFlag(candidate.flags, CanonicalRecordFunctionFlags::Variadic);
		if (1 < candidate.minimum_parameter_count || (!variadic && candidate.parameter_count < 1)) {
			continue;
		}
		if (table.recordConstructorParameterAt(parameter_type, index, 0) != *argument_type) {
			continue;
		}
		++match_count;
		selected_nothrow = candidate.is_noexcept != 0;
	}
	return match_count == 1 && selected_nothrow.has_value() && !*selected_nothrow;
}


namespace {

const StructTypeInfo* structInfoFromTypeIndex(TypeIndex type_index) {
	if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
		return type_info->getStructInfo();
	}
	return nullptr;
}

std::optional<TypeIndex> resolvePseudoDestructorObjectTypeIndex(const ASTNode& object, const SymbolTable& symbols);

ReferenceQualifier mergeReferenceQualifier(
	ReferenceQualifier lhs,
	ReferenceQualifier rhs) {
	if (lhs == ReferenceQualifier::LValueReference ||
		rhs == ReferenceQualifier::LValueReference) {
		return ReferenceQualifier::LValueReference;
	}
	if (lhs != ReferenceQualifier::None) {
		return lhs;
	}
	return rhs;
}

TypeSpecifierNode normalizeTypeTraitOperand(const TypeSpecifierNode& type_spec) {
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_spec.type_index());
	TypeCategory normalized_category = type_spec.type();
	TypeIndex normalized_type_index = type_spec.type_index();
	if (resolved_alias.type_index.is_valid()) {
		normalized_category = resolved_alias.typeEnum();
		normalized_type_index = resolved_alias.type_index.withCategory(normalized_category);
	} else if (normalized_type_index.is_valid() &&
			   normalized_category == TypeCategory::Invalid) {
		if (const TypeInfo* type_info = tryGetTypeInfo(normalized_type_index)) {
			normalized_category = type_info->typeEnum();
			normalized_type_index = normalized_type_index.withCategory(normalized_category);
		}
	} else if (!normalized_type_index.is_valid()) {
		normalized_type_index = nativeTypeIndex(normalized_category);
	} else if (normalized_type_index.category() == TypeCategory::Invalid &&
			   normalized_category != TypeCategory::Invalid) {
		normalized_type_index = normalized_type_index.withCategory(normalized_category);
	}

	TypeSpecifierNode normalized_type(
		normalized_type_index,
		0,
		type_spec.token(),
		type_spec.cv_qualifier() | resolved_alias.cv_qualifier,
		mergeReferenceQualifier(
			type_spec.reference_qualifier(),
			resolved_alias.reference_qualifier));

	if (FrontendContext* active = FrontendContext::active()) {
		noteCanonicalShapeImport(active->canonicalTypes(), type_spec, CanonicalShapeSite::TypeTraitEvaluator_PointerCv);
	}
	// Missing canonical shape: UnmigratedNominal and UnmigratedCallable operands, plus
	// Supported shapes whose canonical pointer count disagrees with this flat depth
	// (a FunctionPointer's implicit pointer, and scalars that are not a canonical Pointer).
	for (const PointerLevel& pointer_level : type_spec.pointer_levels()) {
		normalized_type.add_pointer_level(pointer_level.cv_qualifier);
	}
	normalized_type.add_pointer_levels(static_cast<int>(resolved_alias.pointer_depth));

	std::vector<size_t> array_dimensions;
	if (type_spec.is_array()) {
		array_dimensions.assign(
			type_spec.array_dimensions().begin(),
			type_spec.array_dimensions().end());
	}
	array_dimensions.insert(
		array_dimensions.end(),
		resolved_alias.array_dimensions.begin(),
		resolved_alias.array_dimensions.end());
	if (!array_dimensions.empty()) {
		normalized_type.set_array_dimensions(array_dimensions);
	}

	if (type_spec.has_function_signature()) {
		normalized_type.set_function_signature(type_spec.function_signature());
	} else if (resolved_alias.function_signature.has_value()) {
		normalized_type.set_function_signature(*resolved_alias.function_signature);
	}

	applyMemberClassIdentityForSubstitution(normalized_type, type_spec);
	if (!type_spec.has_member_class() && resolved_alias.has_member_class_owner()) {
		applyResolvedAliasMemberOwner(normalized_type, resolved_alias);
	}
	if (type_spec.has_type_entity()) {
		normalized_type.set_type_entity(type_spec.type_entity());
	}
	if (type_spec.has_injected_class_declaration()) {
		normalized_type.set_injected_class_declaration(type_spec.injected_class_declaration());
	}
	tryBindPublishedTypeEntity(normalized_type);

	return normalized_type;
}

bool isDependentTypeTraitOperand(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_template_parameter_identity()) {
		return true;
	}
	if (!type_spec.type_index().is_valid()) {
		return type_spec.category() == TypeCategory::Template ||
			   type_spec.category() == TypeCategory::Invalid;
	}
	return typeIndexContainsDependentPlaceholder(type_spec.type_index());
}

bool functionSignaturesMatch(
	const FunctionSignature& lhs,
	const FunctionSignature& rhs) {
	return FlashCpp::equalFunctionSignatureIdentity(lhs, rhs);
}

bool areSameTypeTraitOperands(
	const TypeSpecifierNode& lhs,
	const TypeSpecifierNode& rhs) {
	const TypeSpecifierNode normalized_lhs = normalizeTypeTraitOperand(lhs);
	const TypeSpecifierNode normalized_rhs = normalizeTypeTraitOperand(rhs);
	if (normalized_lhs.type() != normalized_rhs.type() ||
		(!normalized_lhs.has_function_signature() &&
		 !normalized_rhs.has_function_signature() &&
		 normalized_lhs.type_index() != normalized_rhs.type_index()) ||
		normalized_lhs.cv_qualifier() != normalized_rhs.cv_qualifier() ||
		normalized_lhs.reference_qualifier() != normalized_rhs.reference_qualifier() ||
		// Missing canonical shape: this comparison runs for UnmigratedNominal,
		// UnmigratedCallable, and Unresolved operands, whose pointer levels are not imported.
		normalized_lhs.pointer_levels().size() != normalized_rhs.pointer_levels().size() ||
		!std::ranges::equal(
			normalized_lhs.array_dimensions(),
			normalized_rhs.array_dimensions()) ||
		normalized_lhs.has_member_class() != normalized_rhs.has_member_class() ||
		normalized_lhs.has_function_signature() != normalized_rhs.has_function_signature()) {
		return false;
	}
	for (size_t i = 0; i < normalized_lhs.pointer_levels().size(); ++i) {
		if (normalized_lhs.pointer_levels()[i].cv_qualifier !=
			normalized_rhs.pointer_levels()[i].cv_qualifier) {
			return false;
		}
	}
	if (normalized_lhs.has_member_class() &&
		normalized_lhs.member_class_name() != normalized_rhs.member_class_name()) {
		return false;
	}
	if (normalized_lhs.has_function_signature() &&
		!functionSignaturesMatch(
			normalized_lhs.function_signature(),
			normalized_rhs.function_signature())) {
		return false;
	}
	return true;
}

} // namespace

namespace {

// Unary [meta.unary.prop] properties answered from canonical type shape or
// published nominal record facts. This enumeration is the single authority
// for family membership: the answer switch is exhaustive over it, so a trait
// cannot be classified without an answer from canonical type data.
enum class CanonicalTraitProperty : uint8_t {
	None,
	IsReference,
	IsLvalueReference,
	IsRvalueReference,
	IsPointer,
	IsArray,
	IsBoundedArray,
	IsUnboundedArray,
	IsCompleteOrUnbounded,
	IsFunction,
	IsMemberObjectPointer,
	IsMemberFunctionPointer,
	IsEnum,
	IsVoid,
	IsNullptr,
	IsIntegral,
	IsFloatingPoint,
	IsArithmetic,
	IsFundamental,
	IsScalar,
	IsObject,
	IsCompound,
	IsClass,
	IsUnion,
	IsPolymorphic,
	IsFinal,
	IsAbstract,
	IsTriviallyCopyable,
	IsTrivial,
	IsPod,
	IsStandardLayout,
	IsAggregate,
	IsEmpty,
	IsDestructible,
	IsTriviallyDestructible,
	IsNothrowDestructible,
	HasTrivialDestructor,
	HasVirtualDestructor,
	IsConst,
	IsVolatile,
	IsSigned,
	IsUnsigned,
	HasUniqueObjectRepresentations,
};

CanonicalTraitProperty canonicalTraitProperty(TypeTraitKind kind) {
	switch (kind) {
	case TypeTraitKind::IsReference: return CanonicalTraitProperty::IsReference;
	case TypeTraitKind::IsLvalueReference:
		return CanonicalTraitProperty::IsLvalueReference;
	case TypeTraitKind::IsRvalueReference:
		return CanonicalTraitProperty::IsRvalueReference;
	case TypeTraitKind::IsPointer: return CanonicalTraitProperty::IsPointer;
	case TypeTraitKind::IsArray: return CanonicalTraitProperty::IsArray;
	case TypeTraitKind::IsBoundedArray: return CanonicalTraitProperty::IsBoundedArray;
	case TypeTraitKind::IsUnboundedArray: return CanonicalTraitProperty::IsUnboundedArray;
	case TypeTraitKind::IsCompleteOrUnbounded: return CanonicalTraitProperty::IsCompleteOrUnbounded;
	case TypeTraitKind::IsFunction: return CanonicalTraitProperty::IsFunction;
	case TypeTraitKind::IsMemberObjectPointer:
		return CanonicalTraitProperty::IsMemberObjectPointer;
	case TypeTraitKind::IsMemberFunctionPointer:
		return CanonicalTraitProperty::IsMemberFunctionPointer;
	case TypeTraitKind::IsEnum: return CanonicalTraitProperty::IsEnum;
	case TypeTraitKind::IsVoid: return CanonicalTraitProperty::IsVoid;
	case TypeTraitKind::IsNullptr: return CanonicalTraitProperty::IsNullptr;
	case TypeTraitKind::IsIntegral: return CanonicalTraitProperty::IsIntegral;
	case TypeTraitKind::IsFloatingPoint: return CanonicalTraitProperty::IsFloatingPoint;
	case TypeTraitKind::IsArithmetic: return CanonicalTraitProperty::IsArithmetic;
	case TypeTraitKind::IsFundamental: return CanonicalTraitProperty::IsFundamental;
	case TypeTraitKind::IsScalar: return CanonicalTraitProperty::IsScalar;
	case TypeTraitKind::IsObject: return CanonicalTraitProperty::IsObject;
	case TypeTraitKind::IsCompound: return CanonicalTraitProperty::IsCompound;
	case TypeTraitKind::IsClass: return CanonicalTraitProperty::IsClass;
	case TypeTraitKind::IsUnion: return CanonicalTraitProperty::IsUnion;
	case TypeTraitKind::IsPolymorphic: return CanonicalTraitProperty::IsPolymorphic;
	case TypeTraitKind::IsFinal: return CanonicalTraitProperty::IsFinal;
	case TypeTraitKind::IsAbstract: return CanonicalTraitProperty::IsAbstract;
	case TypeTraitKind::IsTriviallyCopyable:
		return CanonicalTraitProperty::IsTriviallyCopyable;
	case TypeTraitKind::IsTrivial: return CanonicalTraitProperty::IsTrivial;
	case TypeTraitKind::IsPod: return CanonicalTraitProperty::IsPod;
	case TypeTraitKind::IsStandardLayout:
		return CanonicalTraitProperty::IsStandardLayout;
	case TypeTraitKind::IsAggregate: return CanonicalTraitProperty::IsAggregate;
	case TypeTraitKind::IsEmpty: return CanonicalTraitProperty::IsEmpty;
	case TypeTraitKind::IsDestructible:
		return CanonicalTraitProperty::IsDestructible;
	case TypeTraitKind::IsTriviallyDestructible:
		return CanonicalTraitProperty::IsTriviallyDestructible;
	case TypeTraitKind::IsNothrowDestructible:
		return CanonicalTraitProperty::IsNothrowDestructible;
	case TypeTraitKind::HasTrivialDestructor:
		return CanonicalTraitProperty::HasTrivialDestructor;
	case TypeTraitKind::HasVirtualDestructor:
		return CanonicalTraitProperty::HasVirtualDestructor;
	case TypeTraitKind::IsConst: return CanonicalTraitProperty::IsConst;
	case TypeTraitKind::IsVolatile: return CanonicalTraitProperty::IsVolatile;
	case TypeTraitKind::IsSigned: return CanonicalTraitProperty::IsSigned;
	case TypeTraitKind::IsUnsigned: return CanonicalTraitProperty::IsUnsigned;
	case TypeTraitKind::HasUniqueObjectRepresentations: return CanonicalTraitProperty::HasUniqueObjectRepresentations;
	default:
		return CanonicalTraitProperty::None;
	}
}

bool isCanonicalIntegralBuiltin(CanonicalBuiltinKind builtin) {
	switch (builtin) {
	case CanonicalBuiltinKind::Bool:
	case CanonicalBuiltinKind::Char:
	case CanonicalBuiltinKind::SignedChar:
	case CanonicalBuiltinKind::UnsignedChar:
	case CanonicalBuiltinKind::WChar:
	case CanonicalBuiltinKind::Char8:
	case CanonicalBuiltinKind::Char16:
	case CanonicalBuiltinKind::Char32:
	case CanonicalBuiltinKind::Short:
	case CanonicalBuiltinKind::UnsignedShort:
	case CanonicalBuiltinKind::Int:
	case CanonicalBuiltinKind::UnsignedInt:
	case CanonicalBuiltinKind::Long:
	case CanonicalBuiltinKind::UnsignedLong:
	case CanonicalBuiltinKind::LongLong:
	case CanonicalBuiltinKind::UnsignedLongLong:
		return true;
	default:
		return false;
	}
}

bool isCanonicalFloatingPointBuiltin(CanonicalBuiltinKind builtin) {
	return builtin == CanonicalBuiltinKind::Float ||
		builtin == CanonicalBuiltinKind::Double ||
		builtin == CanonicalBuiltinKind::LongDouble;
}

bool isCanonicalScalarType(CanonicalTypeKind kind, CanonicalBuiltinKind builtin) {
	switch (kind) {
	case CanonicalTypeKind::Builtin:
		return builtin != CanonicalBuiltinKind::Void && builtin != CanonicalBuiltinKind::Count;
	case CanonicalTypeKind::Enum:
	case CanonicalTypeKind::Pointer:
	case CanonicalTypeKind::MemberObjectPointer:
	case CanonicalTypeKind::MemberFunctionPointer:
		return true;
	default:
		return false;
	}
}

// [basic.types] and [meta.unary.prop] classify a dependent identity by its
// eventual shape, which the canonical table cannot answer before substitution.
// These families keep their compatibility answer until the dependent families
// import. A class-template specialization is not in this set: a specialization
// is a complete class type, so its structural properties are already decided.
CanonicalRecordFacts canonicalRecordPropertyFlag(
	CanonicalTraitProperty property) {
	switch (property) {
	case CanonicalTraitProperty::IsPolymorphic:
		return CanonicalRecordFacts::Polymorphic;
	case CanonicalTraitProperty::IsFinal:
		return CanonicalRecordFacts::Final;
	case CanonicalTraitProperty::IsAbstract:
		return CanonicalRecordFacts::Abstract;
	case CanonicalTraitProperty::IsTriviallyCopyable:
		return CanonicalRecordFacts::TriviallyCopyable;
	case CanonicalTraitProperty::IsTrivial:
		return CanonicalRecordFacts::Trivial;
	case CanonicalTraitProperty::IsPod:
		return CanonicalRecordFacts::Pod;
	case CanonicalTraitProperty::IsStandardLayout:
		return CanonicalRecordFacts::StandardLayout;
	case CanonicalTraitProperty::IsAggregate:
		return CanonicalRecordFacts::Aggregate;
	case CanonicalTraitProperty::IsEmpty:
		return CanonicalRecordFacts::Empty;
	case CanonicalTraitProperty::IsDestructible:
		return CanonicalRecordFacts::Destructible;
	case CanonicalTraitProperty::IsTriviallyDestructible:
		return CanonicalRecordFacts::TriviallyDestructible;
	case CanonicalTraitProperty::IsNothrowDestructible:
		return CanonicalRecordFacts::NothrowDestructible;
	case CanonicalTraitProperty::HasTrivialDestructor:
		return CanonicalRecordFacts::HasTrivialDestructor;
	case CanonicalTraitProperty::HasVirtualDestructor:
		return CanonicalRecordFacts::HasVirtualDestructor;
	default:
		throw InternalError("canonical trait: property has no record fact");
	}
}

bool isCanonicalNonClassSubobject(CanonicalTypeKind kind) {
	switch (kind) {
	case CanonicalTypeKind::Pointer:
	case CanonicalTypeKind::LValueReference:
	case CanonicalTypeKind::RValueReference:
	case CanonicalTypeKind::MemberObjectPointer:
	case CanonicalTypeKind::MemberFunctionPointer:
	case CanonicalTypeKind::Enum:
		return true;
	default:
		return false;
	}
}

std::optional<bool> canonicalRecordDestructionProperty(CanonicalTraitProperty property, const CanonicalTypeTable& table,
	TypeId root_type, bool is_root_type) {
	const TypeId unqualified_root = table.withoutTopLevelQualifiers(root_type);
	std::vector<TypeId> pending{unqualified_root};
	TypeIdSet visited;
	while (!pending.empty()) {
		TypeId current = pending.back();
		pending.pop_back();
		CanonicalTypeNode node = table.node(current);
		if (node.kind == CanonicalTypeKind::Qualified || node.kind == CanonicalTypeKind::Array) {
			pending.push_back(node.child);
			continue;
		}
		if (node.kind == CanonicalTypeKind::Builtin) {
			if (node.builtin == CanonicalBuiltinKind::Void) {
				return false;
			}
			continue;
		}
		if (isCanonicalNonClassSubobject(node.kind)) {
			continue;
		}
		if (node.kind != CanonicalTypeKind::Record && node.kind != CanonicalTypeKind::TemplateSpecialization) {
			return std::nullopt;
		}
		if (!visited.insert(current)) {
			continue;
		}
		if (!table.hasRecordProperties(current)) {
			return std::nullopt;
		}
		const CanonicalRecordFacts facts = table.recordProperties(current).facts;
		const bool is_root = is_root_type && current == unqualified_root;
		const bool is_virtual_query = property == CanonicalTraitProperty::HasVirtualDestructor;
		if (!is_virtual_query && (hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorDeleted) ||
			(is_root && hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNonPublic)))) {
			return false;
		}
		if (!is_virtual_query && node.kind == CanonicalTypeKind::Record &&
			!hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNonTrivial)) {
			bool is_union_like = false;
			if (table.hasRecordFieldSchema(current)) {
				for (size_t index = 0; index < table.recordSubobjectMemberCount(current); ++index) {
					if (hasCanonicalRecordMemberFlag(table.recordMemberAt(current, index).flags, CanonicalRecordMemberFlags::UnionVariant)) {
						is_union_like = true;
						break;
					}
				}
			}
			if (!is_union_like) {
				const EntityId entity = table.recordEntity(current);
				is_union_like = entity && table.hasRecordLayout(entity) &&
					hasCanonicalRecordLayoutFlag(table.recordLayout(entity).flags, CanonicalRecordLayoutFlags::Union);
			}
			if (is_union_like) {
				if (!table.hasRecordFieldSchema(current)) {
					return std::nullopt;
				}
				const bool has_member_facts = table.hasRecordMemberProperties(current);
				if (has_member_facts && table.recordMemberPropertyCount(current) != table.recordSubobjectMemberCount(current)) {
					return std::nullopt;
				}
				for (size_t index = 0; index < table.recordSubobjectMemberCount(current); ++index) {
					const CanonicalRecordMember member = table.recordMemberAt(current, index);
					if (!hasCanonicalRecordMemberFlag(member.flags, CanonicalRecordMemberFlags::UnionVariant)) {
						continue;
					}
					if (has_member_facts) {
						const CanonicalRecordMemberFacts member_facts = table.recordMemberPropertiesAt(current, index);
						if (hasCanonicalRecordMemberFact(member_facts, CanonicalRecordMemberFacts::Unknown)) {
							return std::nullopt;
						}
						if (!hasCanonicalRecordMemberFact(member_facts, CanonicalRecordMemberFacts::TriviallyDestructible)) {
							return false;
						}
						continue;
					}
					const std::optional<bool> member_trivial = canonicalRecordDestructionProperty(
						CanonicalTraitProperty::IsTriviallyDestructible, table, member.type, true);
					if (!member_trivial.has_value()) {
						return std::nullopt;
					}
					if (!*member_trivial) {
						return false;
					}
				}
			}
		}
		if (property == CanonicalTraitProperty::IsTriviallyDestructible || property == CanonicalTraitProperty::HasTrivialDestructor) {
			if (hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNonTrivial) ||
				hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorVirtual)) {
				return false;
			}
		} else if (property == CanonicalTraitProperty::IsNothrowDestructible &&
			hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorHasNoexceptSpecifier)) {
			if (!hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNoexcept)) {
				return false;
			}
			continue;
		}
		if (property == CanonicalTraitProperty::HasVirtualDestructor &&
			hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorVirtual)) {
			return true;
		}
		if (!table.hasClassBaseSchema(current)) {
			return std::nullopt;
		}
		const size_t base_count = table.classBaseCount(current);
		for (size_t index = 0; index < base_count; ++index) {
			pending.push_back(table.classBaseAt(current, index).type);
		}
		if (property == CanonicalTraitProperty::HasVirtualDestructor) {
			continue;
		}
		if (!table.hasRecordSubobjectTypes(current)) {
			return std::nullopt;
		}
		const size_t member_count = table.recordSubobjectMemberCount(current);
		if (table.hasRecordMemberProperties(current) && table.recordMemberPropertyCount(current) == member_count) {
			CanonicalRecordMemberFacts required = CanonicalRecordMemberFacts::None;
			switch (property) {
			case CanonicalTraitProperty::IsDestructible:
				required = CanonicalRecordMemberFacts::Destructible;
				break;
			case CanonicalTraitProperty::IsTriviallyDestructible:
				required = CanonicalRecordMemberFacts::TriviallyDestructible;
				break;
			case CanonicalTraitProperty::IsNothrowDestructible:
				required = CanonicalRecordMemberFacts::NothrowDestructible;
				break;
			default:
				break;
			}
			if (required != CanonicalRecordMemberFacts::None) {
				for (size_t index = 0; index < member_count; ++index) {
					const CanonicalRecordMemberFacts member_facts = table.recordMemberPropertiesAt(current, index);
					if (hasCanonicalRecordMemberFact(member_facts, CanonicalRecordMemberFacts::Unknown)) {
						return std::nullopt;
					}
					if (!hasCanonicalRecordMemberFact(member_facts, required)) {
						return false;
					}
				}
				continue;
			}
		}
		for (size_t index = 0; index < member_count; ++index) {
			pending.push_back(table.recordSubobjectMemberAt(current, index));
		}
	}
	return property != CanonicalTraitProperty::HasVirtualDestructor;
}

std::optional<bool> canonicalRecordTrivialityProperty(CanonicalTraitProperty property, const CanonicalTypeTable& table, TypeId root_type) {
	const TypeId unqualified_root = table.withoutTopLevelQualifiers(root_type);
	const bool require_trivial_default_constructor = property != CanonicalTraitProperty::IsTriviallyCopyable;
	if (property == CanonicalTraitProperty::IsPod) {
		const CanonicalTypeNode root_node = table.node(unqualified_root);
		if (root_node.kind != CanonicalTypeKind::Record && root_node.kind != CanonicalTypeKind::TemplateSpecialization) {
			return std::nullopt;
		}
	}
	std::vector<TypeId> pending{unqualified_root};
	TypeIdSet visited;
	while (!pending.empty()) {
		TypeId current = pending.back();
		pending.pop_back();
		const CanonicalTypeNode node = table.node(current);
		if (node.kind == CanonicalTypeKind::Qualified || node.kind == CanonicalTypeKind::Array) {
			pending.push_back(node.child);
			continue;
		}
		if (node.kind == CanonicalTypeKind::Builtin) {
			if (node.builtin == CanonicalBuiltinKind::Void) {
				return false;
			}
			continue;
		}
		if (isCanonicalNonClassSubobject(node.kind)) {
			continue;
		}
		if (node.kind != CanonicalTypeKind::Record && node.kind != CanonicalTypeKind::TemplateSpecialization) {
			return std::nullopt;
		}
		if (!visited.insert(current)) {
			continue;
		}
		if (!table.hasRecordProperties(current)) {
			return std::nullopt;
		}
		const CanonicalRecordFacts facts = table.recordProperties(current).facts;
		if (!hasCanonicalRecordFact(facts, CanonicalRecordFacts::TrivialCopyingSpecialMembers) ||
			(require_trivial_default_constructor &&
				!hasCanonicalRecordFact(facts, CanonicalRecordFacts::TrivialDefaultConstructor))) {
			return false;
		}
		if (!table.hasClassBaseSchema(current) || !table.hasRecordSubobjectTypes(current)) {
			return std::nullopt;
		}
		const size_t base_count = table.classBaseCount(current);
		for (size_t index = 0; index < base_count; ++index) {
			const CanonicalClassBase base = table.classBaseAt(current, index);
			if (hasCanonicalRecordBaseFlag(base.flags, CanonicalRecordBaseFlags::Virtual)) {
				return false;
			}
			pending.push_back(base.type);
		}
		const size_t member_count = table.recordSubobjectMemberCount(current);
		if (table.hasRecordMemberProperties(current) && table.recordMemberPropertyCount(current) == member_count) {
			const CanonicalRecordMemberFacts required = require_trivial_default_constructor
				? CanonicalRecordMemberFacts::Trivial : CanonicalRecordMemberFacts::TriviallyCopyable;
			for (size_t index = 0; index < member_count; ++index) {
				const CanonicalRecordMemberFacts member_facts = table.recordMemberPropertiesAt(current, index);
				if (hasCanonicalRecordMemberFact(member_facts, CanonicalRecordMemberFacts::Unknown)) {
					return std::nullopt;
				}
				if (!hasCanonicalRecordMemberFact(member_facts, required)) {
					return false;
				}
			}
			continue;
		}
		for (size_t index = 0; index < member_count; ++index) {
			pending.push_back(table.recordSubobjectMemberAt(current, index));
		}
	}
	if (property == CanonicalTraitProperty::IsPod) {
		return hasCanonicalRecordFact(table.recordProperties(unqualified_root).facts, CanonicalRecordFacts::StandardLayout);
	}
	return true;
}

// Classifies one canonical type. `type` is the imported identity, not a peeled
// node: cv qualification and array bounds are part of the answer for some
// properties, so each property decides how far to walk.
std::optional<bool> canonicalNodeSatisfies(CanonicalTraitProperty property, const CanonicalTypeTable& table, TypeId type) {
	// [dcl.array] an array type is identically cv-qualified to its element, and
	// [dcl.ref] cv-qualifiers introduced through a reference are ignored. The
	// array walk is iterative so array rank stays off the native stack.
	TypeId walk = type;
	const CanonicalTypeNode outer = table.node(walk);
	const bool is_reference = outer.kind == CanonicalTypeKind::LValueReference || outer.kind == CanonicalTypeKind::RValueReference;
	switch (property) {
	case CanonicalTraitProperty::IsConst:
	case CanonicalTraitProperty::IsVolatile: {
		if (is_reference) {
			return false;
		}
		CVQualifier accumulated = CVQualifier::None;
		while (true) {
			const CanonicalTypeNode node = table.node(walk);
			if (node.kind == CanonicalTypeKind::Array) {
				walk = node.child;
				continue;
			}
			if (node.kind == CanonicalTypeKind::Qualified) {
				accumulated |= node.qualifiers;
			}
			break;
		}
		const CVQualifier bit = property == CanonicalTraitProperty::IsConst ? CVQualifier::Const : CVQualifier::Volatile;
		return (static_cast<uint8_t>(accumulated) & static_cast<uint8_t>(bit)) != 0;
	}
	default:
		break;
	}

	// Every remaining property reads the outermost component; top-level cv does
	// not change a structural classification.
	// `IsConst` and `IsVolatile` returned above; listing them keeps this switch
	// exhaustive, so a new property cannot be added without an answer.
	// Peeling the qualifier has to advance the identity too, not just the node:
	// a record's EntityId is read from the Record node, not from a wrapper.
	TypeId peeled = walk;
	if (outer.kind == CanonicalTypeKind::Qualified) {
		peeled = outer.child;
	}
	const CanonicalTypeNode node = table.node(peeled);
	const CanonicalTypeKind kind = node.kind;
	const bool is_builtin = kind == CanonicalTypeKind::Builtin;
	const CanonicalBuiltinKind builtin = node.builtin;
	const bool is_scalar = !is_reference && isCanonicalScalarType(kind, builtin);
	const bool is_bounded_array = kind == CanonicalTypeKind::Array && hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::KnownArrayBound);
	const bool is_unbounded_array = kind == CanonicalTypeKind::Array && !is_bounded_array;
	switch (property) {
	case CanonicalTraitProperty::IsReference:
		return is_reference;
	case CanonicalTraitProperty::IsLvalueReference:
		return kind == CanonicalTypeKind::LValueReference;
	case CanonicalTraitProperty::IsRvalueReference:
		return kind == CanonicalTypeKind::RValueReference;
	case CanonicalTraitProperty::IsPointer:
		// Presence comes from the same unified pointer shape every migrated
		// consumer reads, so a callable pointer counts once and a member pointer
		// never counts as an object pointer.
		return !is_reference && canonicalPointerShape(table, type).isPointer();
	case CanonicalTraitProperty::IsArray:
		return is_bounded_array || is_unbounded_array;
	case CanonicalTraitProperty::IsBoundedArray:
		return is_bounded_array;
	case CanonicalTraitProperty::IsUnboundedArray:
		return is_unbounded_array;
	case CanonicalTraitProperty::IsCompleteOrUnbounded: {
		TypeId complete_type = type;
		for (;;) {
			const CanonicalTypeNode complete_node = table.node(complete_type);
			if (complete_node.kind == CanonicalTypeKind::Qualified) {
				complete_type = complete_node.child;
				continue;
			}
			if (complete_node.kind == CanonicalTypeKind::Array) {
				if (!hasCanonicalTypeNodeFlag(complete_node.flags, CanonicalTypeNodeFlags::KnownArrayBound)) {
					return true;
				}
				complete_type = complete_node.child;
				continue;
			}
			if (complete_node.kind == CanonicalTypeKind::Builtin) {
				return complete_node.builtin != CanonicalBuiltinKind::Void;
			}
			if (complete_node.kind == CanonicalTypeKind::Record) {
				const EntityId entity = table.recordEntity(complete_type);
				return entity && table.hasRecordLayout(entity);
			}
			if (complete_node.kind == CanonicalTypeKind::TemplateSpecialization) {
				if (table.hasRecordProperties(complete_type)) {
					return true;
				}
				return std::nullopt;
			}
			return true;
		}
	}
	case CanonicalTraitProperty::IsFunction:
		return kind == CanonicalTypeKind::Function;
	case CanonicalTraitProperty::IsMemberObjectPointer:
		return kind == CanonicalTypeKind::MemberObjectPointer;
	case CanonicalTraitProperty::IsMemberFunctionPointer:
		return kind == CanonicalTypeKind::MemberFunctionPointer;
	case CanonicalTraitProperty::IsEnum:
		return kind == CanonicalTypeKind::Enum;
	case CanonicalTraitProperty::IsVoid:
		return !is_reference && is_builtin && builtin == CanonicalBuiltinKind::Void;
	case CanonicalTraitProperty::IsNullptr:
		return !is_reference && is_builtin && builtin == CanonicalBuiltinKind::Nullptr;
	case CanonicalTraitProperty::IsIntegral:
		return !is_reference && is_builtin && isCanonicalIntegralBuiltin(builtin);
	case CanonicalTraitProperty::IsFloatingPoint:
		return !is_reference && is_builtin && isCanonicalFloatingPointBuiltin(builtin);
	case CanonicalTraitProperty::IsArithmetic:
		return !is_reference && is_builtin && (isCanonicalIntegralBuiltin(builtin) || isCanonicalFloatingPointBuiltin(builtin));
	case CanonicalTraitProperty::IsFundamental:
		return !is_reference && is_builtin;
	case CanonicalTraitProperty::IsScalar:
		return is_scalar;
	case CanonicalTraitProperty::IsObject:
		return !is_reference && kind != CanonicalTypeKind::Function && !(is_builtin && builtin == CanonicalBuiltinKind::Void);
	case CanonicalTraitProperty::IsCompound:
		return !is_builtin;
	case CanonicalTraitProperty::IsSigned:
		return !is_reference && is_builtin && canonicalBuiltinIsSigned(builtin);
	case CanonicalTraitProperty::IsUnsigned:
		return !is_reference && is_builtin && canonicalBuiltinIsUnsigned(builtin);
	case CanonicalTraitProperty::HasUniqueObjectRepresentations:
		return !is_reference && is_builtin && isCanonicalIntegralBuiltin(builtin) && builtin != CanonicalBuiltinKind::Bool;
	case CanonicalTraitProperty::IsClass:
	case CanonicalTraitProperty::IsUnion: {
		// A class-template specialization is a class type and never a union.
		if (kind == CanonicalTypeKind::TemplateSpecialization) {
			return property == CanonicalTraitProperty::IsClass;
		}
		if (kind != CanonicalTypeKind::Record) {
			return false;
		}
		// A record with no published complete-object layout may be a forward
		// declaration, so the class/union split is not yet decidable. Fail
		// closed to the compatibility classifier rather than guessing.
		const EntityId entity = table.recordEntity(peeled);
		if (!entity || !table.hasRecordLayout(entity)) {
			throw InternalError("canonical trait: class trait needs a published record layout");
		}
		const CanonicalRecordLayout layout = table.recordLayout(entity);
		const bool is_union = hasCanonicalRecordLayoutFlag(layout.flags, CanonicalRecordLayoutFlags::Union);
		return property == CanonicalTraitProperty::IsUnion ? is_union : !is_union;
	}
	case CanonicalTraitProperty::IsPolymorphic:
	case CanonicalTraitProperty::IsFinal:
	case CanonicalTraitProperty::IsAbstract:
	case CanonicalTraitProperty::IsTriviallyCopyable:
	case CanonicalTraitProperty::IsTrivial:
	case CanonicalTraitProperty::IsPod:
	case CanonicalTraitProperty::IsStandardLayout:
	case CanonicalTraitProperty::IsAggregate:
	case CanonicalTraitProperty::IsEmpty:
	case CanonicalTraitProperty::IsDestructible:
	case CanonicalTraitProperty::IsTriviallyDestructible:
	case CanonicalTraitProperty::IsNothrowDestructible:
	case CanonicalTraitProperty::HasTrivialDestructor:
	case CanonicalTraitProperty::HasVirtualDestructor: {
		if (is_scalar) {
			switch (property) {
			case CanonicalTraitProperty::IsTriviallyCopyable:
			case CanonicalTraitProperty::IsTrivial:
			case CanonicalTraitProperty::IsPod:
			case CanonicalTraitProperty::IsStandardLayout:
			case CanonicalTraitProperty::IsDestructible:
			case CanonicalTraitProperty::IsTriviallyDestructible:
			case CanonicalTraitProperty::IsNothrowDestructible:
			case CanonicalTraitProperty::HasTrivialDestructor:
				return true;
			case CanonicalTraitProperty::IsAggregate:
			case CanonicalTraitProperty::IsEmpty:
			case CanonicalTraitProperty::HasVirtualDestructor:
				return false;
			default:
				break;
			}
		}
		if (is_reference || (kind != CanonicalTypeKind::Record && kind != CanonicalTypeKind::TemplateSpecialization)) {
			const bool is_existing_class_trait = property == CanonicalTraitProperty::IsPolymorphic || property == CanonicalTraitProperty::IsFinal ||
				property == CanonicalTraitProperty::IsAbstract;
			if (is_existing_class_trait) {
				return false;
			}
			return std::nullopt;
		}
		if (!table.hasRecordProperties(peeled)) {
			if (kind == CanonicalTypeKind::Record) {
				const EntityId entity = table.recordEntity(peeled);
				if (entity && table.hasRecordLayout(entity)) {
					throw InternalError("canonical trait: complete record has no published property facts");
				}
			}
			return std::nullopt;
		}
		const CanonicalRecordFacts facts = table.recordProperties(peeled).facts;
		if (property == CanonicalTraitProperty::HasTrivialDestructor) {
			return hasCanonicalRecordFact(facts, CanonicalRecordFacts::HasTrivialDestructor);
		}
		if (hasCanonicalRecordFact(facts, CanonicalRecordFacts::AggregateTraitFacts)) {
			return hasCanonicalRecordFact(facts, canonicalRecordPropertyFlag(property));
		}
		if (property == CanonicalTraitProperty::IsDestructible || property == CanonicalTraitProperty::IsTriviallyDestructible ||
			property == CanonicalTraitProperty::IsNothrowDestructible || property == CanonicalTraitProperty::HasVirtualDestructor) {
			return canonicalRecordDestructionProperty(property, table, peeled, true);
		}
		if (property == CanonicalTraitProperty::IsTriviallyCopyable ||
			property == CanonicalTraitProperty::IsTrivial || property == CanonicalTraitProperty::IsPod) {
			return canonicalRecordTrivialityProperty(property, table, peeled);
		}
		return hasCanonicalRecordFact(facts, canonicalRecordPropertyFlag(property));
	}
	case CanonicalTraitProperty::IsConst:
	case CanonicalTraitProperty::IsVolatile:
	case CanonicalTraitProperty::None:
		break;
	}
	throw InternalError("canonical trait: unclassified structural property");
}

// The flat projection of a member pointer can carry `*` ptr-operators outside
// the member-pointer level. The generic member-pointer importer reads that spine
// as one member pointer and drops the outer levels, so a pointer to a member
// pointer would import with canonical depth zero. Import the member-pointer base
// with only its member-pointer level and add one canonical Pointer for every
// outer level. The per-level cv comes from one canonical shape of the same flat
// spine with the member owner removed, so the adapter keeps ownership of the
// flat reads. Ordered declarators and arrays keep their existing importer.
std::optional<CanonicalTypeImport> importCanonicalMemberPointerWithObjectPointers(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	if (syntax.has_ordered_declarator() || syntax.is_array() || syntax.has_pointee_array_declarator() || syntax.has_unsized_outer_array_dimension()) {
		return std::nullopt;
	}
	const size_t flat_depth = syntax.runtime_pointer_depth();
	if (flat_depth == 0 || !syntax.has_member_class()) {
		return std::nullopt;
	}
	const bool member_pointer_category = syntax.category() == TypeCategory::MemberObjectPointer || syntax.category() == TypeCategory::MemberFunctionPointer;
	// A member-pointer category keeps the member-pointer level in the category,
	// so every flat level is an outer pointer. A primitive base with a member
	// owner has one member-pointer level; only a registered alias origin is
	// unambiguous about which level it is. A flat spelling without alias
	// provenance could be a member pointer to a pointer. Direct interleaved
	// type-ids carry an ordered declarator and bypass this bridge.
	const bool alias_origin = syntax.type_index().is_valid() && syntax.type_index().index() != 0;
	if (!member_pointer_category && !alias_origin) {
		return std::nullopt;
	}
	const size_t member_pointer_levels = member_pointer_category ? 0 : 1;
	if (flat_depth <= member_pointer_levels) {
		return std::nullopt;
	}
	const CanonicalTypeImport as_imported = importCanonicalStructuralTraitOperand(table, syntax);
	if (as_imported.status != CanonicalTypeImportStatus::Supported) {
		return as_imported;
	}
	const CanonicalPointerShape shape = canonicalPointerShape(table, as_imported.type);
	if (shape.isPointer() || shape.pointee != CanonicalPointeeKind::MemberPointer) {
		return std::nullopt;
	}
	// One specifier copy is reshaped in place: the member-pointer base is
	// imported first, then the same object becomes the owner-free cv spine.
	TypeSpecifierNode view = syntax;
	view.limit_pointer_depth(member_pointer_levels);
	view.set_reference_qualifier(ReferenceQualifier::None);
	const CanonicalTypeImport imported_base = importCanonicalStructuralTraitOperand(table, view);
	if (imported_base.status != CanonicalTypeImportStatus::Supported) {
		return imported_base;
	}
	const CanonicalPointerShape base_shape = canonicalPointerShape(table, imported_base.type);
	if (base_shape.isPointer() || base_shape.pointee != CanonicalPointeeKind::MemberPointer) {
		return std::nullopt;
	}
	view.copy_pointer_levels_from(syntax);
	view.clear_member_class_identity();
	view.clear_injected_class_declaration();
	view.clear_function_signature();
	view.set_category(TypeCategory::Char);
	const CanonicalTypeImport imported_spine = importCanonicalType(table, view);
	if (imported_spine.status != CanonicalTypeImportStatus::Supported) {
		return imported_spine;
	}
	const CanonicalPointerShape spine_shape = canonicalPointerShape(table, imported_spine.type);
	if (spine_shape.depth != flat_depth) {
		return std::nullopt;
	}
	const ReferenceQualifier reference = syntax.reference_qualifier();
	if (reference != ReferenceQualifier::None && reference != ReferenceQualifier::LValueReference && reference != ReferenceQualifier::RValueReference) {
		return CanonicalTypeImport{{}, CanonicalTypeImportStatus::Invalid};
	}
	const size_t outer_count = flat_depth - member_pointer_levels;
	CanonicalTypeTransaction transaction(table);
	TypeId id = imported_base.type;
	for (size_t index = 0; index < outer_count; ++index) {
		const CVQualifier cv = spine_shape.levels[outer_count - 1 - index];
		if (!isValidCVQualifier(cv)) {
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::Invalid};
		}
		id = table.qualify(table.pointer(id), cv);
	}
	if (reference != ReferenceQualifier::None) {
		id = table.reference(id, reference);
	}
	transaction.commit();
	return CanonicalTypeImport{id, CanonicalTypeImportStatus::Supported};
}

CanonicalTypeImport importCanonicalTraitOperand(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	if (const std::optional<CanonicalTypeImport> reshaped = importCanonicalMemberPointerWithObjectPointers(table, syntax); reshaped.has_value()) {
		return *reshaped;
	}
	const CanonicalTypeImport imported = importCanonicalStructuralTraitOperand(table, syntax);
	const bool has_injected_class_entity = syntax.has_injected_class_declaration() && syntax.injected_class_declaration()->has_entity_id();
	const bool has_syntax_entity = syntax.has_type_entity() || has_injected_class_entity;
	if (imported.status == CanonicalTypeImportStatus::Supported && !has_syntax_entity && syntax.type_index().is_valid()) {
		const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
		const StructTypeInfo* struct_info = type_info == nullptr ? nullptr : canonicalClassStructInfoFromTypeInfo(*type_info);
		if (struct_info != nullptr && struct_info->declaration_node != nullptr && struct_info->declaration_node->has_entity_id()) {
			recordCanonicalTypeEntityImportRecovery();
		}
	}
	return imported;
}

} // namespace

std::optional<TypeTraitResult> tryEvaluateCanonicalSameTrait(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	// A class-template specialization projected as a nominal specifier needs the
	// structural-trait importer to recover its published EntityId.
	const CanonicalTypeImport lhs_type = importCanonicalTraitOperand(table, lhs);
	if (lhs_type.status == CanonicalTypeImportStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	if (lhs_type.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeImport rhs_type = importCanonicalTraitOperand(table, rhs);
	if (rhs_type.status == CanonicalTypeImportStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	if (rhs_type.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	if (isDependentCanonicalNode(table.node(lhs_type.type).kind) || isDependentCanonicalNode(table.node(rhs_type.type).kind)) {
		// [temp.over.link] compares dependent names without the result of lookup
		// in the template context; a dependent operand keeps its compatibility
		// answer until substitution.
		return std::nullopt;
	}
	return lhs_type.type == rhs_type.type ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
}

std::optional<TypeTraitResult> tryEvaluateCanonicalStructuralTrait(TypeTraitKind kind, const TypeSpecifierNode& type_spec) {
	const CanonicalTraitProperty property = canonicalTraitProperty(kind);
	if (property == CanonicalTraitProperty::None) {
		return std::nullopt;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		recordCanonicalStructuralTraitFallback();
		return std::nullopt;
	}

	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported_type = importCanonicalTraitOperand(table, type_spec);
	if (imported_type.status == CanonicalTypeImportStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	if (imported_type.status != CanonicalTypeImportStatus::Supported || isDependentCanonicalNode(table.node(imported_type.type).kind)) {
		if (type_spec.has_ordered_declarator() && !type_spec.ordered_declarator_has_legacy_projection()) {
			return TypeTraitResult::failure();
		}
		recordCanonicalStructuralTraitFallback();
		return std::nullopt;
	}

	// Each property decides how far to walk the canonical chain: cv
	// qualification and array bounds are part of some answers, so the peel is not
	// hoisted out here.
	const std::optional<bool> canonical_result = canonicalNodeSatisfies(property, table, imported_type.type);
	if (!canonical_result.has_value()) {
		recordCanonicalStructuralTraitFallback();
		return std::nullopt;
	}
	return *canonical_result ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
}

CanonicalRecordFacts canonicalConstructionFlagForTrait(
	TypeTraitKind kind) {
	switch (kind) {
	case TypeTraitKind::IsConstructible:
		return CanonicalRecordFacts::DefaultConstructible;
	case TypeTraitKind::IsTriviallyConstructible:
		return CanonicalRecordFacts::TriviallyDefaultConstructible;
	case TypeTraitKind::IsNothrowConstructible:
		return CanonicalRecordFacts::NothrowDefaultConstructible;
	default:
		return CanonicalRecordFacts::None;
	}
}

// Zero-argument default-construction query keyed by canonical identity. Records
// and class-template specializations answer from the published construction
// fact for the requested variant; builtins, pointers, and enums are
// constructible, references, arrays, functions, and void are not. Returns
// nullopt when the operand cannot be imported or its fact is not published, so
// the caller keeps its compatibility answer.
static std::optional<TypeTraitResult> tryEvaluateCanonicalDefaultConstructionTrait(TypeTraitKind kind, const TypeSpecifierNode& type_spec) {
	const CanonicalRecordFacts property = canonicalConstructionFlagForTrait(kind);
	if (property == CanonicalRecordFacts::None) {
		return std::nullopt;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	// The lazy operand materializer projects a class-template specialization as
	// a nominal specifier; the structural-trait importer recovers its published
	// EntityId before the plain importer would defer it.
	const CanonicalTypeImport imported = importCanonicalTraitOperand(table, type_spec);
	if (imported.status == CanonicalTypeImportStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	TypeId type = imported.type;
	const CanonicalTypeKind imported_kind = table.node(type).kind;
	if (imported_kind == CanonicalTypeKind::LValueReference || imported_kind == CanonicalTypeKind::RValueReference) {
		return TypeTraitResult::success_false();
	}
	type = table.withoutTopLevelQualifiers(type);
	const CanonicalTypeNode node = table.node(type);
	switch (node.kind) {
	case CanonicalTypeKind::Record:
	case CanonicalTypeKind::TemplateSpecialization:
		if (!table.hasRecordProperties(type)) {
			return std::nullopt;
		}
		return hasCanonicalRecordFact(table.recordProperties(type).facts, property) ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
	case CanonicalTypeKind::Builtin:
		return node.builtin == CanonicalBuiltinKind::Void ? TypeTraitResult::success_false() : TypeTraitResult::success_true();
	case CanonicalTypeKind::Pointer:
	case CanonicalTypeKind::MemberObjectPointer:
	case CanonicalTypeKind::MemberFunctionPointer:
	case CanonicalTypeKind::Enum:
		return TypeTraitResult::success_true();
	case CanonicalTypeKind::Array:
	case CanonicalTypeKind::Function:
		return TypeTraitResult::success_false();
	default:
		return std::nullopt;
	}
}

namespace {

struct CachedRecordFactsEntry {
	CanonicalRecordFacts facts = CanonicalRecordFacts::None;
	bool resolved = false;
};

std::optional<TypeIndex> resolvePseudoDestructorExpressionTypeIndex(const ExpressionNode& expr, const SymbolTable& symbols) {
	if (const auto* ctor_call = std::get_if<ConstructorCallNode>(&expr)) {
		return ctor_call->type_node().type_index();
	}
	if (const auto* init_list = std::get_if<InitializerListConstructionNode>(&expr)) {
		const ASTNode& target_type = init_list->target_type();
		if (target_type.is<TypeSpecifierNode>()) {
			return target_type.as<TypeSpecifierNode>().type_index();
		}
		return std::nullopt;
	}
	if (const auto* obj_id = std::get_if<IdentifierNode>(&expr)) {
		auto symbol = symbols.lookup(obj_id->name());
		if (symbol.has_value()) {
			const DeclarationNode* decl = get_decl_from_symbol(*symbol);
			if (decl) {
				return decl->type_specifier_node().type_index();
			}
		}
		return std::nullopt;
	}
	if (const auto* member_access = std::get_if<MemberAccessNode>(&expr)) {
		std::optional<TypeIndex> object_type_index =
			resolvePseudoDestructorObjectTypeIndex(member_access->object(), symbols);
		if (!object_type_index.has_value()) {
			return std::nullopt;
		}
		const StructTypeInfo* object_struct = structInfoFromTypeIndex(*object_type_index);
		if (!object_struct) {
			return std::nullopt;
		}
		std::optional<StructMember> member =
			object_struct->findMemberRecursive(member_access->member_token().handle());
		if (member.has_value()) {
			return member->type_index;
		}
		return std::nullopt;
	}
	if (const auto* subscript = std::get_if<ArraySubscriptNode>(&expr)) {
		return resolvePseudoDestructorObjectTypeIndex(subscript->array_expr(), symbols);
	}
	if (const auto* unary = std::get_if<UnaryOperatorNode>(&expr)) {
		// (*p).~T(): the dereference target is the pointee type.
		if (unary->op() == "*" && unary->get_operand().is<ExpressionNode>()) {
			return resolvePseudoDestructorExpressionTypeIndex(unary->get_operand().as<ExpressionNode>(), symbols);
		}
		return std::nullopt;
	}
	if (const auto* call_expr = std::get_if<CallExprNode>(&expr)) {
		return call_expr->callee().declaration().type_specifier_node().type_index();
	}
	if (const auto* cast = std::get_if<StaticCastNode>(&expr)) {
		return cast->target_type().type_index();
	}
	if (const auto* cast = std::get_if<DynamicCastNode>(&expr)) {
		return cast->target_type().type_index();
	}
	if (const auto* cast = std::get_if<ConstCastNode>(&expr)) {
		return cast->target_type().type_index();
	}
	if (const auto* cast = std::get_if<ReinterpretCastNode>(&expr)) {
		return cast->target_type().type_index();
	}
	return std::nullopt;
}

std::optional<TypeIndex> resolvePseudoDestructorObjectTypeIndex(const ASTNode& object, const SymbolTable& symbols) {
	if (object.is<ConstructorCallNode>()) {
		return object.as<ConstructorCallNode>().type_node().type_index();
	}
	if (object.is<InitializerListConstructionNode>()) {
		const ASTNode& target_type = object.as<InitializerListConstructionNode>().target_type();
		if (target_type.is<TypeSpecifierNode>()) {
			return target_type.as<TypeSpecifierNode>().type_index();
		}
		return std::nullopt;
	}
	if (object.is<ExpressionNode>()) {
		return resolvePseudoDestructorExpressionTypeIndex(object.as<ExpressionNode>(), symbols);
	}
	return std::nullopt;
}

const StructTypeInfo* resolvePseudoDestructorObjectStruct(const ASTNode& object, const SymbolTable& symbols) {
	std::optional<TypeIndex> type_index = resolvePseudoDestructorObjectTypeIndex(object, symbols);
	if (type_index.has_value()) {
		return structInfoFromTypeIndex(*type_index);
	}
	return nullptr;
}

bool hasVirtualBaseClass(const StructTypeInfo& struct_info) {
	for (const BaseClassSpecifier& base : struct_info.base_classes) {
		if (base.is_virtual) {
			return true;
		}
	}
	return false;
}

// A destructor is trivial when it is not user-provided and is not virtual;
// access and deletion are irrelevant to triviality ([class.dtor]). Subobject
// triviality is checked by walking the record graph.
bool hasTrivialDestructorDeclaration(const StructTypeInfo* struct_info) {
	if (!struct_info) {
		return false;
	}
	if (const StructMemberFunction* destructor = struct_info->findDestructor()) {
		return !destructor->is_virtual &&
			destructor->function_decl.is<DestructorDeclarationNode>() &&
			destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration();
	}
	return true;
}

bool isNontrivialDeclaredSpecialMember(const StructMemberFunction* function) {
	if (function == nullptr) {
		return false;
	}
	if (function->is_constructor) {
		if (!function->function_decl.is<ConstructorDeclarationNode>()) {
			return true;
		}
		const ConstructorDeclarationNode& declaration = function->function_decl.as<ConstructorDeclarationNode>();
		// [dcl.fct.def.default]/5: a function is user-provided when it is
		// user-declared and not defaulted on its first declaration. An
		// out-of-line `= default` is therefore user-provided, while an in-class
		// one is not; the parser marks the latter on the declaration node.
		if (declaration.is_implicit() && !declaration.is_explicitly_defaulted()) {
			return false;
		}
		return !declaration.was_defaulted_on_first_declaration();
	}
	if (!function->function_decl.is<FunctionDeclarationNode>()) {
		return true;
	}
	const FunctionDeclarationNode& declaration = function->function_decl.as<FunctionDeclarationNode>();
	if (declaration.is_deleted()) {
		return false;  // Deletion is diagnosed by the callers that require an operator.
	}
	if (declaration.is_implicit() && !declaration.is_explicitly_defaulted()) {
		return false;
	}
	return !declaration.was_defaulted_on_first_declaration();
}

bool isSameTypeReferenceConstructor(const StructTypeInfo& struct_info, const StructMemberFunction& function, bool want_move) {
	if (!function.is_constructor || !function.function_decl.is<ConstructorDeclarationNode>()) {
		return false;
	}
	const ConstructorDeclarationNode& declaration = function.function_decl.as<ConstructorDeclarationNode>();
	// Compiler-synthesized implicit constructors are not user-provided; the
	// subobject walk handles their triviality.
	if (declaration.is_implicit() && !declaration.is_explicitly_defaulted()) {
		return false;
	}
	const auto& params = declaration.parameter_nodes();
	if (params.empty() || !params[0].is<DeclarationNode>() || computeMinRequiredArgs(params) > 1) {
		return false;
	}
	const TypeSpecifierNode& param_type = params[0].as<DeclarationNode>().type_specifier_node();
	if (param_type.category() != TypeCategory::Struct || !struct_info.isOwnTypeIndex(param_type.type_index())) {
		return false;
	}
	return want_move ? param_type.is_rvalue_reference() : param_type.is_lvalue_reference();
}

// A class can declare both `A(const A&) = default` and `A(A&) {}`. Looking only
// at the first match misses the user-provided overload, while Itanium treats
// any non-trivial copy or move constructor as non-trivial for calls.
bool hasNontrivialSameTypeConstructor(const StructTypeInfo& struct_info) {
	for (const StructMemberFunction& function : struct_info.member_functions) {
		const bool matches_copy = isSameTypeReferenceConstructor(struct_info, function, false);
		const bool matches_move = isSameTypeReferenceConstructor(struct_info, function, true);
		if ((matches_copy || matches_move) && isNontrivialDeclaredSpecialMember(&function)) {
			return true;
		}
	}
	return false;
}

bool hasTrivialSpecialMemberSetForCopying(const StructTypeInfo* struct_info) {
	if (!struct_info || struct_info->has_vtable || hasVirtualBaseClass(*struct_info)) {
		return false;
	}
	if (hasNontrivialSameTypeConstructor(*struct_info) ||
		isNontrivialDeclaredSpecialMember(struct_info->findCopyAssignmentOperator()) ||
		isNontrivialDeclaredSpecialMember(struct_info->findMoveAssignmentOperator())) {
		return false;
	}
	return hasTrivialDestructorDeclaration(struct_info);
}

bool hasTrivialDefaultConstructor(const StructTypeInfo* struct_info) {
	if (struct_info == nullptr || hasVirtualBaseClass(*struct_info) ||
		struct_info->hasDefaultMemberInitializers() ||
		struct_info->isDefaultConstructorDeleted()) {
		return false;
	}
	if (const StructMemberFunction* default_constructor =
			struct_info->findDefaultConstructor()) {
		if (!default_constructor->function_decl.is<ConstructorDeclarationNode>()) {
			throw InternalError("record property: default constructor has invalid AST node");
		}
		const ConstructorDeclarationNode& constructor =
			default_constructor->function_decl.as<ConstructorDeclarationNode>();
		if (constructor.was_defaulted_on_first_declaration()) {
			return true;
		}
		if (constructor.is_explicitly_defaulted()) {
			return false;
		}
		if (constructor.is_implicit()) {
			return !struct_info->hasUserDeclaredConstructor();
		}
		return false;
	}
	// A class with a user-declared constructor has no implicit default
	// constructor. This includes a deleted copy/move constructor, which is
	// recorded in StructTypeInfo even though it has no callable AST entry.
	return !struct_info->hasUserDeclaredConstructor();
}

// A default member initializer that value- or default-constructs its member
// runs that class's default constructor. Detected structurally so the nothrow
// walk can include it; other initializer expressions need expression-level
// noexcept evaluation and stay deferred.
bool defaultInitializerIsDefaultConstruction(const ASTNode& initializer) {
	if (initializer.is<InitializerListNode>()) {
		return initializer.as<InitializerListNode>().initializers().empty();
	}
	if (initializer.is<ExpressionNode>()) {
		const ExpressionNode& expression = initializer.as<ExpressionNode>();
		if (const auto* constructor_call =
				std::get_if<ConstructorCallNode>(&expression)) {
			if (const InitializerListNode* initializer_list = constructor_call->aggregateInitializer()) {
				return initializer_list->initializers().empty();
			}
			return constructor_call->arguments().empty();
		}
	}
	return false;
}

// The constructor selected by a class-type default member initializer. The
// parser records the selection for a non-default initializer so the nothrow
// walk can read the constructor's exception specification; an initializer whose
// selection the parser could not resolve returns null and stays deferred.
const ConstructorDeclarationNode* defaultInitializerResolvedConstructor(const ASTNode& initializer) {
	if (const auto* init_list = initializer.get_if<InitializerListNode>()) {
		return init_list->resolved_constructor();
	}
	if (const auto* expression = initializer.get_if<ExpressionNode>()) {
		if (const auto* constructor_call = std::get_if<ConstructorCallNode>(expression)) {
			return constructor_call->resolved_constructor();
		}
	}
	return nullptr;
}

// Whether the copy or move construction of a class, following implicitly-defined
// special members, can throw. A user-provided subobject constructor states its
// own exception specification; an implicit or defaulted one is followed
// recursively. Uses an explicit worklist so subobject depth stays off the native
// stack.
bool recordNothrowCopyOrMoveConstruction(const StructTypeInfo& root, bool prefer_move, CVQualifier source_cv) {
	const StructWalkOutcome outcome = walkStructSubobjects(&root, StructWalkOptions{StructWalkFlags::FollowMembers, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& info, StructWalkQueue&) {
			SemanticAnalysis* sema = requireFrontendContext().semanticAnalysis();
			SemanticConstructorSelectionDetails details;
			const ConstructorDeclarationNode* constructor = sema != nullptr
				? sema->selectSameTypeConstructorForClass(info, prefer_move ? ValueCategory::XValue : ValueCategory::LValue,
					source_cv, Token{}, details)
				: nullptr;
			if (constructor != nullptr && constructor->access() != AccessSpecifier::Public) {
				return StructWalkAction::Stop;
			}
			if (constructor != nullptr && !constructor->is_implicit() && !constructor->is_explicitly_defaulted()) {
				if (!constructor->is_noexcept()) {
					return StructWalkAction::Stop;
				}
				return StructWalkAction::SkipSubtree;
			}
			return StructWalkAction::Continue;
		});
	return outcome == StructWalkOutcome::Completed;
}

// Whether a resolved default member initializer selects a potentially-throwing
// constructor. A user-provided constructor states its own exception
// specification; an implicit or defaulted one derives it from the member type's
// copy or move construction. An unresolved selection returns nullopt so the walk
// defers rather than guesses.
std::optional<bool> defaultInitializerConstructorThrows(const ASTNode& initializer, const StructTypeInfo& member_type) {
	const ConstructorDeclarationNode* selected = defaultInitializerResolvedConstructor(initializer);
	if (selected == nullptr) {
		return std::nullopt;
	}
	if (selected->is_implicit() || selected->is_explicitly_defaulted()) {
		return !recordNothrowCopyOrMoveConstruction(member_type, true, CVQualifier::None);
	}
	return !selected->is_noexcept();
}

// Whether any element leaf of an array member's default member initializer
// selects a potentially-throwing constructor. An element leaf that
// default-constructs the element type (a prvalue `T{}` or an empty brace `{}`)
// carries no recorded constructor selection; `schedule_default_construction`
// hands its element type back to the caller's worklist so that type's own
// default construction is classified. Nested brace lists (rows of a
// multidimensional array) are flattened to their leaves with an explicit
// worklist so nesting depth stays off the native stack.
template <typename ScheduleDefaultConstruction>
bool defaultInitializerArrayElementThrows(
	const ASTNode& initializer,
	const StructTypeInfo& element_type,
	ScheduleDefaultConstruction schedule_default_construction) {
	TemplateVector<ASTNode, 4> pending;
	pending.push_back(initializer);
	while (!pending.empty()) {
		const ASTNode element = pending.back();
		pending.pop_back();
		if (defaultInitializerIsDefaultConstruction(element)) {
			if (!schedule_default_construction(element_type)) {
				return true;
			}
			continue;
		}
		if (const auto* nested = element.get_if<InitializerListNode>()) {
			std::ranges::copy(nested->initializers(), std::back_inserter(pending));
			continue;
		}
		const std::optional<bool> throws = defaultInitializerConstructorThrows(element, element_type);
		if (throws.has_value() && *throws) {
			return true;
		}
	}
	return false;
}

// Published canonical facts are immutable for a completed class, so a caller
// that can reach the canonical table may use them to stop at an already
// classified direct subobject instead of walking its whole ancestry again.
struct PublishedRecordFactsLookup {
	CanonicalTypeTable& table;
	mutable FlashCpp::FlatHashTable<TypeIndex, CachedRecordFactsEntry, std::hash<TypeIndex>, std::equal_to<TypeIndex>, 8> cache;

	explicit PublishedRecordFactsLookup(CanonicalTypeTable& table_reference) : table(table_reference) {}
	PublishedRecordFactsLookup(const PublishedRecordFactsLookup&) = delete;
	PublishedRecordFactsLookup& operator=(const PublishedRecordFactsLookup&) = delete;

	std::optional<CanonicalRecordFacts> forType(TypeIndex type_index) const {
		std::optional<CanonicalRecordFacts> cached_facts;
		const bool cache_hit = cache.forEachValue(type_index, [&](const CachedRecordFactsEntry& entry) {
			if (entry.resolved) {
				cached_facts = entry.facts;
			}
			return true;
		});
		if (cache_hit) {
			return cached_facts;
		}
		std::optional<CanonicalRecordFacts> result;
		const TypeInfo* type_info = tryGetTypeInfo(type_index);
		if (type_info != nullptr) {
			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info != nullptr && struct_info->layout_is_complete && !struct_info->has_deferred_base_classes) {
				const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
				if (imported.status == CanonicalTypeImportStatus::Supported && table.hasRecordProperties(imported.type)) {
					result = table.recordProperties(imported.type).facts;
				}
			}
		}
		cache.insert(type_index, CachedRecordFactsEntry{result.value_or(CanonicalRecordFacts::None), result.has_value()});
		return result;
	}
};

struct NoPublishedRecordFacts {
	std::optional<CanonicalRecordFacts> forType(TypeIndex) const {
		return std::nullopt;
	}
};

struct DefaultConstructionPredicate {
	bool operator()(const StructTypeInfo&, const StructMemberFunction*) const {
		return true;
	}
};

struct TrivialDefaultConstructionPredicate {
	bool operator()(const StructTypeInfo& info, const StructMemberFunction*) const {
		return hasTrivialDefaultConstructor(&info);
	}
};

struct NothrowDefaultConstructionPredicate {
	bool operator()(const StructTypeInfo& info, const StructMemberFunction* default_ctor) const {
		if (hasTrivialDefaultConstructor(&info)) {
			return true;
		}
		if (default_ctor != nullptr && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
			const ConstructorDeclarationNode& constructor = default_ctor->function_decl.as<ConstructorDeclarationNode>();
			if (!constructor.is_implicit() && !constructor.is_explicitly_defaulted()) {
				return constructor.is_noexcept();
			}
		}
		return true;
	}
};

// A class whose default constructor is implicit or explicitly defaulted
// inherits its default-construction property from every base class and member
// that constructor initializes. A user-provided default constructor initializes
// its own subobjects, so recursion stops there. Uses an explicit worklist so
// subobject depth does not grow the native stack. `class_property` decides the
// property for one class; the walk owns the shared preconditions (abstract,
// deleted, inaccessible, reference member).
template <typename ClassProperty, typename FactsLookup>
bool recordSubobjectsSatisfyDefaultConstruction(
	const StructTypeInfo& root,
	ClassProperty class_property,
	bool recurse_default_initialized_members,
	const FactsLookup& facts_lookup,
	CanonicalRecordFacts cached_fact) {
	const StructWalkOutcome outcome = walkStructSubobjects(&root, StructWalkOptions{StructWalkFlags::ManualChildEdges, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& info, StructWalkQueue& queue) {
			if (info.is_abstract || info.isDefaultConstructorDeleted()) {
				return StructWalkAction::Stop;
			}
			const StructMemberFunction* default_ctor = info.findDefaultConstructor();
			if (default_ctor != nullptr) {
				if (default_ctor->access != AccessSpecifier::Public) {
					return StructWalkAction::Stop;
				}
			} else if (info.hasUserDeclaredConstructor()) {
				return StructWalkAction::Stop;
			}
			if (!class_property(info, default_ctor)) {
				return StructWalkAction::Stop;
			}
			bool recurse = true;
			if (default_ctor != nullptr && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
				const ConstructorDeclarationNode& constructor = default_ctor->function_decl.as<ConstructorDeclarationNode>();
				if (!constructor.is_implicit() && !constructor.is_explicitly_defaulted()) {
					recurse = false;  // user-provided initializes its own subobjects
				}
			}
			if (!recurse) {
				return StructWalkAction::SkipSubtree;
			}
			auto schedule_type = [&](TypeIndex type_index, StructWalkEdge edge) {
				if (const std::optional<CanonicalRecordFacts> facts = facts_lookup.forType(type_index); facts.has_value()) {
					return hasCanonicalRecordFact(*facts, cached_fact);
				}
				return queue.enqueue(type_index, edge);
			};
			for (const BaseClassSpecifier& base : info.base_classes) {
				if (base.is_deferred) {
					continue;
				}
				if (!schedule_type(base.type_index, StructWalkEdge::Base)) {
					return StructWalkAction::Stop;
				}
			}
			for (const StructMember& member : info.members) {
				if (!info.isPotentiallyConstructedByDefaultConstructor(member)) {
					continue;
				}
				if (member.default_initializer.has_value()) {
					// A default member initializer of a class type that default
					// constructs the member still runs that class's default
					// constructor, so the nothrow answer must include it. A
					// non-default initializer selects another constructor, whose
					// exception specification the parser records on the initializer
					// or, for an implicit or defaulted one, derives from the member
					// type's copy or move construction; an unresolved selection
					// stays deferred.
					if (recurse_default_initialized_members && member.pointer_depth == 0 && is_struct_type(member.type_index.category())) {
						const ASTNode& initializer = *member.default_initializer;
						if (defaultInitializerIsDefaultConstruction(initializer)) {
							if (!schedule_type(member.type_index, StructWalkEdge::Member)) {
								return StructWalkAction::Stop;
							}
						} else if (const StructTypeInfo* member_struct_info = structInfoFromTypeIndex(member.type_index)) {
							if (member.is_array) {
								// Each element leaf either default-constructs the
								// element type or selects a constructor. A
								// default-constructing leaf recurses through the
								// element type's own default construction; a
								// selecting leaf contributes its exception spec.
								const bool element_throws = defaultInitializerArrayElementThrows(
									initializer, *member_struct_info,
									[&](const StructTypeInfo& element_type) {
										if (element_type.own_type_index_.has_value()) {
											return schedule_type(*element_type.own_type_index_, StructWalkEdge::Member);
										}
										queue.enqueue(&element_type, StructWalkEdge::Member);
										return true;
									});
								if (element_throws) {
									return StructWalkAction::Stop;
								}
							} else {
								const std::optional<bool> throws = defaultInitializerConstructorThrows(initializer, *member_struct_info);
								if (throws.has_value() && *throws) {
									return StructWalkAction::Stop;
								}
							}
						}
					}
					continue;
				}
				if (member.is_reference()) {
					return StructWalkAction::Stop;
				}
				if (member.pointer_depth > 0 || !is_struct_type(member.type_index.category())) {
					continue;
				}
				if (!schedule_type(member.type_index, StructWalkEdge::Member)) {
					return StructWalkAction::Stop;
				}
			}
			return StructWalkAction::Continue;
		});
	return outcome == StructWalkOutcome::Completed;
}

bool recordDefaultConstructible(const StructTypeInfo& root) {
	return recordSubobjectsSatisfyDefaultConstruction(
		root,
		DefaultConstructionPredicate{},
		false,
		NoPublishedRecordFacts{},
		CanonicalRecordFacts::None);
}

bool recordTriviallyConstructible(const StructTypeInfo& root) {
	return recordSubobjectsSatisfyDefaultConstruction(
		root,
		TrivialDefaultConstructionPredicate{},
		false,
		NoPublishedRecordFacts{},
		CanonicalRecordFacts::None);
}

bool recordNothrowConstructible(const StructTypeInfo& root) {
	return recordSubobjectsSatisfyDefaultConstruction(
		root,
		NothrowDefaultConstructionPredicate{},
		true,
		NoPublishedRecordFacts{},
		CanonicalRecordFacts::None);
}

template<typename Pred>
bool allRecordSubobjectsSatisfy(const StructTypeInfo* struct_info, Pred pred) {
	if (!struct_info) {
		return false;
	}
	const StructWalkOutcome outcome = walkStructSubobjects(struct_info, StructWalkOptions{StructWalkFlags::FollowMembers, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& current, StructWalkQueue&) {
			return pred(&current) ? StructWalkAction::Continue : StructWalkAction::Stop;
		});
	return outcome == StructWalkOutcome::Completed;
}

bool isStructHasTrivialDestructorImpl(const StructTypeInfo* struct_info) {
	return allRecordSubobjectsSatisfy(struct_info, [](const StructTypeInfo* current) { return hasTrivialDestructorDeclaration(current); });
}

// C++20 class-property walks use an explicit worklist because record nesting
// comes from source input and is not bounded by the native stack. Pointer and
// reference members are scalar indirections and do not add record edges.
bool isStructTriviallyCopyableImpl(const StructTypeInfo* struct_info) {
	return allRecordSubobjectsSatisfy(
		struct_info,
		[](const StructTypeInfo* current) {
			return hasTrivialSpecialMemberSetForCopying(current);
		});
}

// [class.copy.ctor]/11 and [class.dtor]/3: construction or destruction is
// trivial only when it is not user-provided and no virtual function or virtual
// base participates. Copy assignment is irrelevant to the call ABI.
bool hasTrivialCallSpecialMemberSet(const StructTypeInfo* struct_info) {
	if (!struct_info || struct_info->has_vtable || hasVirtualBaseClass(*struct_info)) {
		return false;
	}
	const StructMemberFunction* copy_constructor = struct_info->findCopyConstructor();
	const StructMemberFunction* move_constructor = struct_info->findMoveConstructor();
	// Deleting both copy and move construction makes the class non-trivial for
	// calls. Declaring either special member suppresses the other implicit one,
	// so a deleted copy/move without a surviving user-declared replacement
	// leaves the class without callable same-type construction at all.
	const bool deletes_copy_or_move = struct_info->isCopyConstructorDeleted() || struct_info->isMoveConstructorDeleted();
	if (deletes_copy_or_move && copy_constructor == nullptr && move_constructor == nullptr) {
		return false;
	}
	if (hasNontrivialSameTypeConstructor(*struct_info)) {
		return false;
	}
	return hasTrivialDestructorDeclaration(struct_info);
}

bool isStructTrivialForCallsImpl(const StructTypeInfo* struct_info) {
	return allRecordSubobjectsSatisfy(
		struct_info,
		[](const StructTypeInfo* current) {
			return hasTrivialCallSpecialMemberSet(current);
		});
}

// The parser registers synthesized implicit assignments on ordinary records,
// so inspect the declarations and ignore those synthesized entries. A
// user-declared move member defines copy assignment as deleted unless the copy
// assignment was also declared explicitly ([class.copy.assign]/8).
bool hasUserDeclaredAssignment(const StructTypeInfo& struct_info, bool is_move) {
	const StructMemberFunction* assignment = is_move
		? struct_info.findMoveAssignmentOperator(true)
		: struct_info.findCopyAssignmentOperator(true);
	if (assignment == nullptr) {
		return false;
	}
	if (!assignment->function_decl.is<FunctionDeclarationNode>()) {
		return true;
	}
	const FunctionDeclarationNode& declaration = assignment->function_decl.as<FunctionDeclarationNode>();
	return !declaration.is_implicit() || declaration.is_explicitly_defaulted();
}

// Microsoft x64's recursive subobject requirement: the copied value must have
// a trivial destructor and a trivial, non-deleted copy assignment. A member's
// own default constructor, copy constructor, access, or base classes do not
// disqualify an enclosing record; cl.exe still returns such records in RAX.
bool hasWin64ReturnSubobjectFacts(const StructTypeInfo& struct_info) {
	if (struct_info.has_vtable || struct_info.has_deleted_destructor) {
		return false;
	}
	if (const StructMemberFunction* destructor = struct_info.findDestructor()) {
		if (!destructor->function_decl.is<DestructorDeclarationNode>() ||
			!destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration()) {
			return false;
		}
	}
	for (const StructMember& member : struct_info.members) {
		if (member.isUnnamedOrZeroWidthBitfield()) {
			continue;
		}
		// A const or reference data member deletes the implicit copy assignment.
		if (member.is_reference() || hasCVQualifier(member.member_cv_qualifier, CVQualifier::Const)) {
			return false;
		}
	}
	const bool has_move_constructor = struct_info.findMoveConstructor() != nullptr || struct_info.isMoveConstructorDeleted();
	const bool has_user_move_assignment = hasUserDeclaredAssignment(struct_info, true) || struct_info.isMoveAssignmentDeleted();
	const bool has_user_copy_assignment = hasUserDeclaredAssignment(struct_info, false);
	if (struct_info.isCopyAssignmentDeleted() ||
		((has_move_constructor || has_user_move_assignment) && !has_user_copy_assignment)) {
		return false;
	}
	if (has_user_copy_assignment) {
		const StructMemberFunction* copy_assignment = struct_info.findCopyAssignmentOperator(true);
		if (copy_assignment == nullptr || !copy_assignment->function_decl.is<FunctionDeclarationNode>()) {
			return false;
		}
		// An out-of-line `= default` is user-provided, while defaulting on the
		// first declaration keeps the copy assignment trivial.
		if (!copy_assignment->function_decl.as<FunctionDeclarationNode>().was_defaulted_on_first_declaration()) {
			return false;
		}
	}
	return true;
}

// Microsoft x64's root-record requirements on top of the recursive subobject
// facts. Any user-provided constructor disqualifies the record itself, but not
// an enclosing record that merely contains it as a member.
bool hasWin64ReturnRootFacts(const StructTypeInfo& struct_info) {
	if (struct_info.has_vtable || !struct_info.base_classes.empty()) {
		return false;
	}
	for (const StructMemberFunction& function : struct_info.member_functions) {
		if (!function.is_constructor) {
			continue;
		}
		if (!function.function_decl.is<ConstructorDeclarationNode>()) {
			return false;
		}
		const ConstructorDeclarationNode& declaration = function.function_decl.as<ConstructorDeclarationNode>();
		if (declaration.is_implicit() && !declaration.is_explicitly_defaulted()) {
			continue;
		}
		if (!declaration.was_defaulted_on_first_declaration()) {
			return false;
		}
	}
	for (const StructMember& member : struct_info.members) {
		if (member.isUnnamedOrZeroWidthBitfield()) {
			continue;
		}
		if (member.access != AccessSpecifier::Public) {
			return false;
		}
	}
	return true;
}

bool isStructReturnedInWin64RegistersImpl(const StructTypeInfo* struct_info) {
	if (struct_info == nullptr || !hasWin64ReturnRootFacts(*struct_info)) {
		return false;
	}
	return allRecordSubobjectsSatisfy(
		struct_info,
		[](const StructTypeInfo* current) {
			return hasWin64ReturnSubobjectFacts(*current);
		});
}

// A trivial class is trivially copyable and has no user-declared constructor.
// Apply both checks to the complete record graph in the same iterative walk.
bool isStructTrivialImpl(const StructTypeInfo* struct_info) {
	return allRecordSubobjectsSatisfy(
		struct_info,
		[](const StructTypeInfo* current) {
			return hasTrivialSpecialMemberSetForCopying(current) &&
				hasTrivialDefaultConstructor(current);
		});
}

template <typename FactsLookup>
bool isStructEmptyImpl(const FactsLookup& facts_lookup, const StructTypeInfo* struct_info) {
	if (struct_info == nullptr) {
		return false;
	}
	const StructWalkOptions options{StructWalkFlags::ManualChildEdges, StructWalkOrder::MembersFirst};
	const StructWalkOutcome outcome = walkStructSubobjects(struct_info, options,
		[&](const StructTypeInfo& current, StructWalkQueue& queue) {
			bool has_nonzero_size_data_member = false;
			for (const StructMember& member : current.members) {
				if (StructTypeInfo::isZeroWidthBitfield(member.bitfield_width)) {
					continue;
				}
				if (member.is_no_unique_address && !member.is_array && member.pointer_depth == 0 && !member.is_reference()) {
					if (const std::optional<CanonicalRecordFacts> facts = facts_lookup.forType(member.type_index); facts.has_value()) {
						if (!hasCanonicalRecordFact(*facts, CanonicalRecordFacts::Empty)) {
							has_nonzero_size_data_member = true;
							break;
						}
						continue;
					}
					const TypeInfo* member_type = tryGetTypeInfo(member.type_index);
					const StructTypeInfo* member_struct = member_type == nullptr ? nullptr : member_type->getStructInfo();
					if (member_struct != nullptr) {
						queue.enqueue(member_struct, StructWalkEdge::Member);
						continue;
					}
				}
				has_nonzero_size_data_member = true;
				break;
			}
			if (current.is_union || has_nonzero_size_data_member || current.has_vtable) {
				return StructWalkAction::Stop;
			}
			for (const BaseClassSpecifier& base : current.base_classes) {
				if (base.is_deferred || base.is_virtual) {
					return StructWalkAction::Stop;
				}
				if (const std::optional<CanonicalRecordFacts> facts = facts_lookup.forType(base.type_index); facts.has_value()) {
					if (!hasCanonicalRecordFact(*facts, CanonicalRecordFacts::Empty)) {
						return StructWalkAction::Stop;
					}
					continue;
				}
				const TypeInfo* base_type = tryGetTypeInfo(base.type_index);
				const StructTypeInfo* base_struct = base_type == nullptr ? nullptr : base_type->getStructInfo();
				if (base_struct == nullptr) {
					return StructWalkAction::Stop;
				}
				queue.enqueue(base_struct, StructWalkEdge::Base);
			}
			return StructWalkAction::Continue;
		});
	return outcome == StructWalkOutcome::Completed;
}

bool isStructEmptyImpl(const StructTypeInfo* struct_info) {
	return isStructEmptyImpl(NoPublishedRecordFacts{}, struct_info);
}

bool isStructDestructibleImpl(const StructTypeInfo* struct_info, bool is_root) {
	if (struct_info == nullptr || struct_info->has_deleted_destructor) {
		return false;
	}
	const StructMemberFunction* destructor = struct_info->findDestructor();
	return destructor == nullptr || !is_root || destructor->access == AccessSpecifier::Public;
}

bool isStructTriviallyDestructibleImpl(const StructTypeInfo* struct_info, bool is_root) {
	if (!struct_info) {
		return false;
	}
	const StructWalkOutcome outcome = walkStructSubobjects(struct_info,
		StructWalkOptions{StructWalkFlags::FollowMembers, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& current, StructWalkQueue&) {
			if (current.has_deleted_destructor) {
				return StructWalkAction::Stop;
			}
			if (const StructMemberFunction* destructor = current.findDestructor()) {
				if (is_root && &current == struct_info && destructor->access != AccessSpecifier::Public) {
					return StructWalkAction::Stop;
				}
				if (destructor->is_virtual || !destructor->function_decl.is<DestructorDeclarationNode>() ||
					!destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration()) {
					return StructWalkAction::Stop;
				}
			}
			if (structHasDeferredBase(current)) {
				return StructWalkAction::Stop;
			}
			return StructWalkAction::Continue;
		});
	return outcome == StructWalkOutcome::Completed;
}

bool hasVirtualDestructorImpl(const StructTypeInfo* struct_info) {
	if (!struct_info) {
		return false;
	}
	bool found = false;
	walkStructSubobjects(struct_info, StructWalkOptions{StructWalkFlags::SkipInvalidChildren, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& current, StructWalkQueue&) {
			if (const StructMemberFunction* destructor = current.findDestructor(); destructor && destructor->is_virtual) {
				found = true;
				return StructWalkAction::Stop;
			}
			return StructWalkAction::Continue;
		});
	return found;
}

bool isStructNothrowDestructibleImpl(const StructTypeInfo* struct_info, bool is_root) {
	if (struct_info == nullptr) {
		return true;
	}
	const StructWalkOutcome outcome = walkStructSubobjects(struct_info,
		StructWalkOptions{StructWalkFlags::FollowMembers, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& current, StructWalkQueue&) {
			if (current.has_deleted_destructor) {
				return StructWalkAction::Stop;
			}
			const StructMemberFunction* destructor = current.findDestructor();
			if (destructor != nullptr) {
				if (is_root && &current == struct_info && destructor->access != AccessSpecifier::Public) {
					return StructWalkAction::Stop;
				}
				if (!destructor->function_decl.is<DestructorDeclarationNode>()) {
					throw InternalError("record property: destructor has invalid AST node");
				}
				const DestructorDeclarationNode& declaration = destructor->function_decl.as<DestructorDeclarationNode>();
				if (declaration.has_noexcept_specifier()) {
					if (!declaration.is_noexcept()) {
						return StructWalkAction::Stop;
					}
					return StructWalkAction::SkipSubtree;
				}
			}
			if (structHasDeferredBase(current)) {
				return StructWalkAction::Stop;
			}
			return StructWalkAction::Continue;
		});
	return outcome == StructWalkOutcome::Completed;
}

bool isStructStandardLayoutImpl(const StructTypeInfo* struct_info);

constexpr CanonicalRecordMemberFacts kTrivialScalarSubobjectFacts =
	CanonicalRecordMemberFacts::TriviallyCopyable | CanonicalRecordMemberFacts::Trivial |
	CanonicalRecordMemberFacts::Destructible | CanonicalRecordMemberFacts::TriviallyDestructible |
	CanonicalRecordMemberFacts::NothrowDestructible | CanonicalRecordMemberFacts::HasTrivialDestructor |
	CanonicalRecordMemberFacts::DefaultConstructible | CanonicalRecordMemberFacts::TriviallyDefaultConstructible |
	CanonicalRecordMemberFacts::NothrowDefaultConstructible | CanonicalRecordMemberFacts::StandardLayout;

// Compatibility projection used only when the canonical member type cannot be
// represented. Every fact here is still keyed by the same member ordinal.
CanonicalRecordMemberFacts legacySubobjectFacts(const StructTypeInfo* struct_info) {
	if (struct_info == nullptr) {
		return CanonicalRecordMemberFacts::Unknown;
	}
	CanonicalRecordMemberFacts facts = CanonicalRecordMemberFacts::None;
	if (isStructTriviallyCopyableImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::TriviallyCopyable;
	}
	if (isStructTrivialImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::Trivial;
	}
	if (isStructDestructibleImpl(struct_info, true)) {
		facts |= CanonicalRecordMemberFacts::Destructible;
	}
	if (isStructTriviallyDestructibleImpl(struct_info, true)) {
		facts |= CanonicalRecordMemberFacts::TriviallyDestructible;
	}
	if (isStructNothrowDestructibleImpl(struct_info, true)) {
		facts |= CanonicalRecordMemberFacts::NothrowDestructible;
	}
	if (isStructHasTrivialDestructorImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::HasTrivialDestructor;
	}
	if (hasVirtualDestructorImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::HasVirtualDestructor;
	}
	if (struct_info->has_deleted_destructor) {
		facts |= CanonicalRecordMemberFacts::DestructorDeleted;
	}
	if (const StructMemberFunction* destructor = struct_info->findDestructor()) {
		if (destructor->access != AccessSpecifier::Public) {
			facts |= CanonicalRecordMemberFacts::DestructorNonPublic;
		}
		if (!destructor->function_decl.is<DestructorDeclarationNode>() ||
			!destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration()) {
			facts |= CanonicalRecordMemberFacts::DestructorNonTrivial;
		}
	}
	if (recordDefaultConstructible(*struct_info)) {
		facts |= CanonicalRecordMemberFacts::DefaultConstructible;
	}
	if (recordTriviallyConstructible(*struct_info)) {
		facts |= CanonicalRecordMemberFacts::TriviallyDefaultConstructible;
	}
	if (recordNothrowConstructible(*struct_info)) {
		facts |= CanonicalRecordMemberFacts::NothrowDefaultConstructible;
	}
	if (isStructEmptyImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::Empty;
	}
	if (isStructStandardLayoutImpl(struct_info)) {
		facts |= CanonicalRecordMemberFacts::StandardLayout;
	}
	return facts;
}

CanonicalRecordMemberFacts memberFactsFromRecordFacts(CanonicalRecordFacts record_facts) {
	CanonicalRecordMemberFacts facts = CanonicalRecordMemberFacts::None;
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::TriviallyCopyable)) {
		facts |= CanonicalRecordMemberFacts::TriviallyCopyable;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::Trivial)) {
		facts |= CanonicalRecordMemberFacts::Trivial;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::Destructible)) {
		facts |= CanonicalRecordMemberFacts::Destructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::TriviallyDestructible)) {
		facts |= CanonicalRecordMemberFacts::TriviallyDestructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::NothrowDestructible)) {
		facts |= CanonicalRecordMemberFacts::NothrowDestructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::HasTrivialDestructor)) {
		facts |= CanonicalRecordMemberFacts::HasTrivialDestructor;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::HasVirtualDestructor)) {
		facts |= CanonicalRecordMemberFacts::HasVirtualDestructor;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorDeleted)) {
		facts |= CanonicalRecordMemberFacts::DestructorDeleted;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorNonPublic)) {
		facts |= CanonicalRecordMemberFacts::DestructorNonPublic;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorNonTrivial)) {
		facts |= CanonicalRecordMemberFacts::DestructorNonTrivial;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::DefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::TriviallyDefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::TriviallyDefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::NothrowDefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::NothrowDefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::Empty)) {
		facts |= CanonicalRecordMemberFacts::Empty;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::StandardLayout)) {
		facts |= CanonicalRecordMemberFacts::StandardLayout;
	}
	return facts;
}

CanonicalRecordMemberFacts canonicalSubobjectFacts(CanonicalTypeTable& table, TypeId type, const StructTypeInfo* legacy_info) {
	TypeId peeled = table.withoutTopLevelQualifiers(type);
	CanonicalTypeNode node = table.node(peeled);
	while (node.kind == CanonicalTypeKind::Array) {
		peeled = node.child;
		node = table.node(peeled);
	}
	if (node.kind == CanonicalTypeKind::Builtin) {
		return node.builtin == CanonicalBuiltinKind::Void ? CanonicalRecordMemberFacts::Unknown : kTrivialScalarSubobjectFacts;
	}
	if (isCanonicalNonClassSubobject(node.kind)) {
		return kTrivialScalarSubobjectFacts;
	}
	if (node.kind != CanonicalTypeKind::Record && node.kind != CanonicalTypeKind::TemplateSpecialization &&
		node.kind != CanonicalTypeKind::NestedRecord) {
		return legacySubobjectFacts(legacy_info);
	}
	if (!table.hasRecordProperties(peeled)) {
		return legacySubobjectFacts(legacy_info);
	}
	const CanonicalRecordFacts aggregate_record_facts = table.recordProperties(peeled).facts;
	if (hasCanonicalRecordFact(aggregate_record_facts, CanonicalRecordFacts::AggregateTraitFacts)) {
		return memberFactsFromRecordFacts(aggregate_record_facts);
	}
	const std::optional<bool> trivially_copyable = canonicalRecordTrivialityProperty(CanonicalTraitProperty::IsTriviallyCopyable, table, peeled);
	const std::optional<bool> trivial = canonicalRecordTrivialityProperty(CanonicalTraitProperty::IsTrivial, table, peeled);
	const std::optional<bool> destructible = canonicalRecordDestructionProperty(CanonicalTraitProperty::IsDestructible, table, peeled, true);
	const std::optional<bool> trivially_destructible = canonicalRecordDestructionProperty(CanonicalTraitProperty::IsTriviallyDestructible,
		table, peeled, true);
	const std::optional<bool> nothrow_destructible = canonicalRecordDestructionProperty(CanonicalTraitProperty::IsNothrowDestructible,
		table, peeled, true);
	const std::optional<bool> has_virtual_destructor = canonicalRecordDestructionProperty(CanonicalTraitProperty::HasVirtualDestructor,
		table, peeled, false);
	if (!trivially_copyable.has_value() || !trivial.has_value() || !destructible.has_value() ||
		!trivially_destructible.has_value() || !nothrow_destructible.has_value() || !has_virtual_destructor.has_value()) {
		return legacySubobjectFacts(legacy_info);
	}
	CanonicalRecordMemberFacts facts = CanonicalRecordMemberFacts::None;
	if (*trivially_copyable) facts |= CanonicalRecordMemberFacts::TriviallyCopyable;
	if (*trivial) facts |= CanonicalRecordMemberFacts::Trivial;
	if (*destructible) facts |= CanonicalRecordMemberFacts::Destructible;
	if (*trivially_destructible) facts |= CanonicalRecordMemberFacts::TriviallyDestructible;
	if (*nothrow_destructible) facts |= CanonicalRecordMemberFacts::NothrowDestructible;
	if (*has_virtual_destructor) facts |= CanonicalRecordMemberFacts::HasVirtualDestructor;
	const CanonicalRecordFacts record_facts = table.recordProperties(peeled).facts;
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::HasTrivialDestructor)) {
		facts |= CanonicalRecordMemberFacts::HasTrivialDestructor;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorDeleted)) {
		facts |= CanonicalRecordMemberFacts::DestructorDeleted;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorNonPublic)) {
		facts |= CanonicalRecordMemberFacts::DestructorNonPublic;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DestructorNonTrivial)) {
		facts |= CanonicalRecordMemberFacts::DestructorNonTrivial;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::DefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::DefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::TriviallyDefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::TriviallyDefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::NothrowDefaultConstructible)) {
		facts |= CanonicalRecordMemberFacts::NothrowDefaultConstructible;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::Empty)) {
		facts |= CanonicalRecordMemberFacts::Empty;
	}
	if (hasCanonicalRecordFact(record_facts, CanonicalRecordFacts::StandardLayout)) {
		facts |= CanonicalRecordMemberFacts::StandardLayout;
	}
	return facts;
}

CanonicalRecordMemberFacts computeCanonicalMemberFacts(CanonicalTypeTable& table, const StructMember& member) {
	const TypeInfo* type_info = tryGetTypeInfo(member.type_index);
	const StructTypeInfo* legacy_info = type_info == nullptr ? nullptr : type_info->getStructInfo();
	if (!member.canonical_type_id) {
		if (legacy_info != nullptr) {
			return legacySubobjectFacts(legacy_info);
		}
		return is_struct_type(member.type_index.category()) ? CanonicalRecordMemberFacts::Unknown : kTrivialScalarSubobjectFacts;
	}
	TypeId canonical_type = member.canonical_type_id;
	if (type_info != nullptr && table.node(canonical_type).kind == CanonicalTypeKind::TemplateSpecialization) {
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			canonical_type = imported.type;
		}
	}
	return canonicalSubobjectFacts(table, canonical_type, legacy_info);
}

CanonicalRecordMemberFacts computeCanonicalBaseFacts(CanonicalTypeTable& table, const BaseClassSpecifier& base) {
	if (base.is_deferred || !base.type_index.is_valid()) {
		return CanonicalRecordMemberFacts::Unknown;
	}
	const TypeInfo* type_info = tryGetTypeInfo(base.type_index);
	const StructTypeInfo* legacy_info = type_info == nullptr ? nullptr : type_info->getStructInfo();
	if (legacy_info == nullptr) {
		return CanonicalRecordMemberFacts::Unknown;
	}
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
	if (imported.status == CanonicalTypeImportStatus::Supported) {
		return canonicalSubobjectFacts(table, imported.type, legacy_info);
	}
	return legacySubobjectFacts(legacy_info);
}

std::optional<bool> subobjectFactsSatisfy(std::span<const CanonicalRecordMemberFacts> member_facts,
	std::span<const CanonicalRecordMemberFacts> base_facts, CanonicalRecordMemberFacts required) {
	for (const CanonicalRecordMemberFacts facts : member_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, required)) {
			return false;
		}
	}
	for (const CanonicalRecordMemberFacts facts : base_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, required)) {
			return false;
		}
	}
	return true;
}

std::optional<bool> recordPotentiallyConstructedSubobjectsSatisfy(const StructTypeInfo& struct_info,
	std::span<const CanonicalRecordMemberFacts> member_facts,
	std::span<const CanonicalRecordMemberFacts> base_facts, CanonicalRecordMemberFacts required) {
	for (const CanonicalRecordMemberFacts facts : base_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, required)) {
			return false;
		}
	}
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		const StructMember& member = struct_info.members[index];
		if (!struct_info.isPotentiallyConstructedByDefaultConstructor(member)) {
			continue;
		}
		if (member.default_initializer.has_value()) {
			if (required == CanonicalRecordMemberFacts::DefaultConstructible) {
				continue;
			}
			return false;
		}
		if (member.is_reference()) {
			return false;
		}
		if (member.pointer_depth > 0 || !is_struct_type(member.type_index.category())) {
			continue;
		}
		if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(member_facts[index], required)) {
			return false;
		}
	}
	return true;
}

std::optional<bool> memberTypeNothrowDefaultConstruction(const StructTypeInfo& member_struct, TypeIndex type_index,
	const PublishedRecordFactsLookup& facts_lookup) {
	if (const std::optional<CanonicalRecordFacts> facts = facts_lookup.forType(type_index);
		facts.has_value() && hasCanonicalRecordFact(*facts, CanonicalRecordFacts::AggregateDefaultConstructionFacts)) {
		return hasCanonicalRecordFact(*facts, CanonicalRecordFacts::NothrowDefaultConstructible);
	}
	return recordNothrowConstructible(member_struct);
}

std::optional<bool> recordDefaultInitializerNothrow(const StructTypeInfo& struct_info, size_t index,
	std::span<const CanonicalRecordMemberFacts> member_facts, const PublishedRecordFactsLookup& facts_lookup) {
	const StructMember& member = struct_info.members[index];
	if (!member.default_initializer.has_value() || member.pointer_depth > 0 || !is_struct_type(member.type_index.category())) {
		return true;
	}
	const StructTypeInfo* member_struct = structInfoFromTypeIndex(member.type_index);
	if (member_struct == nullptr) {
		return true;
	}
	const ASTNode& initializer = *member.default_initializer;
	if (member.is_array) {
		TemplateVector<ASTNode, 4> pending;
		pending.push_back(initializer);
		while (!pending.empty()) {
			const ASTNode element = pending.back();
			pending.pop_back();
			if (defaultInitializerIsDefaultConstruction(element)) {
				if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
					return std::nullopt;
				}
				if (!hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::NothrowDefaultConstructible)) {
					return false;
				}
				continue;
			}
			if (const auto* nested = element.get_if<InitializerListNode>()) {
				std::ranges::copy(nested->initializers(), std::back_inserter(pending));
				continue;
			}
			const std::optional<bool> throws = defaultInitializerConstructorThrows(element, *member_struct);
			if (throws.has_value() && *throws) {
				return false;
			}
		}
		return true;
	}
	if (defaultInitializerIsDefaultConstruction(initializer)) {
		if (member.is_reference()) {
			return memberTypeNothrowDefaultConstruction(*member_struct, member.type_index, facts_lookup);
		}
		if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		return hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::NothrowDefaultConstructible);
	}
	const std::optional<bool> throws = defaultInitializerConstructorThrows(initializer, *member_struct);
	return !(throws.has_value() && *throws);
}

std::optional<bool> recordPotentiallyConstructedSubobjectsNothrow(const StructTypeInfo& struct_info,
	std::span<const CanonicalRecordMemberFacts> member_facts, std::span<const CanonicalRecordMemberFacts> base_facts,
	const PublishedRecordFactsLookup& facts_lookup) {
	for (const CanonicalRecordMemberFacts facts : base_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::NothrowDefaultConstructible)) {
			return false;
		}
	}
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		const StructMember& member = struct_info.members[index];
		if (!struct_info.isPotentiallyConstructedByDefaultConstructor(member)) {
			continue;
		}
		if (member.default_initializer.has_value()) {
			const std::optional<bool> nothrow = recordDefaultInitializerNothrow(struct_info, index, member_facts, facts_lookup);
			if (!nothrow.has_value()) {
				return std::nullopt;
			}
			if (!*nothrow) {
				return false;
			}
			continue;
		}
		if (member.is_reference()) {
			return false;
		}
		if (member.pointer_depth > 0 || !is_struct_type(member.type_index.category())) {
			continue;
		}
		if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::NothrowDefaultConstructible)) {
			return false;
		}
	}
	return true;
}

bool hasBaseTypeAmongZeroOffsetMembers(const StructTypeInfo* struct_info, const TypeIndexSet& base_subobject_types);

std::optional<bool> recordEmptyFromFacts(const StructTypeInfo& struct_info, std::span<const CanonicalRecordMemberFacts> member_facts,
	std::span<const CanonicalRecordMemberFacts> base_facts) {
	if (struct_info.is_union || struct_info.has_vtable) {
		return false;
	}
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		const StructMember& member = struct_info.members[index];
		if (StructTypeInfo::isZeroWidthBitfield(member.bitfield_width)) {
			continue;
		}
		if (member.is_no_unique_address && !member.is_array && member.pointer_depth == 0 && !member.is_reference()) {
			if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
				return std::nullopt;
			}
			if (!hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Empty)) {
				return false;
			}
			continue;
		}
		return false;
	}
	for (size_t index = 0; index < struct_info.base_classes.size(); ++index) {
		if (struct_info.base_classes[index].is_virtual) {
			return false;
		}
		if (index >= base_facts.size() || hasCanonicalRecordMemberFact(base_facts[index], CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(base_facts[index], CanonicalRecordMemberFacts::Empty)) {
			return false;
		}
	}
	return true;
}

std::optional<bool> recordStandardLayoutFromFacts(const StructTypeInfo& struct_info, std::span<const CanonicalRecordMemberFacts> member_facts,
	std::span<const CanonicalRecordMemberFacts> base_facts) {
	if (struct_info.has_vtable) {
		return false;
	}
	std::vector<const StructTypeInfo*> pending{&struct_info};
	TypeIndexSet base_subobject_types;
	const StructTypeInfo* data_member_owner = nullptr;
	std::optional<AccessSpecifier> data_member_access;
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		pending.pop_back();
		if (current == nullptr) {
			return std::nullopt;
		}
		if (current->has_vtable) {
			return false;
		}
		if (!current->members.empty()) {
			if (data_member_owner != nullptr && data_member_owner != current) {
				return false;
			}
			data_member_owner = current;
		}
		for (size_t index = 0; index < current->members.size(); ++index) {
			const StructMember& member = current->members[index];
			if (member.is_reference()) {
				return false;
			}
			if (data_member_access.has_value() && *data_member_access != member.access) {
				return false;
			}
			data_member_access = member.access;
			if (member.pointer_depth > 0 || !is_struct_type(member.type_index.category())) {
				continue;
			}
			if (current != &struct_info) {
				continue;
			}
			if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
				return std::nullopt;
			}
			if (!hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::StandardLayout)) {
				return false;
			}
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (base.is_deferred || base.is_virtual || !base_subobject_types.insert(base.type_index)) {
				return false;
			}
			const TypeInfo* base_type = tryGetTypeInfo(base.type_index);
			const StructTypeInfo* base_struct = base_type == nullptr ? nullptr : base_type->getStructInfo();
			if (base_struct == nullptr) {
				return std::nullopt;
			}
			pending.push_back(base_struct);
		}
	}
	for (const CanonicalRecordMemberFacts facts : base_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::StandardLayout)) {
			return false;
		}
	}
	if (hasBaseTypeAmongZeroOffsetMembers(&struct_info, base_subobject_types)) {
		return false;
	}
	return true;
}

bool hasBaseTypeAmongZeroOffsetMembers(
	const StructTypeInfo* struct_info,
	const TypeIndexSet& base_subobject_types) {
	std::vector<TypeIndex> zero_offset_member_types;
	bool found_missing_member_type = false;
	walkStructSubobjects(struct_info, StructWalkOptions{StructWalkFlags::ManualChildEdges, StructWalkOrder::MembersFirst},
		[&](const StructTypeInfo& current, StructWalkQueue& queue) {
			for (size_t index = 0; index < current.members.size(); ++index) {
				const StructMember& member = current.members[index];
				if (!current.is_union && index != 0 && !member.is_no_unique_address) {
					continue;
				}
				if (member.pointer_depth > 0 || member.is_reference() || !is_struct_type(member.type_index.category())) {
					continue;
				}

				zero_offset_member_types.push_back(member.type_index);
				const TypeInfo* member_type = tryGetTypeInfo(member.type_index);
				const StructTypeInfo* member_struct = member_type ? member_type->getStructInfo() : nullptr;
				if (!member_struct) {
					found_missing_member_type = true;
					return StructWalkAction::Stop;
				}
				queue.enqueue(member_struct, StructWalkEdge::Member);
			}
			return StructWalkAction::Continue;
		});
	if (found_missing_member_type) {
		return true;
	}
	for (TypeIndex member_type : zero_offset_member_types) {
		if (base_subobject_types.contains(member_type)) {
			return true;
		}
	}
	return false;
}

bool isStructStandardLayoutImpl(const StructTypeInfo* struct_info) {
	if (!struct_info)
		return false;

	std::vector<const StructTypeInfo*> pending_roots{struct_info};
	StructInfoSet checked_roots;
	while (!pending_roots.empty()) {
		const StructTypeInfo* root = pending_roots.back();
		pending_roots.pop_back();
		if (!root || !checked_roots.insert(root))
			continue;

		std::vector<const StructTypeInfo*> inheritance_worklist{root};
		TypeIndexSet base_subobject_types;
		const StructTypeInfo* data_member_owner = nullptr;
		std::optional<AccessSpecifier> data_member_access;
		while (!inheritance_worklist.empty()) {
			const StructTypeInfo* current = inheritance_worklist.back();
			inheritance_worklist.pop_back();
			if (!current || current->has_vtable)
				return false;
			if (!current->members.empty()) {
				if (data_member_owner && data_member_owner != current)
					return false;
				data_member_owner = current;
			}

			for (const StructMember& member : current->members) {
				if (member.is_reference())
					return false;
				if (data_member_access.has_value() &&
					*data_member_access != member.access) {
					return false;
				}
				data_member_access = member.access;
				if (member.pointer_depth > 0 ||
					!is_struct_type(member.type_index.category())) {
					continue;
				}
				const TypeInfo* member_type = tryGetTypeInfo(member.type_index);
				const StructTypeInfo* member_struct = member_type ? member_type->getStructInfo() : nullptr;
				if (!member_struct)
					return false;
				pending_roots.push_back(member_struct);
			}

			for (const BaseClassSpecifier& base : current->base_classes) {
				if (base.is_deferred || base.is_virtual || !base_subobject_types.insert(base.type_index)) {
					return false;
				}
				const TypeInfo* base_type = tryGetTypeInfo(base.type_index);
				const StructTypeInfo* base_struct = base_type ? base_type->getStructInfo() : nullptr;
				if (!base_struct)
					return false;
				inheritance_worklist.push_back(base_struct);
			}
		}
		if (hasBaseTypeAmongZeroOffsetMembers(root, base_subobject_types))
			return false;
	}
	return true;
}

template <typename FactsLookup>
bool isStructStandardLayoutWithPublishedFacts(
	const FactsLookup& facts_lookup,
	const StructTypeInfo* struct_info) {
	if (struct_info != nullptr && !struct_info->has_vtable && !struct_info->is_union &&
		struct_info->members.empty() && struct_info->base_classes.size() == 1) {
		const BaseClassSpecifier& base = struct_info->base_classes.front();
		if (!base.is_deferred && !base.is_virtual) {
			if (const std::optional<CanonicalRecordFacts> facts = facts_lookup.forType(base.type_index); facts.has_value()) {
				return hasCanonicalRecordFact(*facts, CanonicalRecordFacts::StandardLayout);
			}
		}
	}
	return isStructStandardLayoutImpl(struct_info);
}


} // namespace

bool typeTraitHasDependentOperands(const TypeTraitExprNode& trait_expr) {
	bool dependent = false;
	ExpressionStructure::visitExpressionChildren(
		ExpressionNode(trait_expr),
		[&](ExpressionStructure::ExpressionChildRole, const ASTNode& node) {
			if (!node.is<TypeSpecifierNode>() ||
				isDependentTypeTraitOperand(node.as<TypeSpecifierNode>())) {
				dependent = true;
			}
		});
	return dependent;
}

namespace {

std::optional<bool> tryPublishedRecordTraitFact(const StructTypeInfo* struct_info, CanonicalRecordFacts fact) {
	if (struct_info == nullptr || !struct_info->own_type_index_.has_value()) {
		return std::nullopt;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	const TypeInfo* type_info = tryGetTypeInfo(*struct_info->own_type_index_);
	if (type_info == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
	if (imported.status != CanonicalTypeImportStatus::Supported || !table.hasRecordProperties(imported.type)) {
		return std::nullopt;
	}
	const CanonicalRecordFacts facts = table.recordProperties(imported.type).facts;
	if (!hasCanonicalRecordFact(facts, CanonicalRecordFacts::AggregateTraitFacts)) {
		return std::nullopt;
	}
	return hasCanonicalRecordFact(facts, fact);
}

} // namespace

bool isStructTriviallyCopyable(const StructTypeInfo* struct_info) {
	if (const std::optional<bool> fact = tryPublishedRecordTraitFact(struct_info, CanonicalRecordFacts::TriviallyCopyable);
		fact.has_value()) {
		return *fact;
	}
	return isStructTriviallyCopyableImpl(struct_info);
}

bool isStructTrivial(const StructTypeInfo* struct_info) {
	if (const std::optional<bool> fact = tryPublishedRecordTraitFact(struct_info, CanonicalRecordFacts::Trivial);
		fact.has_value()) {
		return *fact;
	}
	return isStructTrivialImpl(struct_info);
}

bool isStructTrivialForCalls(const StructTypeInfo* struct_info) {
	return isStructTrivialForCallsImpl(struct_info);
}

bool isStructReturnedInWin64Registers(const StructTypeInfo* struct_info) {
	return isStructReturnedInWin64RegistersImpl(struct_info);
}

bool isStructNothrowDestructible(const StructTypeInfo* struct_info) {
	if (const std::optional<bool> fact = tryPublishedRecordTraitFact(struct_info, CanonicalRecordFacts::NothrowDestructible);
		fact.has_value()) {
		return *fact;
	}
	return isStructNothrowDestructibleImpl(struct_info, true);
}

bool hasStructTrivialDestructor(const StructTypeInfo* struct_info) {
	if (const auto fact = tryPublishedRecordTraitFact(struct_info, CanonicalRecordFacts::HasTrivialDestructor)) {
		return *fact;
	}
	return isStructHasTrivialDestructorImpl(struct_info);
}

bool hasStructVirtualDestructor(const StructTypeInfo* struct_info) {
	if (const std::optional<bool> fact = tryPublishedRecordTraitFact(struct_info, CanonicalRecordFacts::HasVirtualDestructor); fact.has_value()) {
		return *fact;
	}
	return hasVirtualDestructorImpl(struct_info);
}

bool unionHasDeletedImplicitDestructor(const StructTypeInfo& struct_info) {
	if (const StructMemberFunction* destructor = struct_info.findDestructor();
		destructor != nullptr && destructor->function_decl.is<DestructorDeclarationNode>() &&
		!destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration()) {
		return false;
	}
	for (const StructMember& member : struct_info.members) {
		if ((!struct_info.is_union && !member.anonymous_union_group_index.has_value()) ||
			StructTypeInfo::isZeroWidthBitfield(member.bitfield_width) ||
			member.pointer_depth > 0 || member.is_reference()) {
			continue;
		}
		const TypeInfo* member_type = tryGetTypeInfo(member.type_index);
		const StructTypeInfo* member_struct = member_type == nullptr ? nullptr : member_type->getStructInfo();
		if (member_struct != nullptr && !isStructTriviallyDestructibleImpl(member_struct, true)) {
			return true;
		}
	}
	return false;
}

std::optional<bool> recordMembersSatisfyMemberFacts(std::span<const CanonicalRecordMemberFacts> member_facts, CanonicalRecordMemberFacts required) {
	for (const CanonicalRecordMemberFacts facts : member_facts) {
		if (hasCanonicalRecordMemberFact(facts, CanonicalRecordMemberFacts::Unknown)) {
			return std::nullopt;
		}
		if (!hasCanonicalRecordMemberFact(facts, required)) {
			return false;
		}
	}
	return true;
}

bool recordBasesSatisfyHasTrivialDestructor(const StructTypeInfo& struct_info, const PublishedRecordFactsLookup& facts_lookup) {
	for (const BaseClassSpecifier& base : struct_info.base_classes) {
		if (base.is_deferred) {
			continue;
		}
		if (const std::optional<CanonicalRecordFacts> base_facts = facts_lookup.forType(base.type_index);
			base_facts.has_value()) {
			if (!hasCanonicalRecordFact(*base_facts, CanonicalRecordFacts::HasTrivialDestructor)) {
				return false;
			}
			continue;
		}
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		const StructTypeInfo* base_struct_info = base_type_info == nullptr ? nullptr : base_type_info->getStructInfo();
		if (base_struct_info == nullptr || !isStructHasTrivialDestructorImpl(base_struct_info)) {
			return false;
		}
	}
	return true;
}

bool unionHasDeletedImplicitDestructorFromFacts(const StructTypeInfo& struct_info, std::span<const CanonicalRecordMemberFacts> member_facts) {
	if (const StructMemberFunction* destructor = struct_info.findDestructor();
		destructor != nullptr && destructor->function_decl.is<DestructorDeclarationNode>() &&
		!destructor->function_decl.as<DestructorDeclarationNode>().was_defaulted_on_first_declaration()) {
		return false;
	}
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		const StructMember& member = struct_info.members[index];
		if ((!struct_info.is_union && !member.anonymous_union_group_index.has_value()) ||
			StructTypeInfo::isZeroWidthBitfield(member.bitfield_width) || member.pointer_depth > 0 || member.is_reference()) {
			continue;
		}
		if (index >= member_facts.size() || hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::Unknown)) {
			return unionHasDeletedImplicitDestructor(struct_info);
		}
		if (!hasCanonicalRecordMemberFact(member_facts[index], CanonicalRecordMemberFacts::TriviallyDestructible)) {
			return true;
		}
	}
	return false;
}

template <typename FactsLookup>
CanonicalRecordFacts computeCanonicalRecordFactsWithLookup(const StructTypeInfo& struct_info, const FactsLookup& facts_lookup,
	CanonicalTypeTable& table, std::span<const CanonicalRecordMemberFacts> member_facts) {
	CanonicalRecordFacts facts = CanonicalRecordFacts::None;
	std::vector<CanonicalRecordMemberFacts> base_facts;
	base_facts.reserve(struct_info.base_classes.size());
	for (const BaseClassSpecifier& base : struct_info.base_classes) {
		base_facts.push_back(computeCanonicalBaseFacts(table, base));
	}
	const bool is_standard_layout = [&] {
		if (const std::optional<bool> schema_layout = recordStandardLayoutFromFacts(struct_info, member_facts, base_facts); schema_layout.has_value()) {
			return *schema_layout;
		}
		return isStructStandardLayoutWithPublishedFacts(facts_lookup, &struct_info);
	}();
	const bool has_union_variants = struct_info.is_union || std::ranges::any_of(struct_info.members, [](const StructMember& member) {
		return member.anonymous_union_group_index.has_value();
	});
	const bool union_deleted = has_union_variants && unionHasDeletedImplicitDestructorFromFacts(struct_info, member_facts);
	if (struct_info.has_deleted_destructor || union_deleted) {
		facts |= CanonicalRecordFacts::DestructorDeleted;
	}
	const bool has_trivial_special_members = hasTrivialSpecialMemberSetForCopying(&struct_info);
	if (has_trivial_special_members) {
		facts |= CanonicalRecordFacts::TrivialCopyingSpecialMembers;
	}
	const bool has_trivial_default_constructor = hasTrivialDefaultConstructor(&struct_info);
	if (has_trivial_default_constructor) {
		facts |= CanonicalRecordFacts::TrivialDefaultConstructor;
	}
	bool has_trivial_destructor = hasTrivialDestructorDeclaration(&struct_info);
	if (has_trivial_destructor) {
		const std::optional<bool> members = recordMembersSatisfyMemberFacts(member_facts, CanonicalRecordMemberFacts::HasTrivialDestructor);
		if (!members.has_value()) {
			has_trivial_destructor = isStructHasTrivialDestructorImpl(&struct_info);
		} else {
			has_trivial_destructor = *members && recordBasesSatisfyHasTrivialDestructor(struct_info, facts_lookup);
		}
	}
	if (has_trivial_destructor) {
		facts |= CanonicalRecordFacts::HasTrivialDestructor;
	}
	if (const StructMemberFunction* destructor = struct_info.findDestructor()) {
		if (destructor->access != AccessSpecifier::Public) {
			facts |= CanonicalRecordFacts::DestructorNonPublic;
		}
		if (destructor->is_virtual) {
			facts |= CanonicalRecordFacts::DestructorVirtual;
		}
		if (!destructor->function_decl.is<DestructorDeclarationNode>()) {
			throw InternalError("record property: destructor has invalid AST node");
		}
		const DestructorDeclarationNode& declaration = destructor->function_decl.as<DestructorDeclarationNode>();
		if (!declaration.was_defaulted_on_first_declaration()) {
			facts |= CanonicalRecordFacts::DestructorNonTrivial;
		}
		if (declaration.has_noexcept_specifier()) {
			facts |= CanonicalRecordFacts::DestructorHasNoexceptSpecifier;
			if (declaration.is_noexcept()) {
				facts |= CanonicalRecordFacts::DestructorNoexcept;
			}
		}
	}
	const bool destructor_deleted = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorDeleted);
	const bool destructor_non_public = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNonPublic);
	const bool destructor_virtual = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorVirtual);
	const bool destructor_non_trivial = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNonTrivial);
	const bool destructor_has_noexcept_specifier = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorHasNoexceptSpecifier);
	const bool destructor_noexcept = hasCanonicalRecordFact(facts, CanonicalRecordFacts::DestructorNoexcept);
	bool aggregate_known = true;
	const auto aggregate_fact = [&](bool own_value, CanonicalRecordMemberFacts required) {
		if (!own_value) {
			return false;
		}
		const std::optional<bool> subobjects = subobjectFactsSatisfy(member_facts, base_facts, required);
		if (!subobjects.has_value()) {
			aggregate_known = false;
			return false;
		}
		return *subobjects;
	};
	const bool trivially_copyable = aggregate_fact(has_trivial_special_members, CanonicalRecordMemberFacts::TriviallyCopyable);
	const bool trivial = aggregate_fact(has_trivial_special_members && has_trivial_default_constructor, CanonicalRecordMemberFacts::Trivial);
	const bool destructible = aggregate_fact(!destructor_deleted && !destructor_non_public, CanonicalRecordMemberFacts::Destructible);
	const bool trivially_destructible = aggregate_fact(
		!destructor_deleted && !destructor_non_public && !destructor_virtual && !destructor_non_trivial, CanonicalRecordMemberFacts::TriviallyDestructible);
	const bool nothrow_destructible = aggregate_fact(
		!destructor_deleted && !destructor_non_public && (!destructor_has_noexcept_specifier || destructor_noexcept),
		CanonicalRecordMemberFacts::NothrowDestructible);
	bool has_virtual_destructor = destructor_virtual;
	if (!has_virtual_destructor) {
		for (const CanonicalRecordMemberFacts base_fact : base_facts) {
			if (hasCanonicalRecordMemberFact(base_fact, CanonicalRecordMemberFacts::Unknown)) {
				aggregate_known = false;
				continue;
			}
			if (hasCanonicalRecordMemberFact(base_fact, CanonicalRecordMemberFacts::HasVirtualDestructor)) {
				has_virtual_destructor = true;
			}
		}
	}
	if (aggregate_known) {
		if (trivially_copyable) facts |= CanonicalRecordFacts::TriviallyCopyable;
		if (trivial) facts |= CanonicalRecordFacts::Trivial;
		if (trivial && is_standard_layout) facts |= CanonicalRecordFacts::Pod;
		if (destructible) facts |= CanonicalRecordFacts::Destructible;
		if (trivially_destructible) facts |= CanonicalRecordFacts::TriviallyDestructible;
		if (nothrow_destructible) facts |= CanonicalRecordFacts::NothrowDestructible;
		if (has_virtual_destructor) facts |= CanonicalRecordFacts::HasVirtualDestructor;
		facts |= CanonicalRecordFacts::AggregateTraitFacts;
	}
	if (struct_info.has_vtable) {
		facts |= CanonicalRecordFacts::Polymorphic;
	}
	if (struct_info.is_final) {
		facts |= CanonicalRecordFacts::Final;
	}
	if (struct_info.is_abstract) {
		facts |= CanonicalRecordFacts::Abstract;
	}
	if (is_standard_layout) {
		facts |= CanonicalRecordFacts::StandardLayout;
	}
	if (struct_info.isAggregate()) {
		facts |= CanonicalRecordFacts::Aggregate;
	}
	const bool is_empty = [&] {
		if (const std::optional<bool> schema_empty = recordEmptyFromFacts(struct_info, member_facts, base_facts); schema_empty.has_value()) {
			return *schema_empty;
		}
		return isStructEmptyImpl(facts_lookup, &struct_info);
	}();
	if (is_empty) {
		facts |= CanonicalRecordFacts::Empty;
	}
	bool default_facts_known = true;
	bool default_constructible = false;
	bool trivially_default_constructible = false;
	bool nothrow_default_constructible = false;
	const auto apply_subobject_default_construction = [&] {
		default_constructible = true;
		trivially_default_constructible = hasTrivialDefaultConstructor(&struct_info);
		nothrow_default_constructible = true;
		const std::optional<bool> members_default = recordPotentiallyConstructedSubobjectsSatisfy(
			struct_info, member_facts, base_facts, CanonicalRecordMemberFacts::DefaultConstructible);
		const std::optional<bool> members_trivial = recordPotentiallyConstructedSubobjectsSatisfy(
			struct_info, member_facts, base_facts, CanonicalRecordMemberFacts::TriviallyDefaultConstructible);
		const std::optional<bool> members_nothrow = recordPotentiallyConstructedSubobjectsNothrow(struct_info, member_facts, base_facts, facts_lookup);
		if (!members_default.has_value() || !members_trivial.has_value() || !members_nothrow.has_value()) {
			default_facts_known = false;
			return;
		}
		default_constructible = *members_default;
		trivially_default_constructible = trivially_default_constructible && *members_trivial;
		nothrow_default_constructible = *members_nothrow;
	};
	if (default_facts_known) {
		if (struct_info.is_abstract || struct_info.isDefaultConstructorDeleted()) {
			default_facts_known = true;
		} else {
			const StructMemberFunction* default_constructor = struct_info.findDefaultConstructor();
			if (default_constructor != nullptr) {
				if (default_constructor->access != AccessSpecifier::Public ||
					!default_constructor->function_decl.is<ConstructorDeclarationNode>()) {
					default_facts_known = false;
				} else {
					const ConstructorDeclarationNode& constructor =
						default_constructor->function_decl.as<ConstructorDeclarationNode>();
					if (!constructor.is_implicit() && !constructor.is_explicitly_defaulted()) {
						default_constructible = true;
						nothrow_default_constructible = constructor.is_noexcept();
					} else {
						apply_subobject_default_construction();
					}
				}
			} else if (struct_info.hasUserDeclaredConstructor()) {
				default_facts_known = true;
			} else {
				apply_subobject_default_construction();
			}
		}
	}
	if (default_facts_known) {
		if (default_constructible) facts |= CanonicalRecordFacts::DefaultConstructible;
		if (trivially_default_constructible) facts |= CanonicalRecordFacts::TriviallyDefaultConstructible;
		if (nothrow_default_constructible) facts |= CanonicalRecordFacts::NothrowDefaultConstructible;
		facts |= CanonicalRecordFacts::AggregateDefaultConstructionFacts;
	} else {
		if (recordSubobjectsSatisfyDefaultConstruction(struct_info, DefaultConstructionPredicate{}, false, facts_lookup,
				CanonicalRecordFacts::DefaultConstructible)) {
			facts |= CanonicalRecordFacts::DefaultConstructible;
		}
		if (recordSubobjectsSatisfyDefaultConstruction(struct_info, TrivialDefaultConstructionPredicate{}, false, facts_lookup,
				CanonicalRecordFacts::TriviallyDefaultConstructible)) {
			facts |= CanonicalRecordFacts::TriviallyDefaultConstructible;
		}
		if (recordSubobjectsSatisfyDefaultConstruction(struct_info, NothrowDefaultConstructionPredicate{}, true, facts_lookup,
				CanonicalRecordFacts::NothrowDefaultConstructible)) {
			facts |= CanonicalRecordFacts::NothrowDefaultConstructible;
		}
	}
	return facts;
}

std::vector<CanonicalRecordMemberFacts> computeCanonicalRecordMemberFacts(CanonicalTypeTable& table, const StructTypeInfo& struct_info) {
	std::vector<CanonicalRecordMemberFacts> facts;
	facts.reserve(struct_info.members.size());
	for (const StructMember& member : struct_info.members) {
		facts.push_back(computeCanonicalMemberFacts(table, member));
	}
	return facts;
}

CanonicalRecordFacts computeCanonicalRecordFacts(CanonicalTypeTable& table, const StructTypeInfo& struct_info,
	std::span<const CanonicalRecordMemberFacts> member_facts) {
	return computeCanonicalRecordFactsWithLookup(struct_info, PublishedRecordFactsLookup{table}, table, member_facts);
}

CanonicalRecordFacts computeCanonicalRecordFacts(CanonicalTypeTable& table, const StructTypeInfo& struct_info) {
	const std::vector<CanonicalRecordMemberFacts> member_facts = computeCanonicalRecordMemberFacts(table, struct_info);
	return computeCanonicalRecordFacts(table, struct_info, member_facts);
}

bool isPseudoDestructorCallNoexcept(const PseudoDestructorCallNode& pseudo_dtor, const SymbolTable& symbols) {
	// Resolve the actual object type first so template specializations and
	// temporary objects do not depend on the destructor-name token.
	if (const StructTypeInfo* struct_info = resolvePseudoDestructorObjectStruct(pseudo_dtor.object(), symbols)) {
		return isStructNothrowDestructible(struct_info);
	}

	// Compatibility path for scalar pseudo-destructors and legacy non-template
	// object shapes where only the destructor type token is available.
	std::string_view type_name = pseudo_dtor.type_name();
	auto it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(type_name));
	if (it != getTypesByNameMap().end()) {
		const StructTypeInfo* struct_info = it->second->getStructInfo();
		if (struct_info) {
			return isStructNothrowDestructible(struct_info);
		}
	}
	return true;	 // Scalar types: pseudo-destructor is a no-op, always noexcept
}

TypeTraitResult evaluateTypeTrait(
	TypeTraitKind kind,
	TypeIndex type_idx,
	bool is_reference,
	bool is_rvalue_reference,
	bool is_lvalue_reference,
	size_t pointer_depth,
	CVQualifier cv_qualifier,
	bool is_array,
	std::optional<size_t> array_size,
	const StructTypeInfo* struct_info) {
	using namespace TypeTraitEval;
	const TypeCategory cat = type_idx.category();
	bool result = false;

	switch (kind) {
	case TypeTraitKind::IsConstantEvaluated:
			// In compile-time context, return true; in runtime context, return false
			// This is context-dependent, so caller should handle this case specially
		return TypeTraitResult::failure();

	case TypeTraitKind::IsCompleteOrUnbounded:
			// __is_complete_or_unbounded evaluates to true if either:
			// 1. T is a complete type, or
			// 2. T is an unbounded array type (e.g. int[])
			// It evaluates to false for:
			// - Incomplete class types
			// - void
			// - Bounded array types with incomplete element types

			// Check for void - always incomplete
		if (cat == TypeCategory::Void && pointer_depth == 0 && !is_reference) {
			return TypeTraitResult::success_false();
		}

			// Check for unbounded array - always returns true
		if (is_array && (!array_size.has_value() || *array_size == 0)) {
			return TypeTraitResult::success_true();
		}

			// Check for incomplete class/struct types
		if (is_struct_type(cat) &&
			(!struct_info || !struct_info->hasCompleteObjectLayout()) &&
			pointer_depth == 0 && !is_reference) {
			return TypeTraitResult::success_false();
		}

			// All other types are considered complete
		return TypeTraitResult::success_true();

	case TypeTraitKind::IsVoid:
		result = (cat == TypeCategory::Void && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsNullptr:
		result = (cat == TypeCategory::Nullptr && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsIntegral:
		result = isIntegral(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsFloatingPoint:
		result = isFloatingPoint(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsArray:
		result = is_array && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsPointer:
		result = (pointer_depth > 0) && !is_reference;
		break;

	case TypeTraitKind::IsLvalueReference:
		result = is_lvalue_reference || (is_reference && !is_rvalue_reference);
		break;

	case TypeTraitKind::IsRvalueReference:
		result = is_rvalue_reference;
		break;

	case TypeTraitKind::IsMemberObjectPointer:
		result = (cat == TypeCategory::MemberObjectPointer && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsMemberFunctionPointer:
		result = (cat == TypeCategory::MemberFunctionPointer && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsEnum:
		result = (cat == TypeCategory::Enum && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsUnion:
		result = struct_info && struct_info->is_union && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsClass:
		result = is_struct_type(cat) &&
				 struct_info && !struct_info->is_union && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsFunction:
		result = (cat == TypeCategory::Function && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsReference:
		result = is_reference || is_rvalue_reference;
		break;

	case TypeTraitKind::IsArithmetic:
		result = isArithmeticType(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsFundamental:
		result = isFundamentalType(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsObject:
		result = (cat != TypeCategory::Function) && (cat != TypeCategory::Void) && !is_reference && !is_rvalue_reference;
		break;

	case TypeTraitKind::IsScalar:
		result = isScalarType(cat, is_reference, pointer_depth);
		break;

	case TypeTraitKind::IsCompound:
		result = !(isFundamentalType(cat) && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsConst:
		result = (cv_qualifier == CVQualifier::Const || cv_qualifier == CVQualifier::ConstVolatile);
		break;

	case TypeTraitKind::IsVolatile:
		result = (cv_qualifier == CVQualifier::Volatile || cv_qualifier == CVQualifier::ConstVolatile);
		break;

	case TypeTraitKind::IsSigned:
		result = isSigned(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsUnsigned:
		result = isUnsigned(cat) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsBoundedArray:
		result = is_array && array_size.has_value() && *array_size > 0 && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsUnboundedArray:
		result = is_array && (!array_size.has_value() || *array_size == 0) && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsPolymorphic:
		result = struct_info && struct_info->has_vtable && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsFinal:
		result = struct_info && struct_info->is_final && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsAbstract:
		result = struct_info && struct_info->is_abstract && !is_reference && pointer_depth == 0;
		break;

	case TypeTraitKind::IsEmpty:
		if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructEmptyImpl(struct_info);
		}
		break;

	case TypeTraitKind::IsAggregate:
		if (struct_info && !is_reference && pointer_depth == 0) {
			result = struct_info->isAggregate();
		} else if (is_array && !is_reference && pointer_depth == 0) {
			result = true;
		}
		break;

	case TypeTraitKind::IsStandardLayout:
		if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructStandardLayoutImpl(struct_info);
		} else if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		}
		break;

	case TypeTraitKind::HasUniqueObjectRepresentations:
		result = (isIntegral(cat) && cat != TypeCategory::Bool && !is_reference && pointer_depth == 0);
		break;

	case TypeTraitKind::IsTriviallyCopyable:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructTriviallyCopyable(struct_info);
		}
		break;

	case TypeTraitKind::IsTrivial:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructTrivial(struct_info);
		}
		break;

	case TypeTraitKind::IsPod:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructTrivial(struct_info) &&
				isStructStandardLayoutImpl(struct_info);
		}
		break;

	case TypeTraitKind::IsLiteralType:
		if (isScalarType(cat, is_reference, pointer_depth) || is_reference) {
			result = true;
		} else if (struct_info && pointer_depth == 0) {
			result = !struct_info->has_vtable && !struct_info->hasUserDefinedConstructor();
		}
		break;

	case TypeTraitKind::IsDestructible:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructDestructibleImpl(struct_info, true);
		}
		break;

	case TypeTraitKind::IsTriviallyDestructible:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructTriviallyDestructibleImpl(struct_info, true);
		}
		break;

	case TypeTraitKind::HasTrivialDestructor:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructHasTrivialDestructorImpl(struct_info);
		}
		break;

	case TypeTraitKind::IsNothrowDestructible:
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;
		} else if (struct_info && !is_reference && pointer_depth == 0) {
			result = isStructNothrowDestructible(struct_info);
		}
		break;

	case TypeTraitKind::HasVirtualDestructor:
		if (struct_info && !is_reference && pointer_depth == 0) {
			result = hasVirtualDestructorImpl(struct_info);
		}
		break;

	case TypeTraitKind::IsConstructible:
	case TypeTraitKind::IsTriviallyConstructible:
	case TypeTraitKind::IsNothrowConstructible:
		// These need variadic type arguments, return failure for simple evaluation
		if (isScalarType(cat, is_reference, pointer_depth)) {
			result = true;  // Scalars are always default constructible
		} else if (struct_info && !struct_info->is_union && !is_reference && pointer_depth == 0) {
			if (kind == TypeTraitKind::IsConstructible) {
				result = !struct_info->hasUserDefinedConstructor() || struct_info->hasConstructor();
			} else {
				result = !struct_info->has_vtable && !struct_info->hasUserDefinedConstructor();
			}
		}
		break;

		// Binary traits and variadic traits need special handling with second type
	case TypeTraitKind::IsBaseOf:
	case TypeTraitKind::IsSame:
	case TypeTraitKind::IsConvertible:
	case TypeTraitKind::IsNothrowConvertible:
	case TypeTraitKind::IsAssignable:
	case TypeTraitKind::IsTriviallyAssignable:
	case TypeTraitKind::IsNothrowAssignable:
	case TypeTraitKind::IsLayoutCompatible:
	case TypeTraitKind::IsPointerInterconvertibleBaseOf:
		// These need the second type argument, return failure
		return TypeTraitResult::failure();

	case TypeTraitKind::UnderlyingType:
		// This returns a type, not a bool, so handle specially
		return TypeTraitResult::failure();

	default:
		return TypeTraitResult::failure();
	}

	return TypeTraitResult{true, result};
}

static bool isDeferredSensitiveRecordTrait(TypeTraitKind kind);

// Convenience overload that takes a TypeSpecifierNode directly
// This extracts all the necessary fields and calls the main evaluateTypeTrait function
TypeTraitResult evaluateTypeTrait(
	TypeTraitKind kind,
	const TypeSpecifierNode& type_spec,
	const StructTypeInfo* struct_info) {
	if (struct_info != nullptr && isDeferredSensitiveRecordTrait(kind) &&
		type_spec.runtime_pointer_depth() == 0 && !type_spec.is_reference() && !type_spec.is_array() &&
		structHasReachableDeferredSubobject(*struct_info)) {
		return TypeTraitResult::failure();
	}
	if (const std::optional<TypeTraitResult> canonical_result =
			tryEvaluateCanonicalStructuralTrait(kind, type_spec);
		canonical_result.has_value()) {
		return *canonical_result;
	}
	return evaluateTypeTrait(
		kind,
		type_spec.type_index(),
		type_spec.is_reference(),
		type_spec.is_rvalue_reference(),
		type_spec.is_lvalue_reference(),
		type_spec.runtime_pointer_depth(),
		type_spec.cv_qualifier(),
		type_spec.is_array(),
		type_spec.array_size(),
		struct_info);
}

namespace {

// Canonical facts behind the scalar/record split of the constructible and
// assignable families. The flat projection cannot supply them: a callable
// pointer is one canonical Pointer level with no flat level, and a member
// pointer has canonical depth zero with a member-pointer pointee even though
// the flat declarator stores one pointer level.
enum class CanonicalTraitOperandStatus : uint8_t {
	Unsupported,
	Invalid,
	Supported,
};

struct CanonicalTraitOperandFacts {
	CanonicalTraitOperandStatus status = CanonicalTraitOperandStatus::Unsupported;
	bool isScalar = false;
	bool isObjectPointer = false;
	bool isMemberPointer = false;
};

CanonicalTraitOperandFacts canonicalTraitOperandFacts(const TypeSpecifierNode& syntax) {
	CanonicalTraitOperandFacts facts;
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return facts;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalTraitOperand(table, syntax);
	if (imported.status == CanonicalTypeImportStatus::Invalid) {
		facts.status = CanonicalTraitOperandStatus::Invalid;
		return facts;
	}
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return facts;
	}
	const CanonicalPointerShape shape = canonicalPointerShape(table, imported.type);
	const std::optional<bool> is_scalar = canonicalNodeSatisfies(CanonicalTraitProperty::IsScalar, table, shapeWithoutReference(table, imported.type));
	if (!is_scalar.has_value()) {
		throw InternalError("canonical trait operand has no scalar classification");
	}
	facts.status = CanonicalTraitOperandStatus::Supported;
	facts.isScalar = *is_scalar;
	facts.isObjectPointer = shape.isPointer();
	facts.isMemberPointer = shape.pointee == CanonicalPointeeKind::MemberPointer;
	return facts;
}

bool isScalarTraitOperand(const CanonicalTraitOperandFacts& facts, const TypeSpecifierNode& syntax) {
	if (facts.status == CanonicalTraitOperandStatus::Supported) {
		return facts.isScalar;
	}
	// Missing canonical shape: UnmigratedNominal, UnmigratedCallable, and
	// Unresolved operands keep the flat compatibility projection until
	// flat-projection-field-deletion removes it.
	return TypeTraitEval::isScalarType(syntax.category(), syntax.is_reference(), syntax.runtime_pointer_depth());
}

} // namespace

static TypeTraitResult evaluateAssignableTrait(
	TypeTraitKind kind,
	const TypeSpecifierNode& target_type,
	const TypeSpecifierNode& source_type) {
	if (target_type.is_const()) {
		return TypeTraitResult::success_false();
	}

	TypeSpecifierNode assigned_type = target_type;
	assigned_type.set_reference_qualifier(ReferenceQualifier::None);
	const CanonicalTraitOperandFacts assigned_facts = canonicalTraitOperandFacts(assigned_type);
	if (assigned_facts.status == CanonicalTraitOperandStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	const bool scalar_assignment =
		target_type.is_lvalue_reference() &&
		isScalarTraitOperand(assigned_facts, assigned_type) &&
		(areSameTypeTraitOperands(assigned_type, source_type) ||
		 can_convert_type(source_type, assigned_type).is_valid);
	if (scalar_assignment) {
		return TypeTraitResult::success_true();
	}

	TypeSpecifierNode source_object_type = source_type;
	source_object_type.set_reference_qualifier(ReferenceQualifier::None);
	source_object_type.set_cv_qualifier(CVQualifier::None);
	const StructTypeInfo* assigned_struct =
		structInfoFromTypeIndex(assigned_type.type_index());
	const bool pointer_shaped_assignment = assigned_facts.status == CanonicalTraitOperandStatus::Supported
		? assigned_facts.isObjectPointer || assigned_facts.isMemberPointer
		: assigned_type.runtime_pointer_depth() != 0;
	if (!assigned_struct ||
		assigned_struct->is_union ||
		pointer_shaped_assignment ||
		!areSameTypeTraitOperands(assigned_type, source_object_type)) {
		return TypeTraitResult::success_false();
	}

	auto assignmentParameterMatchesSource =
		[&source_type](const TypeSpecifierNode& parameter_type) {
			if (parameter_type.type() != source_type.type()) {
				return false;
			}
			if (parameter_type.category() == TypeCategory::Struct &&
				parameter_type.type_index() != source_type.type_index()) {
				return false;
			}
			if (parameter_type.reference_qualifier() == source_type.reference_qualifier()) {
				return parameter_type.cv_qualifier() == source_type.cv_qualifier();
			}
			if (parameter_type.is_lvalue_reference()) {
				if (parameter_type.is_const()) {
					return true;
				}
				return source_type.is_lvalue_reference() && !source_type.is_const();
			}
			if (parameter_type.is_rvalue_reference()) {
				return !source_type.is_lvalue_reference() &&
					(!parameter_type.is_const() || source_type.is_const());
			}
			return false;
		};
	auto assignmentParameterExactlyMatchesSource =
		[&source_type](const TypeSpecifierNode& parameter_type) {
			if (parameter_type.type() != source_type.type()) {
				return false;
			}
			if (parameter_type.category() == TypeCategory::Struct &&
				parameter_type.type_index() != source_type.type_index()) {
				return false;
			}
			ReferenceQualifier source_reference_qualifier = source_type.reference_qualifier();
			if (source_reference_qualifier == ReferenceQualifier::None) {
				source_reference_qualifier = ReferenceQualifier::RValueReference;
			}
			return parameter_type.reference_qualifier() == source_reference_qualifier &&
				parameter_type.cv_qualifier() == source_type.cv_qualifier();
		};
	auto findSelectedAssignmentOperator = [&]() -> const StructMemberFunction* {
		auto isAssignmentCandidate = [](const StructMemberFunction& member_function) {
			return isAssignOperator(member_function.operator_kind) &&
				get_function_decl_node(member_function.function_decl) != nullptr;
		};
		auto parameterMatches = [&](const StructMemberFunction& member_function, bool require_exact) {
			if (!isAssignmentCandidate(member_function)) {
				return false;
			}
			const FunctionDeclarationNode* function_node =
				get_function_decl_node(member_function.function_decl);
			if (function_node->is_implicit()) {
				return false;
			}
			const auto& params = function_node->parameter_nodes();
			if (params.size() != 1 || !params[0].is<DeclarationNode>()) {
				return false;
			}
			const TypeSpecifierNode& parameter_type =
				params[0].as<DeclarationNode>().type_specifier_node();
			return require_exact
				? assignmentParameterExactlyMatchesSource(parameter_type)
				: assignmentParameterMatchesSource(parameter_type);
		};
		auto selected = std::ranges::find_if(
			assigned_struct->member_functions,
			[&](const StructMemberFunction& member_function) {
				return parameterMatches(member_function, true);
			});
		if (selected != assigned_struct->member_functions.end()) {
			return &*selected;
		}
		selected = std::ranges::find_if(
			assigned_struct->member_functions,
			[&](const StructMemberFunction& member_function) {
				return parameterMatches(member_function, false);
			});
		return selected == assigned_struct->member_functions.end()
			? nullptr
			: &*selected;
	};
	const StructMemberFunction* selected_assignment_operator =
		findSelectedAssignmentOperator();

	if (kind == TypeTraitKind::IsAssignable) {
		const bool has_user_assignment =
			assigned_struct->hasCopyAssignmentOperator() ||
			assigned_struct->hasMoveAssignmentOperator();
		return selected_assignment_operator ||
			(!has_user_assignment &&
			 !assigned_struct->isCopyAssignmentDeleted() &&
			 !assigned_struct->isMoveAssignmentDeleted())
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}

	if (kind == TypeTraitKind::IsNothrowAssignable) {
		const bool has_user_assignment =
			assigned_struct->hasCopyAssignmentOperator() ||
			assigned_struct->hasMoveAssignmentOperator();
		if (!has_user_assignment) {
			return (!assigned_struct->has_vtable &&
					!assigned_struct->isCopyAssignmentDeleted() &&
					!assigned_struct->isMoveAssignmentDeleted())
				? TypeTraitResult::success_true()
				: TypeTraitResult::success_false();
		}
		return selected_assignment_operator && selected_assignment_operator->is_noexcept
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}

	return (!assigned_struct->has_vtable &&
			!assigned_struct->hasCopyAssignmentOperator() &&
			!assigned_struct->hasMoveAssignmentOperator() &&
			!assigned_struct->isCopyAssignmentDeleted() &&
			!assigned_struct->isMoveAssignmentDeleted())
		? TypeTraitResult::success_true()
		: TypeTraitResult::success_false();
}

bool isRecordPropertyTraitOwnedBySharedEvaluator(TypeTraitKind kind) {
	switch (kind) {
	case TypeTraitKind::IsTriviallyCopyable:
	case TypeTraitKind::IsTrivial:
	case TypeTraitKind::IsPod:
	case TypeTraitKind::IsStandardLayout:
	case TypeTraitKind::IsAggregate:
	case TypeTraitKind::IsEmpty:
	case TypeTraitKind::IsPolymorphic:
	case TypeTraitKind::IsFinal:
	case TypeTraitKind::IsAbstract:
	case TypeTraitKind::IsDestructible:
	case TypeTraitKind::IsTriviallyDestructible:
	case TypeTraitKind::IsNothrowDestructible:
	case TypeTraitKind::HasTrivialDestructor:
	case TypeTraitKind::HasVirtualDestructor:
	case TypeTraitKind::IsConstructible:
	case TypeTraitKind::IsTriviallyConstructible:
	case TypeTraitKind::IsNothrowConstructible:
	case TypeTraitKind::IsAssignable:
	case TypeTraitKind::IsTriviallyAssignable:
	case TypeTraitKind::IsNothrowAssignable:
		return true;
	default:
		return false;
	}
}

// Whether a single already-resolved argument type can initialize a scalar,
// reference, or pointer target. Shared by the folded and lazy constructibility
// queries. Reached only when the canonical conversion plan cannot decide;
// its flat depth is the named flat-projection-field-deletion compatibility
// path, not a source of canonical pointer presence.
bool constructibleFromArgument(
	const TypeSpecifierNode& target,
	const TypeSpecifierNode& arg) {
	if (target.category() == TypeCategory::Enum &&
		arg.category() == TypeCategory::Enum) {
		if (!target.type_index().is_valid() || !arg.type_index().is_valid()) {
			return false;
		}
		if (target.type_index() != arg.type_index()) {
			return false;
		}
	}
	if (target.runtime_pointer_depth() > 0) {
		if (arg.runtime_pointer_depth() == 0) {
			return arg.category() == TypeCategory::Nullptr;
		}
		if (arg.runtime_pointer_depth() != target.runtime_pointer_depth()) {
			return false;
		}
		if (target.category() != arg.category() &&
			target.category() != TypeCategory::Void &&
			arg.category() != TypeCategory::Void) {
			return false;
		}
	}
	return can_convert_type(arg, target).is_valid;
}

static std::optional<TypeTraitResult> tryEvaluateCanonicalScalarConstructionFromArgument(const TypeSpecifierNode& target,
	const TypeSpecifierNode& argument) {
	if (target.is_reference()) {
		if (FrontendContext* context = FrontendContext::active()) {
			CanonicalTypeTable& table = context->canonicalTypes();
			CanonicalTypeTransaction transaction(table);
			const CanonicalTypeImport imported_target = importCanonicalTraitOperand(table, target);
			const std::optional<TypeId> imported_argument = tryImportSupportedCanonical(table, argument);
			if (imported_target.status == CanonicalTypeImportStatus::Supported && imported_argument.has_value()) {
				const auto binding = tryBuildCanonicalReferenceArgumentConversionPlan(table, *imported_argument, imported_target.type);
				if (binding.has_value()) {
					return binding->is_valid ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
				}
			}
		}
		const std::optional<ConversionPlan> binding =
			tryBuildCanonicalReferenceBindingPlan(argument, target, CanonicalReferenceBindingContext::Initialization);
		if (binding.has_value()) {
			return binding->is_valid ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
		}
		return std::nullopt;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported_target = importCanonicalTraitOperand(table, target);
	const std::optional<TypeId> imported_argument = tryImportSupportedCanonical(table, argument);
	if (imported_target.status != CanonicalTypeImportStatus::Supported || !imported_argument.has_value()) {
		return std::nullopt;
	}
	TypeId source_type = *imported_argument;
	while (table.node(source_type).kind == CanonicalTypeKind::LValueReference || table.node(source_type).kind == CanonicalTypeKind::RValueReference) {
		source_type = table.node(source_type).child;
	}
	const TypeId source_base = table.withoutTopLevelQualifiers(source_type);
	const TypeId target_base = table.withoutTopLevelQualifiers(imported_target.type);
	const CanonicalTypeNode source_node = table.node(source_base);
	const CanonicalTypeNode target_node = table.node(target_base);
	if (source_node.kind == CanonicalTypeKind::Builtin && target_node.kind == CanonicalTypeKind::Builtin &&
		source_node.builtin == CanonicalBuiltinKind::Nullptr && target_node.builtin == CanonicalBuiltinKind::Bool) {
		return TypeTraitResult::success_true();
	}
	if (source_node.kind == CanonicalTypeKind::Enum && target_node.kind == CanonicalTypeKind::Builtin) {
		const std::optional<ConversionPlan> conversion = tryBuildCanonicalEnumToBuiltinConversionPlan(table, source_type, imported_target.type);
		if (conversion.has_value()) {
			return conversion->is_valid ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
		}
	}
	const ConversionPlan conversion = buildCanonicalStructuralConversionPlan(table, *imported_argument, imported_target.type);
	if (conversion.is_valid) {
		// A valid standard scalar conversion is trivial and cannot throw.
		return TypeTraitResult::success_true();
	}
	if (containsUnresolvedConversionType(table, *imported_argument) || containsUnresolvedConversionType(table, imported_target.type)) {
		return std::nullopt;
	}
	return TypeTraitResult::success_false();
}

struct CanonicalOwnReferenceBinding {
	bool viable;
	bool rvalue_reference;
	uint8_t cv_bits;
};

// [dcl.init.ref]/5 and [over.ics.ref]/1: direct binding of a reference to the
// class itself, with its cv-qualification and reference kind.
static CanonicalOwnReferenceBinding canonicalOwnReferenceBinding(CanonicalTypeTable& table, TypeId parameter, TypeId target,
	bool argument_is_lvalue, CVQualifier argument_cv) {
	const CanonicalTypeKind parameter_kind = table.node(parameter).kind;
	if (parameter_kind != CanonicalTypeKind::LValueReference && parameter_kind != CanonicalTypeKind::RValueReference) {
		return {false, false, 0};
	}
	const auto [referent, cv] = stripCanonicalTopCv(table, table.node(parameter).child);
	if (referent != target) {
		return {false, false, 0};
	}
	const uint8_t cv_bits = static_cast<uint8_t>(cv);
	const uint8_t argument_cv_bits = static_cast<uint8_t>(argument_cv);
	if ((argument_cv_bits & ~cv_bits) != 0) {
		return {false, false, 0};  // the reference must preserve the source's cv
	}
	const bool rvalue_reference = parameter_kind == CanonicalTypeKind::RValueReference;
	if (rvalue_reference) {
		if (argument_is_lvalue) {
			return {false, false, 0};
		}
	} else if (!argument_is_lvalue && cv_bits != static_cast<uint8_t>(CVQualifier::Const)) {
		return {false, false, 0};
	}
	return {true, rvalue_reference, cv_bits};
}

// Parent-linked frame on the synchronous recursion stack; replaces copying an
// active-class vector at every by-value constructor-template recursion step.
struct ActiveByValueClassFrame {
	const ActiveByValueClassFrame* parent;
	TypeId owner;
	uint32_t depth;
};
constexpr uint32_t kMaxActiveByValueClassDepth = 64;

static std::optional<bool> canonicalCtorTemplateArgumentBindingViable(const ConstructorDeclarationNode& constructor, const TypeSpecifierNode& parameter_type,
	const TypeSpecifierNode& argument, const ActiveByValueClassFrame* active);

// [dcl.init]/17.6.1, [class.copy.ctor], [dcl.init.ref]/5.2 and
// [temp.deduct.call]: a prvalue of the same cv-unqualified class initializes a
// by-value parameter directly with guaranteed copy elision, so no copy/move
// constructor is needed even when both are deleted. Otherwise initializing a
// by-value class parameter from a same-class argument needs a non-explicit,
// accessible, non-deleted constructor able to bind the source. A deduced
// by-value constructor template repeats the same copy requirement on the same
// class, so revisiting a class in the active chain cannot bootstrap a copy from
// an unbindable source; the cycle terminates as non-viable.
static std::optional<bool> canonicalByValueClassParameterViable(CanonicalTypeTable& table, TypeId parameter_class, TypeId argument,
	const TypeSpecifierNode& argument_syntax, const ActiveByValueClassFrame* active) {
	const CanonicalTypeKind argument_kind = table.node(argument).kind;
	const bool argument_is_prvalue = argument_kind != CanonicalTypeKind::LValueReference &&
		argument_kind != CanonicalTypeKind::RValueReference;
	if (argument_is_prvalue && stripCanonicalTopCv(table, argument).first == parameter_class) {
		return true;
	}
	if (!table.hasRecordConstructors(parameter_class)) {
		return std::nullopt;
	}
	for (const ActiveByValueClassFrame* frame = active; frame != nullptr; frame = frame->parent) {
		if (frame->owner == parameter_class) {
			return false;
		}
	}
	if (active != nullptr && active->depth >= kMaxActiveByValueClassDepth) {
		return std::nullopt;  // bound native recursion; defer to compatibility resolution
	}
	const ActiveByValueClassFrame nested_active{active, parameter_class, active == nullptr ? 1u : active->depth + 1u};
	bool saw_undecidable = false;
	const size_t constructor_count = table.recordConstructorCount(parameter_class);
	for (size_t index = 0; index < constructor_count; ++index) {
		const CanonicalRecordConstructor constructor = table.recordConstructorAt(parameter_class, index);
		if (constructor.status == CanonicalRecordConstructorStatus::Conditional) {
			continue;  // constructor templates and conditional ctors are inspected from the owner AST below
		}
		if (constructor.status == CanonicalRecordConstructorStatus::Unimportable) {
			if (canonicalConstructorArityMatches(constructor, 1)) {
				saw_undecidable = true;
			}
			continue;
		}
		if (constructor.status != CanonicalRecordConstructorStatus::Complete ||
			constructor.minimum_parameter_count > 1 || constructor.parameter_count == 0 ||
			hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Explicit) ||
			hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted) ||
			hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::NonPublic)) {
			continue;
		}
		const TypeId parameter = table.recordConstructorParameterAt(parameter_class, index, 0);
		const std::optional<ConversionPlan> binding = tryBuildCanonicalDirectReferenceBindingPlan(table, argument, parameter);
		if (binding.has_value()) {
			if (binding->is_valid) {
				return true;
			}
			continue;
		}
		if (canonicalTypeWithoutReference(table, stripCanonicalTopCv(table, parameter).first) == parameter_class) {
			const std::optional<bool> nested = canonicalByValueClassParameterViable(table, parameter_class, argument, argument_syntax, &nested_active);
			if (nested.has_value()) {
				if (*nested) {
					return true;
				}
				continue;
			}
		}
		saw_undecidable = true;
	}
	const StructTypeInfo* owner_record = tryResolveCanonicalMemberPointerOwnerRecord(table, parameter_class);
	if (owner_record == nullptr) {
		return saw_undecidable ? std::nullopt : std::optional<bool>(false);
	}
	for (const StructMemberFunction& member : owner_record->member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& ctor = member.function_decl.as<ConstructorDeclarationNode>();
		if (!ctor.has_template_parameters() || ctor.is_explicit() || ctor.explicit_condition() || ctor.has_requires_clause() ||
			countMinRequiredArgs(ctor) > 1 || ctor.parameter_nodes().empty()) {
			if (ctor.has_template_parameters() && countMinRequiredArgs(ctor) <= 1 && !ctor.parameter_nodes().empty()) {
				return std::nullopt;  // deferred dependent condition
			}
			continue;
		}
		if (!ctor.parameter_nodes()[0].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& parameter_type = ctor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		if (parameter_type.has_template_parameter_identity()) {
			const std::optional<bool> viable = canonicalCtorTemplateArgumentBindingViable(ctor, parameter_type, argument_syntax, &nested_active);
			if (viable.has_value()) {
				if (*viable) {
					return true;
				}
				continue;
			}
			return std::nullopt;
		}
		saw_undecidable = true;
	}
	return saw_undecidable ? std::nullopt : std::optional<bool>(false);
}

// [temp.deduct.call], [dcl.init.ref]/5.2 and [class.copy.ctor]: deduce a
// constructor template's type parameter from the argument and check the
// substituted parameter's viability. A reference parameter uses the canonical
// own-type direct-binding rule; a by-value class parameter needs a usable
// copy/move constructor of the deduced type to initialize the parameter from
// the argument (deduction strips top-level cv, so a volatile source cannot bind
// `const T&`). An unimportable shape returns std::nullopt so compatibility
// resolution keeps its existing decision.
static std::optional<bool> canonicalCtorTemplateArgumentBindingViable(const ConstructorDeclarationNode& constructor, const TypeSpecifierNode& parameter_type,
	const TypeSpecifierNode& argument, const ActiveByValueClassFrame* active) {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	CanonicalTypeImport imported_argument = importCanonicalType(table, argument);
	if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
		imported_argument = importCanonicalStructuralTraitOperand(table, argument);
		if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
	}
	const CanonicalTypeKind argument_kind = table.node(imported_argument.type).kind;
	const bool argument_is_lvalue = argument_kind == CanonicalTypeKind::LValueReference;
	const TypeId argument_referent = (argument_kind == CanonicalTypeKind::LValueReference ||
		argument_kind == CanonicalTypeKind::RValueReference) ? table.node(imported_argument.type).child : imported_argument.type;
	const auto [argument_object, argument_cv] = stripCanonicalTopCv(table, argument_referent);
	if (!parameter_type.has_template_parameter_identity() || !parameter_type.type_index().is_valid()) {
		return std::nullopt;
	}
	size_t parameter_index = constructor.template_parameters().size();
	for (size_t index = 0; index < constructor.template_parameters().size(); ++index) {
		const TemplateParameterNode& template_parameter = constructor.template_parameters()[index];
		if (parameter_type.template_parameter_name() == template_parameter.nameHandle() &&
			parameter_type.type_index() == template_parameter.registered_type_index()) {
			parameter_index = index;
			break;
		}
	}
	if (parameter_index == constructor.template_parameters().size()) {
		return std::nullopt;
	}
	TypeSpecifierNode stamped_parameter = parameter_type;
	const TemplateDeclId local_env{0x80000000u | parameter_type.type_index().index()};
	stamped_parameter.set_template_parameter_decl(local_env, static_cast<uint32_t>(parameter_index));
	const CanonicalTypeImport imported_parameter = importCanonicalType(table, stamped_parameter);
	if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeKind parameter_kind = table.node(imported_parameter.type).kind;
	if (parameter_kind == CanonicalTypeKind::TemplateParameter) {
		if (table.templateParameterDecl(imported_parameter.type) != local_env || table.templateParameterIndex(imported_parameter.type) != parameter_index) {
			return std::nullopt;
		}
		if (!isCanonicalClassTypeKind(table.node(argument_object).kind)) {
			return true;  // [temp.deduct.call]/2: by-value deduction strips top-level cv
		}
		return canonicalByValueClassParameterViable(table, argument_object, imported_argument.type, argument, active);
	}
	if (parameter_kind != CanonicalTypeKind::LValueReference && parameter_kind != CanonicalTypeKind::RValueReference) {
		return std::nullopt;
	}
	const auto [referent, param_cv] = stripCanonicalTopCv(table, table.node(imported_parameter.type).child);
	if (table.node(referent).kind != CanonicalTypeKind::TemplateParameter ||
		table.templateParameterDecl(referent) != local_env || table.templateParameterIndex(referent) != parameter_index) {
		return std::nullopt;
	}
	const uint8_t argument_cv_bits = static_cast<uint8_t>(argument_cv);
	const uint8_t param_cv_bits = static_cast<uint8_t>(param_cv);
	TypeId deduced = table.qualify(argument_object, static_cast<CVQualifier>(argument_cv_bits & ~param_cv_bits));
	if (parameter_kind == CanonicalTypeKind::RValueReference && argument_is_lvalue) {
		deduced = table.reference(table.qualify(argument_object, argument_cv), ReferenceQualifier::LValueReference);
	}
	FlashCpp::InlineVector<TypeId, FlashCpp::InlineVectorSpillFamily::OverloadResolution, 4> substitution_arguments;
	substitution_arguments.reserve(parameter_index + 1);
	for (size_t index = 0; index < parameter_index; ++index) {
		substitution_arguments.push_back(table.templateParameter(local_env, static_cast<uint32_t>(index)));
	}
	substitution_arguments.push_back(deduced);
	const TypeId substituted = table.substitute(imported_parameter.type, local_env, substitution_arguments);
	return canonicalOwnReferenceBinding(table, substituted, argument_object, argument_is_lvalue, argument_cv).viable;
}

std::optional<bool> tryCanonicalCtorTemplateArgumentViable(const ConstructorDeclarationNode& constructor, const TypeSpecifierNode& parameter_type,
	const TypeSpecifierNode& argument) {
	return canonicalCtorTemplateArgumentBindingViable(constructor, parameter_type, argument, nullptr);
}

// Constructor templates need deduction before overload resolution can compare
// them with ordinary constructors. This handles the direct-template-parameter
// and ellipsis shapes whose fixed parameters are independently convertible;
// constrained or non-direct dependent patterns still defer.
static const ConstructorDeclarationNode* findMatchingSimpleConstructorTemplate(
	const StructTypeInfo& struct_info, std::span<const TypeSpecifierNode> arguments) {
	const ConstructorDeclarationNode* match = nullptr;
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& constructor = member.function_decl.as<ConstructorDeclarationNode>();
		if (!constructor.has_template_parameters() || constructor.explicit_condition() || constructor.has_requires_clause()) {
			continue;
		}
		const std::span<const ASTNode> parameters = constructor.parameter_nodes();
		if (arguments.size() < countMinRequiredArgs(constructor) ||
			(!constructor.is_variadic() && arguments.size() > parameters.size())) {
			continue;
		}
		std::unordered_set<StringHandle> directly_deduced_parameters;
		const size_t fixed_argument_count = std::min(arguments.size(), parameters.size());
		for (size_t index = 0; index < fixed_argument_count; ++index) {
			if (!parameters[index].is<DeclarationNode>()) {
				continue;
			}
			const ASTNode& parameter_type_node = parameters[index].as<DeclarationNode>().type_node();
			if (!parameter_type_node.is<TypeSpecifierNode>()) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = parameter_type_node.as<TypeSpecifierNode>();
			if (isDirectCtorTemplateParameterMatch(member, parameter_type)) {
				directly_deduced_parameters.insert(parameter_type.token().handle());
			}
		}
		bool undeducible_parameter = false;
		for (const TemplateParameterNode& template_parameter : constructor.template_parameters()) {
			if (!template_parameter.has_default() &&
				!directly_deduced_parameters.contains(template_parameter.nameHandle())) {
				undeducible_parameter = true;
				break;
			}
		}
		if (undeducible_parameter) {
			continue;
		}
		bool matches = true;
		for (size_t index = 0; index < arguments.size(); ++index) {
			if (index >= parameters.size()) {
				// [over.ics.ellipsis]: extra arguments use the ellipsis conversion
				// sequence. A class argument is conditionally supported and adds no
				// copy/move requirement, so it does not reject a variadic template
				// constructor here.
				if (isDependentTypeTraitOperand(arguments[index])) {
					matches = false;
					break;
				}
				continue;
			}
			if (!parameters[index].is<DeclarationNode>()) {
				matches = false;
				break;
			}
			const ASTNode& parameter_type_node = parameters[index].as<DeclarationNode>().type_node();
			if (!parameter_type_node.is<TypeSpecifierNode>()) {
				matches = false;
				break;
			}
			const TypeSpecifierNode& parameter_type = parameter_type_node.as<TypeSpecifierNode>();
			if (isDirectCtorTemplateParameterMatch(member, parameter_type)) {
				if (canonicalCtorTemplateArgumentBindingViable(constructor, parameter_type, arguments[index], nullptr) == false) {
					matches = false;
					break;
				}
				continue;
			}
			if (!buildConversionPlan(arguments[index], parameter_type, nullptr).is_valid) {
				matches = false;
				break;
			}
		}
		if (!matches) {
			continue;
		}
		if (match != nullptr) {
			return nullptr;
		}
		match = &constructor;
	}
	return match;
}

// [dcl.init.ref]/5 and [over.ics.ref]/1: the compatibility planner can accept
// a cv-qualified rvalue for a same-type reference parameter when the canonical
// importer falls back to a structural class identity. Reject any binding that
// the canonical direct-binding rule proves invalid, while leaving unrelated
// or converted referents to the existing compatibility planner.
static ArgumentConversionInfo buildCanonicalReferenceViabilityConversionInfo(const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node) {
	ArgumentConversionInfo info = buildArgumentConversionInfo(argument_type, parameter_type, argument_node);
	if (!info.is_valid || (!parameter_type.is_reference() && !parameter_type.is_rvalue_reference())) {
		return info;
	}
	const std::optional<ConversionPlan> binding = tryBuildCanonicalSyntaxDirectReferenceBindingPlan(argument_type, parameter_type);
	if (binding.has_value() && !binding->is_valid) {
		return ArgumentConversionInfo{ConversionRank::NoMatch, &parameter_type, false};
	}
	return info;
}

// Shared record branch of the argument-bearing constructibility query. The
// caller supplies the already-resolved argument types; a record target is
// constructible when constructor-overload resolution finds a match, with the
// trivial and nothrow variants keeping the record's own constructor property.
TypeTraitResult evaluateRecordConstructibleFromArgs(TypeTraitKind kind, const StructTypeInfo& struct_info,
	std::span<const TypeSpecifierNode> arguments, size_t target_pointer_depth) {
	if (struct_info.is_union || target_pointer_depth != 0) {
		return TypeTraitResult::success_false();
	}
	// [meta.unary.prop]: constructibility arguments are declval<Args>(), so a
	// non-reference operand is an xvalue rather than a prvalue and cannot use
	// guaranteed copy elision into a by-value constructor-template parameter.
	std::vector<TypeSpecifierNode> xvalue_arguments;
	xvalue_arguments.reserve(arguments.size());
	for (const TypeSpecifierNode& argument : arguments) {
		TypeSpecifierNode declval_argument = argument;
		if (!declval_argument.is_reference() && !declval_argument.is_rvalue_reference()) {
			declval_argument.set_reference_qualifier(ReferenceQualifier::RValueReference);
		}
		xvalue_arguments.push_back(std::move(declval_argument));
	}
	arguments = std::span<const TypeSpecifierNode>(xvalue_arguments);
	ConstructorOverloadResolutionResult ctor_resolution = resolve_constructor_overload_using_conversion(
		struct_info, arguments, ConstructorCandidates::IncludeImplicitCopyMove, std::span<const ASTNode* const>{}, buildCanonicalReferenceViabilityConversionInfo);
	// A dependent constructor-template parameter stays unresolved in the ordinary
	// overload planner; recheck the selected constructor's deduced parameter
	// viability with the canonical authority before accepting the match.
	if (ctor_resolution.has_match && ctor_resolution.selected_overload != nullptr && ctor_resolution.selected_overload->has_template_parameters()) {
		const ConstructorDeclarationNode& selected = *ctor_resolution.selected_overload;
		const std::span<const ASTNode> parameters = selected.parameter_nodes();
		for (size_t index = 0; index < arguments.size() && index < parameters.size(); ++index) {
			if (!parameters[index].is<DeclarationNode>()) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = parameters[index].as<DeclarationNode>().type_specifier_node();
			if (parameter_type.has_template_parameter_identity() && tryCanonicalCtorTemplateArgumentViable(selected, parameter_type, arguments[index]) == false) {
				ctor_resolution = ConstructorOverloadResolutionResult::no_match();
				break;
			}
		}
	}
	// A synthesized implicit copy carries the deleted state of its subobjects
	// on its declaration; a selected deleted constructor makes every
	// constructibility trait false, not just the plain __is_constructible.
	if (ctor_resolution.selected_overload != nullptr && ctor_resolution.selected_overload->is_deleted()) {
		return TypeTraitResult::success_false();
	}
	if (!ctor_resolution.has_match) {
		const ConstructorDeclarationNode* template_match = findMatchingSimpleConstructorTemplate(struct_info, arguments);
		if (template_match == nullptr) {
			return TypeTraitResult::success_false();
		}
		if (kind == TypeTraitKind::IsConstructible) {
			return TypeTraitResult::success_true();
		}
		if (kind == TypeTraitKind::IsNothrowConstructible) {
			return template_match->is_noexcept() ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
		}
		return TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsConstructible) {
		return TypeTraitResult::success_true();
	}
	if (kind == TypeTraitKind::IsNothrowConstructible) {
		const ConstructorDeclarationNode* selected = ctor_resolution.selected_overload;
		if (selected != nullptr && !selected->is_implicit() && !selected->is_explicitly_defaulted()) {
			return selected->is_noexcept() ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
		}
		if (selected != nullptr) {
			// An implicit or defaulted selection is a copy or move, so its
			// exception specification derives from the subobjects. The source
			// cv-qualification decides which copy constructor is viable: a
			// non-const lvalue can select M(M&), which a const source cannot.
			const bool prefer_move = !arguments.empty() && arguments.front().is_rvalue_reference();
			const CVQualifier source_cv = arguments.empty() ? CVQualifier::None : arguments.front().cv_qualifier();
			return recordNothrowCopyOrMoveConstruction(struct_info, prefer_move, source_cv) ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
		}
	}
	if (kind == TypeTraitKind::IsTriviallyConstructible) {
		const ConstructorDeclarationNode* selected = ctor_resolution.selected_overload;
		if (selected != nullptr && !selected->is_implicit() && !selected->is_explicitly_defaulted()) {
			return TypeTraitResult::success_false();  // user-provided is non-trivial
		}
		// An argument-bearing trivial construction is a copy or move, so it is
		// trivial exactly when the class is trivially copyable.
		return isStructTriviallyCopyable(&struct_info) ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
	}
	return (!struct_info.has_vtable && !struct_info.hasUserDefinedConstructor()) ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
}

// A deleted non-template constructor is the best match only when its canonical
// parameter is an exact identity match for the argument on the schema's own
// owner type, and no non-deleted constructor has that same parameter shape.
// [over.match.best] prefers the non-template over any constructor template on
// equal conversion sequences, never over an equal or better non-deleted match.
static bool hasAuthoritativeDeletedBestMatch(CanonicalTypeTable& table, TypeId target, TypeId exact_argument) {
	const TypeId argument_object = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, exact_argument)).first;
	if (argument_object != target) {
		return false;  // schema/owner identity is not authoritative for this argument
	}
	bool deleted_best_match = false;
	const size_t constructor_count = table.recordConstructorCount(target);
	for (size_t index = 0; index < constructor_count; ++index) {
		const CanonicalRecordConstructor constructor = table.recordConstructorAt(target, index);
		if (constructor.status != CanonicalRecordConstructorStatus::Complete ||
			constructor.parameter_count != 1 || constructor.minimum_parameter_count != 1) {
			continue;
		}
		if (table.recordConstructorParameterAt(target, index, 0) != exact_argument) {
			continue;
		}
		if (!hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted)) {
			return false;
		}
		deleted_best_match = true;
	}
	return deleted_best_match;
}

// [over.ics.rank]/3.2.3 and /3.2.6: an rvalue reference wins for an rvalue
// argument, then the less cv-qualified referent wins.
static bool canonicalOwnReferenceBindingBetter(CanonicalOwnReferenceBinding lhs, CanonicalOwnReferenceBinding rhs, bool argument_is_lvalue) {
	if (!argument_is_lvalue && lhs.rvalue_reference != rhs.rvalue_reference) {
		return lhs.rvalue_reference;
	}
	if (lhs.rvalue_reference == rhs.rvalue_reference && lhs.cv_bits != rhs.cv_bits) {
		const uint8_t lhs_count = static_cast<uint8_t>((lhs.cv_bits & 1u) + ((lhs.cv_bits >> 1) & 1u));
		const uint8_t rhs_count = static_cast<uint8_t>((rhs.cv_bits & 1u) + ((rhs.cv_bits >> 1) & 1u));
		return lhs_count < rhs_count;
	}
	return false;
}

static bool targetStructInfoMatchesCanonical(CanonicalTypeTable& table, const TypeSpecifierNode& target_syntax,
	const StructTypeInfo* struct_info, TypeId target) {
	if (struct_info == nullptr || !target_syntax.type_index().is_valid()) {
		return false;
	}
	const TypeInfo* type_info = tryGetTypeInfo(target_syntax.type_index());
	if (type_info == nullptr || type_info->getStructInfo() != struct_info) {
		return false;
	}
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
	return imported.status == CanonicalTypeImportStatus::Supported && imported.type == target;
}

// A deleted own-type reference constructor that binds the argument is the best
// match when no non-deleted constructor has an equal or better reference
// binding. [over.match.best]/2.4 then picks it over any constructor template
// specialization on equal conversion sequences. Constructor-template parameter
// shapes are checked structurally from the authoritative owner's AST with
// transaction-local canonical substitution; anything unproven defers.
static bool hasAuthoritativeDeletedReferenceBestMatch(CanonicalTypeTable& table, const TypeSpecifierNode& target_syntax,
	TypeId target, TypeId argument, TypeId exact_argument) {
	const bool argument_is_lvalue = table.node(argument).kind == CanonicalTypeKind::LValueReference;
	const auto [argument_object, argument_cv] = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, argument));
	if (argument_object != target) {
		return false;  // schema/owner identity is not authoritative for this argument
	}
	const size_t constructor_count = table.recordConstructorCount(target);
	CanonicalOwnReferenceBinding deleted_binding{false, false, 0};
	size_t conditional_count = 0;
	for (size_t index = 0; index < constructor_count; ++index) {
		const CanonicalRecordConstructor constructor = table.recordConstructorAt(target, index);
		if (constructor.status == CanonicalRecordConstructorStatus::Conditional) {
			if (constructor.minimum_parameter_count <= 1 && constructor.parameter_count >= 1) {
				++conditional_count;
			}
			continue;
		}
		if (constructor.status != CanonicalRecordConstructorStatus::Complete ||
			constructor.minimum_parameter_count > 1 || constructor.parameter_count == 0) {
			continue;
		}
		if (!hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted)) {
			continue;
		}
		const TypeId parameter = table.recordConstructorParameterAt(target, index, 0);
		if (parameter == exact_argument) {
			continue;  // exact identity belongs to hasAuthoritativeDeletedBestMatch
		}
		const CanonicalOwnReferenceBinding binding = canonicalOwnReferenceBinding(table, parameter, target, argument_is_lvalue, argument_cv);
		if (binding.viable && (!deleted_binding.viable || canonicalOwnReferenceBindingBetter(binding, deleted_binding, argument_is_lvalue))) {
			deleted_binding = binding;
		}
	}
	if (!deleted_binding.viable) {
		return false;
	}
	for (size_t index = 0; index < constructor_count; ++index) {
		const CanonicalRecordConstructor constructor = table.recordConstructorAt(target, index);
		if (constructor.status != CanonicalRecordConstructorStatus::Complete ||
			constructor.minimum_parameter_count > 1 || constructor.parameter_count == 0 ||
			hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted)) {
			continue;
		}
		const TypeId parameter = table.recordConstructorParameterAt(target, index, 0);
		const CanonicalOwnReferenceBinding binding = canonicalOwnReferenceBinding(table, parameter, target, argument_is_lvalue, argument_cv);
		if (binding.viable && !canonicalOwnReferenceBindingBetter(deleted_binding, binding, argument_is_lvalue)) {
			return false;  // non-deleted constructor binds at least as well
		}
	}
	if (conditional_count == 0) {
		return true;
	}
	// Conditional entries have arity but no parameter TypeIds. Inspect only the
	// authoritative owner's constructor-template parameter shapes and defer when
	// a template could bind better than the deleted constructor.
	const StructTypeInfo* struct_info = structInfoFromTypeIndex(target_syntax.type_index());
	if (!targetStructInfoMatchesCanonical(table, target_syntax, struct_info, target)) {
		return false;
	}
	const uint8_t argument_cv_bits = static_cast<uint8_t>(argument_cv);
	for (const StructMemberFunction& member : struct_info->member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& constructor = member.function_decl.as<ConstructorDeclarationNode>();
		if (!constructor.has_template_parameters()) {
			if ((constructor.explicit_condition() || constructor.has_requires_clause()) &&
				countMinRequiredArgs(constructor) <= 1 && !constructor.parameter_nodes().empty()) {
				return false;  // deferred non-template condition cannot be ranked here
			}
			continue;
		}
		if (constructor.parameter_nodes().empty() || countMinRequiredArgs(constructor) > 1 ||
			constructor.explicit_condition() || constructor.has_requires_clause()) {
			return false;
		}
		const TypeSpecifierNode* parameter_type = nullptr;
		if (constructor.parameter_nodes()[0].is<DeclarationNode>()) {
			parameter_type = &constructor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		} else if (constructor.parameter_nodes()[0].is<TypeSpecifierNode>()) {
			parameter_type = &constructor.parameter_nodes()[0].as<TypeSpecifierNode>();
		}
		if (parameter_type == nullptr || !parameter_type->has_template_parameter_identity() ||
			!parameter_type->type_index().is_valid() || constructor.template_parameters().empty() ||
			!parameter_type->template_parameter_name().isValid() ||
			parameter_type->template_parameter_name() != constructor.template_parameters()[0].nameHandle() ||
			parameter_type->type_index() != constructor.template_parameters()[0].registered_type_index()) {
			return false;  // cannot bind the parameter to the constructor's type parameter
		}
		// Constructor templates publish their parameter's template-parameter name
		// and registered TypeIndex but not a TemplateDeclId. Stamp a transaction-
		// local env on a copy so the canonical importer can substitute the argument.
		TypeSpecifierNode stamped_parameter = *parameter_type;
		const TemplateDeclId local_env{0x80000000u | parameter_type->type_index().index()};
		stamped_parameter.set_template_parameter_decl(local_env, 0);
		const CanonicalTypeImport imported = importCanonicalType(table, stamped_parameter);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			return false;
		}
		const CanonicalTypeKind parameter_kind = table.node(imported.type).kind;
		if (parameter_kind != CanonicalTypeKind::LValueReference && parameter_kind != CanonicalTypeKind::RValueReference) {
			return false;
		}
		const auto [referent, param_cv] = stripCanonicalTopCv(table, table.node(imported.type).child);
		if (table.node(referent).kind != CanonicalTypeKind::TemplateParameter ||
			table.templateParameterDecl(referent) != local_env || table.templateParameterIndex(referent) != 0) {
			return false;
		}
		const uint8_t param_cv_bits = static_cast<uint8_t>(param_cv);
		TypeId deduced = table.qualify(target, static_cast<CVQualifier>(argument_cv_bits & ~param_cv_bits));
		if (parameter_kind == CanonicalTypeKind::RValueReference && argument_is_lvalue) {
			deduced = table.reference(table.qualify(target, argument_cv), ReferenceQualifier::LValueReference);
		}
		const TypeId substituted = table.substitute(imported.type, local_env, std::span<const TypeId>(&deduced, 1));
		const CanonicalOwnReferenceBinding binding = canonicalOwnReferenceBinding(table, substituted, target, argument_is_lvalue, argument_cv);
		if (binding.viable && canonicalOwnReferenceBindingBetter(binding, deleted_binding, argument_is_lvalue)) {
			return false;  // constructor template has a strictly better reference binding
		}
	}
	return true;
}

// Canonical constructor query for complete schemas and supported standard conversion sequences.
// Other overload shapes defer to the compatibility resolver.
static std::optional<TypeTraitResult> tryEvaluateCanonicalRecordConstructibleFromArgs(TypeTraitKind kind, const TypeSpecifierNode& target,
	std::span<const TypeSpecifierNode> arguments) {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalTraitOperand(table, target);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeKind type_kind = table.node(imported.type).kind;
	if (type_kind != CanonicalTypeKind::Record && type_kind != CanonicalTypeKind::TemplateSpecialization) {
		return std::nullopt;
	}
	if (!table.hasRecordConstructors(imported.type)) {
		return std::nullopt;
	}
	bool uses_class_fallback_argument = false;
	std::vector<CanonicalConstructorArgument> selection_arguments;
	selection_arguments.reserve(arguments.size());
	for (const TypeSpecifierNode& argument : arguments) {
		CanonicalTypeImport imported_argument = importCanonicalType(table, argument);
		if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
			uses_class_fallback_argument = true;
			imported_argument = importCanonicalStructuralTraitOperand(table, argument);
			if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
				return std::nullopt;
			}
		}
		const ValueCategory value_category = table.node(imported_argument.type).kind == CanonicalTypeKind::LValueReference
			? ValueCategory::LValue
			: ValueCategory::PRValue;
		selection_arguments.push_back(CanonicalConstructorArgument{imported_argument.type, value_category, false, CanonicalDefaultException::Unknown});
	}
	if (selection_arguments.size() == 1 &&
		(hasAuthoritativeDeletedBestMatch(table, imported.type, selection_arguments.front().type) ||
			hasAuthoritativeDeletedReferenceBestMatch(table, target, imported.type, selection_arguments.front().type,
				selection_arguments.front().type))) {
		return TypeTraitResult::success_false();
	}
	// A class-fallback argument can enter a pattern-keyed schema whose owner
	// identity is not authoritative for that specialization; defer unless the
	// authoritative deleted best-match rule above decided the query.
	if (uses_class_fallback_argument) {
		return std::nullopt;
	}
	CanonicalConstructorSelectionPolicy policy =
		CanonicalConstructorSelectionPolicy::AllowExplicit |
		CanonicalConstructorSelectionPolicy::AllowUserDefinedArgumentConversion |
		CanonicalConstructorSelectionPolicy::AllowEllipsis |
		CanonicalConstructorSelectionPolicy::IncludeCopyMoveConstructors |
		CanonicalConstructorSelectionPolicy::RequireCompleteSchema;
	if (kind == TypeTraitKind::IsNothrowConstructible) {
		policy = policy | CanonicalConstructorSelectionPolicy::TrackNestedArgumentNoexcept;
	}
	const CanonicalConstructorSelection selection = selectCanonicalConstructor(table, imported.type, selection_arguments, policy);
	if (selection.status == CanonicalConstructorSelectionStatus::Unknown) {
		return std::nullopt;
	}
	if (selection.status == CanonicalConstructorSelectionStatus::NoMatch) {
		return TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsConstructible) {
		return TypeTraitResult::success_true();
	}
	if (kind == TypeTraitKind::IsNothrowConstructible) {
		if (selection.argument_conversion_known_throwing) {
			return TypeTraitResult::success_false();
		}
		if (selection.argument_conversion_unknown) {
			return std::nullopt;
		}
		if (selection.omitted_default_count > 0) {
			if (selection.omitted_defaults_known_throwing) {
				return TypeTraitResult::success_false();
			}
			if (!selection.omitted_defaults_nothrow) {
				return std::nullopt;
			}
		}
		if (selection.is_implicit_or_defaulted) {
			return std::nullopt;
		}
		return selection.is_noexcept ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsTriviallyConstructible) {
		if (!selection.is_implicit_or_defaulted) {
			return TypeTraitResult::success_false();
		}
		return std::nullopt;
	}
	throw InternalError("canonical constructibility: unexpected trait kind");
}

static std::optional<TypeTraitResult> tryEvaluateCanonicalConstructibleFromArgs(TypeTraitKind kind, const TypeSpecifierNode& target,
	std::span<const TypeSpecifierNode> arguments, const CanonicalTraitOperandFacts& target_facts) {
	if (arguments.empty()) {
		return std::nullopt;  // the zero-argument query owns this case
	}
	if (kind != TypeTraitKind::IsConstructible && kind != TypeTraitKind::IsTriviallyConstructible && kind != TypeTraitKind::IsNothrowConstructible) {
		return std::nullopt;
	}
	// A reference or scalar target accepts at most one source type and uses the
	// implicit conversion rules rather than constructor overload resolution.
	if (target.is_reference() || isScalarTraitOperand(target_facts, target)) {
		if (arguments.size() != 1) {
			return TypeTraitResult::success_false();
		}
		const std::optional<TypeTraitResult> canonical = tryEvaluateCanonicalScalarConstructionFromArgument(target, arguments.front());
		if (canonical.has_value()) {
			return canonical;
		}
		return constructibleFromArgument(target, arguments.front()) ? TypeTraitResult::success_true() : TypeTraitResult::success_false();
	}
	if (const std::optional<TypeTraitResult> canonical = tryEvaluateCanonicalRecordConstructibleFromArgs(kind, target, arguments);
		canonical.has_value()) {
		return canonical;
	}
	const StructTypeInfo* struct_info = structInfoFromTypeIndex(target.type_index());
	if (struct_info == nullptr) {
		return std::nullopt;  // unmigrated target shapes defer
	}
	return evaluateRecordConstructibleFromArgs(kind, *struct_info, arguments, target.runtime_pointer_depth());
}

// Canonical-only constructibility: the zero-argument query answers from the
// published default-construction fact and the argument-bearing query resolves a
// constructor. An empty result means the canonical table cannot decide.
static std::optional<TypeTraitResult> tryEvaluateCanonicalConstructibility(
	TypeTraitKind kind,
	const TypeSpecifierNode& target,
	std::span<const TypeSpecifierNode> arguments,
	const CanonicalTraitOperandFacts& target_facts) {
	if (arguments.empty()) {
		return tryEvaluateCanonicalDefaultConstructionTrait(kind, target);
	}
	return tryEvaluateCanonicalConstructibleFromArgs(kind, target, arguments, target_facts);
}

static bool isDeferredSensitiveRecordTrait(TypeTraitKind kind) {
	switch (kind) {
	case TypeTraitKind::IsEmpty:
	case TypeTraitKind::IsTriviallyCopyable:
	case TypeTraitKind::IsTrivial:
	case TypeTraitKind::IsPod:
	case TypeTraitKind::IsConstructible:
	case TypeTraitKind::IsTriviallyConstructible:
	case TypeTraitKind::IsNothrowConstructible:
	case TypeTraitKind::IsDestructible:
	case TypeTraitKind::IsTriviallyDestructible:
	case TypeTraitKind::IsNothrowDestructible:
	case TypeTraitKind::HasTrivialDestructor:
		return true;
	default:
		return false;
	}
}

// Single constructibility authority shared by the folded/constexpr path, the
// lazy constraint path, and code generation. `fallback` decides whether an
// operand the canonical table cannot decide keeps an empty result (the lazy
// path, which reports an unknown constraint) or falls through to the sema
// compatibility answer (the folded path). The canonical query and the
// compatibility answer live here together so the reference, scalar, and record
// rules have one implementation.
std::optional<TypeTraitResult> evaluateConstructibility(
	TypeTraitKind kind,
	const TypeSpecifierNode& target,
	std::span<const TypeSpecifierNode> arguments,
	ConstructibilityFallback fallback) {
	const bool is_reference_target = target.is_reference();
	const CanonicalTraitOperandFacts target_facts = canonicalTraitOperandFacts(target);
	if (target_facts.status == CanonicalTraitOperandStatus::Invalid) {
		return TypeTraitResult::failure();
	}
	const bool is_scalar_target = isScalarTraitOperand(target_facts, target);
	const bool is_pointer_shaped_target = target_facts.status == CanonicalTraitOperandStatus::Supported
		? target_facts.isObjectPointer || target_facts.isMemberPointer
		: target.runtime_pointer_depth() != 0;
	const StructTypeInfo* struct_info = structInfoFromTypeIndex(target.type_index());
	// The compatibility path rejects a union or pointer-shaped record before a
	// published fact can answer; the canonical-only path does not apply it.
	if (fallback == ConstructibilityFallback::Sema &&
		!is_reference_target && !is_scalar_target &&
		(!struct_info || struct_info->is_union || is_pointer_shaped_target)) {
		return TypeTraitResult::success_false();
	}
	if (const std::optional<TypeTraitResult> canonical =
			tryEvaluateCanonicalConstructibility(kind, target, arguments, target_facts);
		canonical.has_value()) {
		return canonical;
	}
	if (fallback == ConstructibilityFallback::Sema && struct_info != nullptr &&
		!is_reference_target && !is_scalar_target && target.runtime_pointer_depth() == 0 && !target.is_array() &&
		structHasReachableDeferredSubobject(*struct_info)) {
		return std::nullopt;
	}
	if (fallback == ConstructibilityFallback::None) {
		return std::nullopt;
	}
	if (is_reference_target) {
		if (arguments.size() != 1) {
			return TypeTraitResult::success_false();
		}
		return constructibleFromArgument(target, arguments.front())
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}
	if (is_scalar_target) {
		if (arguments.empty()) {
			return TypeTraitResult::success_true();
		}
		if (arguments.size() != 1) {
			return TypeTraitResult::success_false();
		}
		return constructibleFromArgument(target, arguments.front())
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}
	if (!struct_info) {
		return TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsConstructible) {
		return recordDefaultConstructible(*struct_info)
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsTriviallyConstructible) {
		return recordTriviallyConstructible(*struct_info)
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}
	if (kind == TypeTraitKind::IsNothrowConstructible) {
		return recordNothrowConstructible(*struct_info)
			? TypeTraitResult::success_true()
			: TypeTraitResult::success_false();
	}
	TypeTraitResult base_result = evaluateTypeTrait(kind, target, struct_info);
	return base_result.success
		? base_result
		: TypeTraitResult::success_false();
}

TypeTraitResult evaluateTypeTrait(const TypeTraitExprNode& trait_expr) {
	if (trait_expr.is_no_arg_trait()) {
		return trait_expr.kind() == TypeTraitKind::IsConstantEvaluated
			? TypeTraitResult::success_true()
			: TypeTraitResult::failure();
	}
	if (!trait_expr.has_type() || !trait_expr.type_node().is<TypeSpecifierNode>()) {
		return TypeTraitResult::failure();
	}

	const TypeSpecifierNode& raw_type_spec =
		trait_expr.type_node().as<TypeSpecifierNode>();
	if (isDependentTypeTraitOperand(raw_type_spec)) {
		return TypeTraitResult::failure();
	}
	const TypeSpecifierNode type_spec = normalizeTypeTraitOperand(raw_type_spec);
	const StructTypeInfo* struct_info = structInfoFromTypeIndex(type_spec.type_index());
	const bool record_shaped_operand =
		type_spec.runtime_pointer_depth() == 0 && !type_spec.is_reference() && !type_spec.is_array();
	if (struct_info != nullptr && record_shaped_operand && isDeferredSensitiveRecordTrait(trait_expr.kind()) &&
		structHasReachableDeferredSubobject(*struct_info)) {
		return TypeTraitResult::failure();
	}
	if (const std::optional<TypeTraitResult> canonical_result =
			tryEvaluateCanonicalStructuralTrait(trait_expr.kind(), raw_type_spec);
		canonical_result.has_value()) {
		return *canonical_result;
	}
	if (trait_expr.is_variadic_trait()) {
		std::vector<TypeSpecifierNode> additional_types;
		additional_types.reserve(trait_expr.additional_type_nodes().size());
		for (const ASTNode& additional_type_node : trait_expr.additional_type_nodes()) {
			if (!additional_type_node.is<TypeSpecifierNode>()) {
				return TypeTraitResult::failure();
			}
			if (isDependentTypeTraitOperand(
					additional_type_node.as<TypeSpecifierNode>())) {
				return TypeTraitResult::failure();
			}
			additional_types.push_back(
				normalizeTypeTraitOperand(additional_type_node.as<TypeSpecifierNode>()));
		}
		// The constructible family has one shared authority, including the sema
		// compatibility answer for an operand the canonical table cannot decide.
		const std::optional<TypeTraitResult> constructibility = evaluateConstructibility(
			trait_expr.kind(), type_spec, additional_types, ConstructibilityFallback::Sema);
		return constructibility.value_or(TypeTraitResult::failure());
	}

	if (trait_expr.has_second_type()) {
		if (!trait_expr.second_type_node().is<TypeSpecifierNode>()) {
			return TypeTraitResult::failure();
		}
		const TypeSpecifierNode& raw_second_type_spec =
			trait_expr.second_type_node().as<TypeSpecifierNode>();
		if (isDependentTypeTraitOperand(raw_second_type_spec)) {
			return TypeTraitResult::failure();
		}
		const TypeSpecifierNode second_type_spec = normalizeTypeTraitOperand(
			raw_second_type_spec);
		switch (trait_expr.kind()) {
		case TypeTraitKind::IsSame:
			if (const std::optional<TypeTraitResult> canonical_result =
					tryEvaluateCanonicalSameTrait(raw_type_spec, raw_second_type_spec);
				canonical_result.has_value()) {
				return *canonical_result;
			}
			return areSameTypeTraitOperands(type_spec, second_type_spec)
				? TypeTraitResult::success_true()
				: TypeTraitResult::success_false();
		case TypeTraitKind::IsAssignable:
		case TypeTraitKind::IsTriviallyAssignable:
		case TypeTraitKind::IsNothrowAssignable:
			return evaluateAssignableTrait(
				trait_expr.kind(),
				type_spec,
				second_type_spec);
		default:
			return TypeTraitResult::failure();
		}
	}

	return evaluateTypeTrait(trait_expr.kind(), type_spec, struct_info);
}
