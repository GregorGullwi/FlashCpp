#include "Parser.h"
#include "CallNodeHelpers.h"
#include "ConstExprEvaluator.h"
#include "MemberFunctionLookupShared.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "ParserTemplateClassShared.h"
#include "TemplateArgumentMaterialization.h"
#include "TypeTraitEvaluator.h"
#include <limits>

namespace {
struct PostfixDependentMemberSegmentInfo {
	StringHandle name;
	std::optional<TemplateArgInfoVector> template_args;
};

std::string_view buildQualifiedMemberCallName(
	std::span<const StringHandle> owner_segments,
	std::string_view member_name) {
	StringBuilder builder;
	for (size_t i = 0; i < owner_segments.size(); ++i) {
		if (i != 0) {
			builder.append("::");
		}
		builder.append(StringTable::getStringView(owner_segments[i]));
	}
	if (!member_name.empty()) {
		if (!owner_segments.empty()) {
			builder.append("::");
		}
		builder.append(member_name);
	}
	return builder.commit();
}

bool postfixExplicitTemplateArgsRequireDeferredInstantiation(
	const TemplateArgumentVector& template_args) {
	return std::any_of(template_args.begin(), template_args.end(), [](const TemplateTypeArg& arg) {
		return arg.is_pack || templateArgIsStructurallyDependent(arg);
	});
}

bool typeSpecifierObjectIsConst(const TypeSpecifierNode& type) {
	return memberObjectTypeIsConst(type);
}

std::optional<ValueCategory> inferPostfixExpressionValueCategory(Parser& parser, const ASTNode& expression) {
	const std::optional<TypeSpecifierNode> type = parser.semanticAnalysis().getOverloadResolutionArgType(expression);
	if (!type.has_value()) {
		return std::nullopt;
	}
	if (type->runtime_pointer_depth() > 0 || type->is_lvalue_reference() || orderedDeclaratorIsLvalueReference(*type)) {
		return ValueCategory::LValue;
	}
	return type->is_rvalue_reference() ? ValueCategory::XValue : ValueCategory::PRValue;
}

std::optional<ValueCategory> inferPostfixMemberReceiverValueCategory(Parser& parser, const ASTNode& member_expression) {
	if (member_expression.is<ExpressionNode>()) {
		const ExpressionNode& expression = member_expression.as<ExpressionNode>();
		if (const MemberAccessNode* member_access = std::get_if<MemberAccessNode>(&expression)) {
			if (member_access->is_arrow()) {
				return ValueCategory::LValue;
			}
			return inferPostfixExpressionValueCategory(parser, member_access->object());
		}
	}
	return inferPostfixExpressionValueCategory(parser, member_expression);
}

bool concreteStructHasConstIncompatibleNamedMember(
	const StructTypeInfo* struct_info,
	StringHandle member_name_handle,
	bool receiver_is_const) {
	if (struct_info == nullptr || !receiver_is_const || !member_name_handle.isValid()) {
		return false;
	}
	auto accept_candidate = [](const StructMemberFunction&, const FunctionDeclarationNode& func_decl) {
		return !func_decl.failed_substitution();
	};
	const ConstAwareMemberCandidateSet const_compatible =
		collectConstAwareVisibleMemberFunctionCandidates(
			struct_info,
			member_name_handle,
			true,
			true,
			accept_candidate);
	if (!const_compatible.compatible.empty()) {
		return false;
	}
	const ConstAwareMemberCandidateSet any_named =
		collectConstAwareVisibleMemberFunctionCandidates(
			struct_info,
			member_name_handle,
			false,
			true,
			accept_candidate);
	return !any_named.compatible.empty();
}

TypeIndex lookupPostfixRecordedDependentOwnerType(StringHandle owner_handle) {
	if (!owner_handle.isValid()) {
		return {};
	}
	auto owner_it = getTypesByNameMap().find(owner_handle);
	if (owner_it == getTypesByNameMap().end() || owner_it->second == nullptr) {
		return {};
	}
	return owner_it->second->registeredTypeIndex();
}

TypeInfo::DependentQualifiedNameRecord makePostfixDependentQualifiedNameRecord(
	StringHandle owner_name,
	TypeIndex owner_type,
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
	TemplateArgInfoVector owner_template_arguments,
	std::span<const PostfixDependentMemberSegmentInfo> member_segments) {
	TypeInfo::DependentQualifiedNameRecord record;
	record.owner_kind = owner_kind;
	record.owner_name = owner_name;
	record.owner_type = owner_type;
	record.owner_template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(std::move(owner_template_arguments));
	record.names_current_instantiation =
		owner_kind == TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
	for (const PostfixDependentMemberSegmentInfo& segment_info : member_segments) {
		TypeInfo::DependentQualifiedNameRecord::Member member;
		member.name = segment_info.name;
		member.has_template_keyword = segment_info.template_args.has_value();
		if (segment_info.template_args.has_value()) {
			member.template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(*segment_info.template_args);
			member.has_template_arguments = true;
		}
		record.member_chain.push_back(std::move(member));
	}
	return record;
}

TypeInfo::DependentQualifiedNameRecord
makeSingleSegmentPostfixDependentQualifiedNameRecord(
	StringHandle owner_name,
	TypeIndex owner_type,
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
	TemplateArgInfoVector owner_template_arguments,
	StringHandle member_name,
	std::optional<TemplateArgInfoVector>
		member_template_arguments) {
	PostfixDependentMemberSegmentInfo member_segment;
	member_segment.name = member_name;
	member_segment.template_args = std::move(member_template_arguments);
	return makePostfixDependentQualifiedNameRecord(
		owner_name,
		owner_type,
		owner_kind,
		std::move(owner_template_arguments),
		std::span<const PostfixDependentMemberSegmentInfo>(
			&member_segment,
			1));
}

std::string_view buildPostfixDependentQualifiedCallName(
	std::string_view owner_name,
	std::span<const PostfixDependentMemberSegmentInfo> member_segments) {
	StringBuilder qualified_name_builder;
	qualified_name_builder.append(owner_name);
	for (const PostfixDependentMemberSegmentInfo& member_segment : member_segments) {
		qualified_name_builder.append("::");
		qualified_name_builder.append(StringTable::getStringView(member_segment.name));
	}
	return qualified_name_builder.commit();
}

void attachResolvedPostfixDirectCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl,
	bool ordinary_lookup_included,
	bool argument_dependent_lookup_included,
	std::optional<std::string_view> qualified_name_override) {
	if (func_decl.has_mangled_name()) {
		setCallMangledName(call_expr, func_decl.mangled_name());
	}
	if (qualified_name_override.has_value() &&
		!qualified_name_override->empty()) {
		setCallQualifiedName(call_expr, *qualified_name_override);
	}
	if (std::optional<FunctionCallDefinitionLookupRecord> record =
			tryBuildFunctionCallDefinitionLookupRecord(
				definition_context,
				callee_token,
				arg_types,
				has_deferred_template_call_args,
				func_decl,
				ordinary_lookup_included,
				argument_dependent_lookup_included);
		record.has_value()) {
		setCallDefinitionLookupRecord(call_expr, *record);
	}
	if (std::optional<TypeSpecifierNode> concrete_return_type =
			FlashCpp::ParserFunctionTypeHelpers::
				tryGetConcreteReturnTypeFromFunctionDeclaration(
					func_decl,
					callee_token);
		concrete_return_type.has_value()) {
		setCallParserReturnTypeHint(call_expr, *concrete_return_type);
	}
}

void attachResolvedMemberCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl) {
	attachResolvedPostfixDirectCallMetadata(
		call_expr,
		definition_context,
		callee_token,
		arg_types,
		has_deferred_template_call_args,
		func_decl,
		true,
		false,
		func_decl.is_member_function()
			? tryBuildQualifiedCallNameOverride(func_decl)
			: std::nullopt);
}

const TypeInfo* tryResolveConcreteStructOwnerType(const TypeSpecifierNode& type_spec, bool allow_pointers) {
	if (type_spec.is_function_pointer() ||
		type_spec.has_function_signature() ||
		(!allow_pointers && type_spec.runtime_pointer_depth() > 0) ||
		type_spec.is_array() ||
		!type_spec.type_index().is_valid()) {
		return nullptr;
	}

	if (const TypeInfo* direct_type_info = tryGetTypeInfo(type_spec.type_index());
		direct_type_info != nullptr &&
		direct_type_info->getStructInfo() != nullptr) {
		return direct_type_info;
	}

	const ResolvedAliasTypeInfo resolved_alias =
		resolveAliasTypeInfo(type_spec.type_index().withCategory(type_spec.category()));
	if ((!allow_pointers && resolved_alias.pointer_depth != 0) ||
		resolved_alias.function_signature.has_value() ||
		resolved_alias.isArray() ||
		resolved_alias.terminal_type_info == nullptr ||
		resolved_alias.terminal_type_info->getStructInfo() == nullptr) {
		return nullptr;
	}

	return resolved_alias.terminal_type_info;
}
} // namespace

bool Parser::concreteOwnerHasMemberFunctionTemplate(
	const TypeInfo& type_info,
	StringHandle member_name_handle) {
	const StructTypeInfo* struct_info = type_info.getStructInfo();
	if (struct_info == nullptr) {
		return false;
	}

	std::unordered_set<const StructTypeInfo*> visited;
	auto has_visible_member_template = [&](const StructTypeInfo* current_struct, const auto& self) -> bool {
		if (current_struct == nullptr ||
			!visited.insert(current_struct).second) {
			return false;
		}

		bool has_local_member_with_name = false;
		bool has_local_member_template = false;
		for (const auto& member_func : current_struct->member_functions) {
			if (member_func.getName() != member_name_handle) {
				continue;
			}
			has_local_member_with_name = true;
			if (member_func.function_decl.is<TemplateFunctionDeclarationNode>()) {
				has_local_member_template = true;
			}
		}
		if (has_local_member_with_name) {
			return has_local_member_template;
		}

		for (const auto& base_spec : current_struct->base_classes) {
			if (const StructTypeInfo* base_struct = tryGetStructTypeInfo(base_spec.type_index);
				base_struct != nullptr &&
				self(base_struct, self)) {
				return true;
			}
		}
		return false;
	};

	return has_visible_member_template(struct_info, has_visible_member_template);
}

// Helper: resolve object type from expression and try to instantiate member function template.
// Uses get_expression_type() to handle any expression (identifiers, function calls, member access, etc.).
// Returns the instantiated function node if successful, nullopt otherwise.
std::optional<ASTNode> Parser::tryResolveMemberFunctionTemplate(
	const std::optional<ASTNode>& object_expr, std::string_view member_name,
	const std::optional<TemplateArgumentVector>& explicit_template_args,
	std::span<const TypeSpecifierNode> arg_types, bool* is_ambiguous) {
	if (!object_expr.has_value())
		return std::nullopt;
	auto type_opt = get_expression_type(*object_expr);
	if (!type_opt.has_value())
		return std::nullopt;
	const TypeInfo* type_info = tryResolveConcreteStructOwnerType(*type_opt, true);
	if (!type_info)
		return std::nullopt;
	if (type_info->is_incomplete_instantiation_) {
		instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
		type_info = findTypeByName(type_info->name());
		if (!type_info || type_info->is_incomplete_instantiation_) {
			return std::nullopt;
		}
	}
	auto struct_name = StringTable::getStringView(type_info->name());
	if (const StructTypeInfo* struct_info = type_info->getStructInfo();
		struct_info != nullptr) {
		struct_name = StringTable::getStringView(struct_info->name);
	}
	instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
	if (explicit_template_args.has_value()) {
		// Propagate call argument types so overload resolution can reject mismatched
		// overloads (e.g. value vs pointer).  Without this, the first successful
		// overload candidate is always returned regardless of argument compatibility.
		FlashCpp::ScopedState guard_explicit_call_arg_types(current_explicit_call_arg_types_);
		if (!arg_types.empty()) {
			current_explicit_call_arg_types_ = &arg_types;
		}
		return try_instantiate_member_function_template_explicit(struct_name, member_name, *explicit_template_args,
			object_expr.has_value() ? inferPostfixExpressionValueCategory(*this, *object_expr) : std::nullopt);
	} else if (!arg_types.empty()) {
		return try_instantiate_member_function_template(struct_name, member_name, arg_types,
			object_expr.has_value() ? inferPostfixExpressionValueCategory(*this, *object_expr) : std::nullopt, is_ambiguous);
	}
	return std::nullopt;
}

const FunctionDeclarationNode* Parser::tryResolveConcreteMemberFunction(
	const std::optional<ASTNode>& object_expr, std::string_view member_name) {
	if (!object_expr.has_value())
		return nullptr;
	auto type_opt = get_expression_type(*object_expr);
	if (!type_opt.has_value())
		return nullptr;
	const TypeInfo* type_info = tryResolveConcreteStructOwnerType(*type_opt, true);
	if (!type_info)
		return nullptr;
	if (type_info->is_incomplete_instantiation_) {
		instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
		type_info = findTypeByName(type_info->name());
		if (!type_info || type_info->is_incomplete_instantiation_) {
			return nullptr;
		}
	}

	StringHandle type_name = type_info->name();
	instantiateLazyClassToPhase(type_name, ClassInstantiationPhase::Full);
	const StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info)
		return nullptr;

	StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);
	const bool receiver_is_const = typeSpecifierObjectIsConst(*type_opt);
	const ConstAwareMemberCandidateSet candidates =
		collectConstAwareVisibleMemberFunctionCandidates(
			struct_info,
			member_name_handle,
			receiver_is_const,
			true,
			[](const StructMemberFunction&, const FunctionDeclarationNode& func_decl) {
				return !func_decl.failed_substitution();
			});

	auto unique_candidate = [](const MemberOverloadCandidateVector& list)
		-> const FunctionDeclarationNode* {
		if (list.size() != 1 || list[0] == nullptr ||
			!list[0]->function_decl.is<FunctionDeclarationNode>()) {
			return nullptr;
		}
		return &list[0]->function_decl.as<FunctionDeclarationNode>();
	};

	if (const FunctionDeclarationNode* preferred = unique_candidate(candidates.preferred)) {
		return preferred;
	}
	return unique_candidate(candidates.compatible);
}

Parser::ConcreteCallOperatorResolution Parser::tryResolveConcreteCallOperator(
	const std::optional<ASTNode>& object_expr,
	std::span<const TypeSpecifierNode> arg_types,
	const ChunkedVector<ASTNode>& argument_nodes,
	size_t argument_count,
	bool all_arg_types_known) {
	if (!object_expr.has_value())
		return {};
	auto type_opt = get_expression_type(*object_expr);
	if (!type_opt.has_value())
		return {};
	const TypeInfo* type_info = tryResolveConcreteStructOwnerType(*type_opt, false);
	if (!type_info)
		return {};
	if (type_info->is_incomplete_instantiation_) {
		instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
		type_info = findTypeByName(type_info->name());
		if (!type_info || type_info->is_incomplete_instantiation_) {
			return {};
		}
	}

	instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
	const StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info)
		return {};
	const bool has_call_operator_template =
		concreteOwnerHasMemberFunctionTemplate(
			*type_info,
			StringTable::getOrInternStringHandle("operator()"sv));

	std::vector<ASTNode> call_candidates;
	std::unordered_set<const StructTypeInfo*> visited;
	auto collect_visible_call_operators = [&](const StructTypeInfo* current_struct, const auto& self) -> void {
		if (!current_struct || !visited.insert(current_struct).second) {
			return;
		}

		bool has_local_call_operator = false;
		for (const auto& member_func : current_struct->member_functions) {
			if (member_func.operator_kind != OverloadableOperator::Call ||
				!member_func.function_decl.is<FunctionDeclarationNode>()) {
				continue;
			}
			const auto& candidate = member_func.function_decl.as<FunctionDeclarationNode>();
			if (candidate.failed_substitution()) {
				continue;
			}
			has_local_call_operator = true;
			call_candidates.push_back(member_func.function_decl);
		}
		if (has_local_call_operator) {
			return;
		}

		for (const auto& base_spec : current_struct->base_classes) {
			if (const StructTypeInfo* base_struct = tryGetStructTypeInfo(base_spec.type_index)) {
				self(base_struct, self);
			}
		}
	};
	collect_visible_call_operators(struct_info, collect_visible_call_operators);
	if (call_candidates.empty()) {
		if (all_arg_types_known && has_call_operator_template) {
			if (std::optional<ASTNode> instantiated_operator = tryResolveMemberFunctionTemplate(
					object_expr,
					"operator()"sv,
					std::nullopt,
					arg_types,
					nullptr);
				instantiated_operator.has_value() &&
				instantiated_operator->is<FunctionDeclarationNode>()) {
				return {
					ConcreteCallOperatorResolution::State::Resolved,
					&instantiated_operator->as<FunctionDeclarationNode>()
				};
			}
		}
		if (has_call_operator_template) {
			return {};
		}
		return {ConcreteCallOperatorResolution::State::NoViableMatch, nullptr};
	}

	if (all_arg_types_known) {
		const OverloadResolutionResult op_result =
			resolve_member_overload_with_argument_nodes_using_conversion(
				call_candidates,
				*type_opt,
				arg_types,
				argument_nodes,
				[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
					return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
				});
		if (op_result.has_match && !op_result.is_ambiguous && op_result.selected_overload != nullptr) {
			return {
				ConcreteCallOperatorResolution::State::Resolved,
				&op_result.selected_overload->as<FunctionDeclarationNode>()
			};
		}
		if (op_result.is_ambiguous) {
			return {ConcreteCallOperatorResolution::State::Ambiguous, nullptr};
		}
	}

	const FunctionDeclarationNode* same_arity_candidate = nullptr;
	bool ambiguous_same_arity = false;
	for (const ASTNode& candidate_node : call_candidates) {
		const auto& candidate = candidate_node.as<FunctionDeclarationNode>();
		if (!functionAcceptsArgumentCount(candidate, argument_count)) {
			continue;
		}
		if (same_arity_candidate != nullptr) {
			ambiguous_same_arity = true;
			break;
		}
		same_arity_candidate = &candidate;
	}
	if (same_arity_candidate != nullptr && !ambiguous_same_arity) {
		return {ConcreteCallOperatorResolution::State::Resolved, same_arity_candidate};
	}
	if (call_candidates.size() == 1) {
		return {
			ConcreteCallOperatorResolution::State::Resolved,
			&call_candidates.front().as<FunctionDeclarationNode>()
		};
	}

	if (all_arg_types_known) {
		if (std::optional<ASTNode> instantiated_operator = tryResolveMemberFunctionTemplate(
				object_expr,
				"operator()"sv,
				std::nullopt,
				arg_types,
				nullptr);
			instantiated_operator.has_value() &&
			instantiated_operator->is<FunctionDeclarationNode>()) {
			return {
				ConcreteCallOperatorResolution::State::Resolved,
				&instantiated_operator->as<FunctionDeclarationNode>()
			};
		}
	}

	return {ConcreteCallOperatorResolution::State::NoViableMatch, nullptr};
}

std::optional<std::string_view> Parser::consumeConcreteCallOperatorFailure(
	ConcreteCallOperatorResolution::State state,
	const FunctionDeclarationNode*& function) {
	if (state == ConcreteCallOperatorResolution::State::Ambiguous) {
		if (isHardUseLikeInstantiationMode()) {
			return "call to overloaded operator() is ambiguous"sv;
		}
		function = nullptr;
		return std::nullopt;
	}
	if (state == ConcreteCallOperatorResolution::State::NoViableMatch) {
		if (isHardUseLikeInstantiationMode()) {
			return "callable object has no matching operator()"sv;
		}
		// SoftProbe / ShapeOnly: keep a deferred placeholder so requires-expressions
		// can re-resolve after template argument substitution instead of hard-failing
		// while the callable's other operator() overloads are still being declared.
		function = nullptr;
		return std::nullopt;
	}
	return std::nullopt;
}

const FunctionDeclarationNode*
Parser::tryResolveQualifiedCallableObjectTemplateOperator(
	const QualifiedIdentifierNode& receiver,
	std::span<const TypeSpecifierNode> arg_types) {
	std::optional<ASTNode> receiver_symbol =
		gSymbolTable.lookup_qualified(receiver.qualifiedIdentifier());
	const DeclarationNode* receiver_decl =
		receiver_symbol.has_value()
			? get_decl_from_symbol(*receiver_symbol)
			: nullptr;
	if (receiver_decl == nullptr) {
		return nullptr;
	}

	const TypeSpecifierNode& receiver_type = receiver_decl->type_specifier_node();
	const TypeInfo* callable_type_info =
		tryResolveConcreteStructOwnerType(receiver_type, false);
	if (callable_type_info == nullptr ||
		!concreteOwnerHasMemberFunctionTemplate(
			*callable_type_info,
			StringTable::getOrInternStringHandle("operator()"sv))) {
		return nullptr;
	}

	instantiateLazyClassToPhase(
		callable_type_info->name(),
		ClassInstantiationPhase::Full);
	std::string_view callable_struct_name =
		StringTable::getStringView(callable_type_info->name());
	if (const StructTypeInfo* callable_struct =
			callable_type_info->getStructInfo()) {
		callable_struct_name =
			StringTable::getStringView(callable_struct->name);
	}

	std::optional<ASTNode> instantiated_operator =
		try_instantiate_member_function_template(callable_struct_name, "operator()"sv, arg_types, ValueCategory::LValue, nullptr);
	if (!instantiated_operator.has_value() ||
		!instantiated_operator->is<FunctionDeclarationNode>()) {
		return nullptr;
	}

	return &instantiated_operator->as<FunctionDeclarationNode>();
}

ParseResult Parser::finalizePostfixCallExpression(
	std::optional<ASTNode>& result,
	const Token& paren_token,
	ChunkedVector<ASTNode>&& args,
	std::vector<TypeSpecifierNode>&& arg_types) {
	if (result->is<ExpressionNode>()) {
		const ExpressionNode& expr = result->as<ExpressionNode>();
		if (std::holds_alternative<MemberAccessNode>(expr)) {
			const auto& member_access = std::get<MemberAccessNode>(expr);
			bool is_function_pointer_call = false;
			std::optional<TypeSpecifierNode> function_pointer_return_type_hint;
			if (!member_function_context_stack_.empty()) {
				const auto& member_ctx = member_function_context_stack_.back();
				if (const TypeInfo* struct_type_info = tryGetTypeInfo(member_ctx.struct_type_index)) {
					if (const StructTypeInfo* struct_info = struct_type_info->getStructInfo()) {
						std::string_view member_name = member_access.member_name();
						for (const auto& member : struct_info->members) {
							if (member.getName() == StringTable::getOrInternStringHandle(member_name)) {
								is_function_pointer_call = member.type_index.category() == TypeCategory::FunctionPointer;
								if (is_function_pointer_call && member.function_signature.has_value()) {
									TypeSpecifierNode function_pointer_type(
										TypeCategory::FunctionPointer,
										TypeQualifier::None,
										64,
										member_access.member_token(),
										CVQualifier::None);
									function_pointer_type.set_type_index(
										member.type_index.withCategory(TypeCategory::FunctionPointer));
									function_pointer_type.set_function_signature(
										*member.function_signature);
									function_pointer_return_type_hint =
										FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
											function_pointer_type,
											member_access.member_token());
								}
								break;
							}
						}
					}
				}
			}

			if (is_function_pointer_call) {
				Token member_token = member_access.member_token();
				ASTNode temp_type = function_pointer_return_type_hint.has_value()
					? emplace_node<TypeSpecifierNode>(*function_pointer_return_type_hint)
					: emplace_node<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, 0, member_token, CVQualifier::None);
				auto temp_decl = emplace_node<DeclarationNode>(temp_type, member_token);
				[[maybe_unused]] auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(temp_decl.as<DeclarationNode>());
				result = emplace_node<ExpressionNode>(
					makeResolvedMemberCallExpr(*result, func_ref, std::move(args), member_token));
				if (function_pointer_return_type_hint.has_value()) {
					setCallParserReturnTypeHint(
						result->as<ExpressionNode>(),
						*function_pointer_return_type_hint);
				}
				return ParseResult::success(*result);
			}
		}

		if (std::holds_alternative<PointerToMemberAccessNode>(expr)) {
			const auto& member_pointer_access =
				std::get<PointerToMemberAccessNode>(expr);
			if (auto member_pointer_type_opt =
					get_expression_type(member_pointer_access.member_pointer());
				member_pointer_type_opt.has_value()) {
				const TypeSpecifierNode& member_pointer_type =
					*member_pointer_type_opt;
				if (member_pointer_type.is_member_function_pointer() ||
					member_pointer_type.has_function_signature()) {
					std::optional<TypeSpecifierNode> member_function_return_type_hint =
						FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
							member_pointer_type,
							member_pointer_access.operator_token());
					ASTNode temp_type =
						member_function_return_type_hint.has_value()
							? emplace_node<TypeSpecifierNode>(
								  *member_function_return_type_hint)
							: emplace_node<TypeSpecifierNode>(
								  TypeCategory::Auto,
								  TypeQualifier::None,
								  0,
								  member_pointer_access.operator_token(),
								  CVQualifier::None);
					auto temp_decl = emplace_node<DeclarationNode>(
						temp_type,
						member_pointer_access.operator_token());
					[[maybe_unused]] auto [func_node, func_ref] =
						emplace_node_ref<FunctionDeclarationNode>(
							temp_decl.as<DeclarationNode>());
					result = emplace_node<ExpressionNode>(
						makeResolvedMemberCallExpr(
							*result,
							func_ref,
							std::move(args),
							paren_token));
					if (member_function_return_type_hint.has_value()) {
						setCallParserReturnTypeHint(
							result->as<ExpressionNode>(),
							*member_function_return_type_hint);
					}
					return ParseResult::success(*result);
				}
			}
		}

		if (std::holds_alternative<UnaryOperatorNode>(expr)) {
			const auto& unary_op = std::get<UnaryOperatorNode>(expr);
			if (unary_op.op() == "&" && unary_op.is_prefix()) {
				const ASTNode& operand = unary_op.get_operand();
				if (operand.is<ExpressionNode>()) {
					const ExpressionNode& op_expr = operand.as<ExpressionNode>();
					if (std::holds_alternative<IdentifierNode>(op_expr)) {
						const auto& id = std::get<IdentifierNode>(op_expr);
						auto sym = gSymbolTable.lookup(id.name());
						if (sym.has_value() && sym->is<FunctionDeclarationNode>()) {
							const auto& func_decl = sym->as<FunctionDeclarationNode>();
							result = emplace_node<ExpressionNode>(
								makeResolvedCallExpr(func_decl, std::move(args), paren_token));
							attachResolvedPostfixDirectCallMetadata(
								result->as<ExpressionNode>(),
								current_template_definition_lookup_context_,
								id.identifier_token(),
								arg_types,
								false,
								func_decl,
								true,
								false,
								std::nullopt);
							return ParseResult::success(*result);
						}
					}
				}
			}
		}
	}

	Token operator_token(
		Token::Type::Identifier,
		"operator()"sv,
		paren_token.line(),
		paren_token.column(),
		paren_token.file_index());
	// A callable-object call resolves its `operator()` overload set from the
	// argument types. Preserve each argument's lvalue value category so the
	// selected overload - and therefore the parser-facing return type that
	// `decltype` reads - matches the runtime call: an lvalue argument must not
	// select the rvalue-reference overload.
	const std::vector<TypeSpecifierNode> deduced_arg_types = apply_lvalue_reference_deduction(args, arg_types);
	const bool all_arg_types_known = deduced_arg_types.size() == args.size();
	const ConcreteCallOperatorResolution call_operator_resolution = tryResolveConcreteCallOperator(
		result,
		deduced_arg_types,
		args,
		args.size(),
		all_arg_types_known);
	const FunctionDeclarationNode* func_ref = call_operator_resolution.function;
	bool resolved_qualified_callable_template_operator = false;
	if (!func_ref &&
		call_operator_resolution.state == ConcreteCallOperatorResolution::State::Unavailable &&
		all_arg_types_known &&
		result.has_value() &&
		result->is<ExpressionNode>()) {
		const ExpressionNode& receiver_expr = result->as<ExpressionNode>();
		if (const auto* qualified_receiver = std::get_if<QualifiedIdentifierNode>(&receiver_expr)) {
			func_ref = tryResolveQualifiedCallableObjectTemplateOperator(
				*qualified_receiver,
				deduced_arg_types);
			if (func_ref != nullptr) {
				resolved_qualified_callable_template_operator = true;
			}
		}
	}
	if (const std::optional<std::string_view> hard_failure =
			consumeConcreteCallOperatorFailure(call_operator_resolution.state, func_ref);
		hard_failure.has_value()) {
		if (*hard_failure == "call to overloaded operator() is ambiguous"sv) {
			context_.diagnostics().report(
				DiagnosticId::AmbiguousCallOperator,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(paren_token),
				*hard_failure,
				{});
		} else {
			context_.diagnostics().report(
				DiagnosticId::NoViableCallOperator,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(paren_token),
				*hard_failure,
				{});
		}
		return ParseResult::error(std::string(*hard_failure), paren_token);
	}
	if (!func_ref) {
		// Keep the deferred member-call representation for unresolved/dependent
		// callable objects so sema can handle the remaining compatibility cases.
		auto temp_type = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, operator_token, CVQualifier::None);
		auto temp_decl = emplace_node<DeclarationNode>(temp_type, operator_token);
		func_ref = &emplace_node<FunctionDeclarationNode>(temp_decl.as<DeclarationNode>()).as<FunctionDeclarationNode>();
	}

	result = emplace_node<ExpressionNode>(
		makeResolvedMemberCallExpr(*result, *func_ref, std::move(args), operator_token));
	if (call_operator_resolution.state ==
			ConcreteCallOperatorResolution::State::Resolved ||
		resolved_qualified_callable_template_operator) {
		attachResolvedMemberCallMetadata(
			result->as<ExpressionNode>(),
			current_template_definition_lookup_context_,
			operator_token,
			deduced_arg_types,
			false,
			*func_ref);
	}
	return ParseResult::success(*result);
}

std::optional<ASTNode> Parser::tryInstantiateMemberFunctionTemplateCall(std::string_view struct_name, std::string_view member_name,
	const std::optional<TemplateArgumentVector>& explicit_template_args, std::span<const TypeSpecifierNode> call_arg_types, bool has_call_args,
	bool has_dependent_call_args, std::optional<ValueCategory> receiver_value_category, bool* is_ambiguous) {
	// `has_call_args` tracks whether the parser saw any call arguments syntactically,
	// while `call_arg_types` tracks only the arguments whose types are already known
	// at this parse point and may therefore be only a partial subset.  If a
	// syntactically non-empty call still has no collected types here, preserving the
	// old behavior by deferring deduction is safer than forcing a hard failure.
	if (explicit_template_args.has_value()) {
		// Propagate call argument types so that explicit member template calls
		// (e.g. outer.pick<char>(&nine)) can discriminate between overloads that
		// differ only in pointer depth.  Without this, the value overload would
		// always be chosen over the pointer overload because the overload loop
		// returns on the first successfully-instantiated candidate.
		FlashCpp::ScopedState guard_explicit_call_arg_types(current_explicit_call_arg_types_);
		if (!call_arg_types.empty()) {
			current_explicit_call_arg_types_ = &call_arg_types;
		}
		return try_instantiate_member_function_template_explicit(struct_name, member_name, *explicit_template_args, receiver_value_category);
	}
	if (!has_call_args) {
		return try_instantiate_member_function_template_explicit(struct_name, member_name, {}, receiver_value_category);
	}
	if (has_dependent_call_args) {
		return std::nullopt;
	}
	if (call_arg_types.empty()) {
		std::string_view failure_reason = StringBuilder()
			.append("cannot instantiate member function template '")
			.append(struct_name)
			.append("::")
			.append(member_name)
			.append("' because no concrete call argument types were collected")
			.commit();
		FLASH_LOG(Templates, Trace, failure_reason);
		return failTemplateInstantiation(failure_reason, nullptr, std::nullopt);
	}
	return try_instantiate_member_function_template(struct_name, member_name, call_arg_types, receiver_value_category, is_ambiguous);
}

bool Parser::callArgumentsRequireDelayedOverloadResolution(
	const ChunkedVector<ASTNode>& args) {
	// A pack expansion is an incomplete argument list until substitution.
	// Overload arity checks and unique-candidate binding must wait; the
	// unexpanded pack is one syntactic argument and is not the instantiation
	// argument count ([temp.over], [temp.variadic]). Type-dependent non-pack
	// arguments keep a known arity and still use the ordinary member-template
	// instantiation path.
	for (const ASTNode& arg : args) {
		if (isTopLevelPackExpansionExpr(arg)) {
			return true;
		}
	}
	return false;
}

ASTNode Parser::makeUnresolvedMemberCallExpr(
	ASTNode receiver,
	ChunkedVector<ASTNode>&& args,
	const Token& member_name_token) {
	ASTNode temp_type = emplace_node<TypeSpecifierNode>(
		TypeIndex{}.withCategory(TypeCategory::Auto),
		0,
		member_name_token,
		CVQualifier::None,
		ReferenceQualifier::None);
	auto temp_decl = emplace_node<DeclarationNode>(temp_type, member_name_token);
	auto [func_node, func_ref] =
		emplace_node_ref<FunctionDeclarationNode>(temp_decl.as<DeclarationNode>());
	return emplace_node<ExpressionNode>(
		makeResolvedMemberCallExpr(
			receiver,
			func_ref,
			std::move(args),
			member_name_token));
}

std::optional<ParseResult> Parser::diagnoseConstIncompatibleConcreteReceiverMember(
	const ASTNode& receiver,
	std::string_view member_name,
	const Token& error_token) {
	if (!isHardUseLikeInstantiationMode()) {
		return std::nullopt;
	}
	auto type_opt = get_expression_type(receiver);
	if (!type_opt.has_value()) {
		return std::nullopt;
	}
	const TypeInfo* owner_type_info =
		tryResolveConcreteStructOwnerType(*type_opt, true);
	if (owner_type_info == nullptr ||
		owner_type_info->is_incomplete_instantiation_ ||
		owner_type_info->isDependentPlaceholder()) {
		return std::nullopt;
	}
	if (!concreteStructHasConstIncompatibleNamedMember(
			owner_type_info->getStructInfo(),
			StringTable::getOrInternStringHandle(member_name),
			typeSpecifierObjectIsConst(*type_opt))) {
		return std::nullopt;
	}
	return error(
		DiagnosticId::NonConstCallThroughConstReceiver,
		error_token,
		std::string("member function '") + std::string(member_name) +
			"' cannot be called through a const receiver");
}

std::optional<ParseResult> Parser::diagnoseHardUseConcreteReceiverNamedMember(
	const ASTNode& receiver,
	std::string_view member_name,
	const Token& error_token) {
	if (std::optional<ParseResult> const_error =
			diagnoseConstIncompatibleConcreteReceiverMember(
				receiver,
				member_name,
				error_token);
		const_error.has_value()) {
		return const_error;
	}
	if (!isHardUseLikeInstantiationMode()) {
		return std::nullopt;
	}
	auto object_type_opt = get_expression_type(receiver);
	if (!object_type_opt.has_value() ||
		!is_struct_type(object_type_opt->category())) {
		return std::nullopt;
	}
	const TypeInfo* object_type_info = tryGetTypeInfo(object_type_opt->type_index());
	if (object_type_info == nullptr ||
		object_type_info->is_incomplete_instantiation_ ||
		object_type_info->isDependentPlaceholder()) {
		return std::nullopt;
	}
	const StructTypeInfo* object_struct_info = object_type_info->getStructInfo();
	if (object_struct_info == nullptr) {
		return std::nullopt;
	}
	auto [known_member, owner_struct] =
		object_struct_info->findMemberFunctionRecursive(
			StringTable::getOrInternStringHandle(member_name));
	if (known_member != nullptr && owner_struct != nullptr) {
		return std::nullopt;
	}
	const std::string message =
		"No matching member function for call to '" + std::string(member_name) + "'";
	context_.diagnostics().report(
		DiagnosticId::NoViableMemberFunctionCall,
		DiagnosticSeverity::Error,
		lexer_.getSourceLocation(error_token),
		message,
		{});
	return ParseResult::error(message, error_token);
}

ParseResult Parser::parse_member_postfix(std::optional<ASTNode>& result, const Token& operator_start_token) {
	// Expect an identifier (member name) OR ~ for pseudo-destructor call
	// Pseudo-destructor pattern: obj.~Type() or ptr->~Type()
	bool is_arrow_access = (operator_start_token.kind() == "->"_tok);

	if (peek() == "~"_tok) {
		advance(); // consume '~'

		if (!peek().is_identifier()) {
			return ParseResult::error("Expected type name after '~' in pseudo-destructor call", current_token_);
		}

		Token destructor_type_token = peek_info();
		advance(); // consume type name

		std::string qualified_type_name(destructor_type_token.value());
		while (peek() == "::"_tok) {
			advance(); // consume '::'
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected identifier after '::' in pseudo-destructor type", current_token_);
			}
			qualified_type_name += "::";
			qualified_type_name += peek_info().value();
			advance(); // consume identifier
		}

		if (peek() == "<"_tok) {
			skip_template_arguments();
		}

		if (peek() != "("_tok) {
			return ParseResult::error("Expected '(' after destructor name", current_token_);
		}
		advance(); // consume '('

		if (peek() != ")"_tok) {
			return ParseResult::error("Expected ')' - pseudo-destructor takes no arguments", current_token_);
		}
		advance(); // consume ')'

		FLASH_LOG(Parser, Debug, "Parsed pseudo-destructor call: ~", qualified_type_name);
		result = emplace_node<ExpressionNode>(
			PseudoDestructorCallNode(*result, qualified_type_name, destructor_type_token, is_arrow_access));
		return ParseResult::success(*result);
	}

	// Handle member operator call syntax: obj.operator<=>(...) or ptr->operator++(...)
	if (peek() == "operator"_tok) {
		Token operator_keyword_token = peek_info();
		advance(); // consume 'operator'

		std::string_view operator_name;
		if (auto err = parse_operator_name(operator_keyword_token, operator_name)) {
			return std::move(*err);
		}

		Token member_operator_name_token(
			Token::Type::Identifier,
			operator_name,
			operator_keyword_token.line(),
			operator_keyword_token.column(),
			operator_keyword_token.file_index());

		if (peek() != "("_tok) {
			return ParseResult::error("Expected '(' after operator name in member operator call", current_token_);
		}
		advance(); // consume '('

		auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
			.handle_pack_expansion = true,
			.collect_types = true,
			.expand_simple_packs = false});
		if (!args_result.success) {
			return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
		}
		ChunkedVector<ASTNode> args = std::move(args_result.args);
		std::vector<TypeSpecifierNode> arg_types = std::move(args_result.arg_types);

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after member operator call arguments", current_token_);
		}

		const bool delay_overload_resolution =
			callArgumentsRequireDelayedOverloadResolution(args);
		const FunctionDeclarationNode* known_member_func =
			tryResolveConcreteMemberFunction(result, operator_name);
		if (delay_overload_resolution || known_member_func == nullptr) {
			if (std::optional<ParseResult> named_member_error =
					diagnoseHardUseConcreteReceiverNamedMember(
						*result,
						operator_name,
						member_operator_name_token);
				named_member_error.has_value()) {
				return std::move(*named_member_error);
			}
			result = makeUnresolvedMemberCallExpr(
				*result,
				std::move(args),
				member_operator_name_token);
			return ParseResult::success(*result);
		}

		if (!functionAcceptsArgumentCount(*known_member_func, args.size())) {
			const std::string message =
				"No matching member function for call to '" + std::string(operator_name) + "'";
			context_.diagnostics().report(
				DiagnosticId::NoViableMemberFunctionCall,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(member_operator_name_token),
				message,
				{});
			return ParseResult::error(message, member_operator_name_token);
		}

		result = emplace_node<ExpressionNode>(
			makeResolvedMemberCallExpr(*result, *known_member_func, std::move(args), member_operator_name_token));
		attachResolvedMemberCallMetadata(
			result->as<ExpressionNode>(),
			current_template_definition_lookup_context_,
			member_operator_name_token,
			arg_types,
			false,
			*known_member_func);
		return ParseResult::success(*result);
	}

	if (peek() == "template"_tok)
		advance();

	if (!peek().is_identifier()) {
		return ParseResult::error(
			std::string(StringBuilder().append("Expected member name after '").append(operator_start_token.value()).append("'").commit()),
			operator_start_token);
	}

	Token member_name_token = peek_info();
	advance(); // consume member name

	TemplateTypeArgParsingResult explicit_template_args = parse_explicit_template_arguments_as_result(TokenDestroyPattern::Restore);
	if (explicit_template_args && peek() == "::"_tok) {
		explicit_template_args.destroy_pattern_ = TokenDestroyPattern::Discard;
		std::optional<TemplateArgumentVector> owner_template_args =
			explicit_template_args.read_template_type_args();
		if (!owner_template_args.has_value()) {
			return ParseResult::error(
				"Expected template arguments for qualified owner template-id",
				member_name_token);
		}

		advance(); // consume '::'
		bool saw_template_keyword = false;
		if (peek() == "template"_tok) {
			advance();
			saw_template_keyword = true;
		}

		Token qualified_member_token;
		if (peek() == "operator"_tok) {
			Token operator_keyword_token = peek_info();
			advance(); // consume 'operator'
			std::string_view operator_name;
			if (auto err = parse_operator_name(operator_keyword_token, operator_name)) {
				return std::move(*err);
			}
			qualified_member_token = Token(
				Token::Type::Identifier,
				operator_name,
				operator_keyword_token.line(),
				operator_keyword_token.column(),
				operator_keyword_token.file_index());
		} else if (peek().is_identifier()) {
			qualified_member_token = peek_info();
			advance(); // consume member name
		} else {
			return ParseResult::error("Expected identifier after '::'", current_token_);
		}

		std::optional<TemplateArgumentVector> member_template_args;
		std::vector<ASTNode> member_template_arg_nodes;
		if (peek() == "<"_tok || saw_template_keyword) {
			last_failed_template_arg_parse_handle_ = SIZE_MAX;
			member_template_args =
				parse_explicit_template_arguments(&member_template_arg_nodes);
			if (saw_template_keyword && !member_template_args.has_value()) {
				return ParseResult::error(
					"Expected explicit template arguments after 'template'",
					qualified_member_token);
			}
		}

		if (peek() != "("_tok) {
			return ParseResult::error(
				"Expected '(' after qualified member template-id",
				current_token_);
		}
		advance(); // consume '('

		auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
			.handle_pack_expansion = true,
			.collect_types = true,
			.expand_simple_packs = false});
		if (!args_result.success) {
			return ParseResult::error(
				args_result.error_message,
				args_result.error_token.value_or(current_token_));
		}
		ChunkedVector<ASTNode> args = std::move(args_result.args);
		std::vector<TypeSpecifierNode> arg_types = std::move(args_result.arg_types);
		if (!consume(")"_tok)) {
			return ParseResult::error(
				"Expected ')' after qualified member function call",
				current_token_);
		}

		const bool owner_args_dependent =
			postfixExplicitTemplateArgsRequireDeferredInstantiation(
				*owner_template_args);
		if (owner_args_dependent) {
			std::vector<PostfixDependentMemberSegmentInfo> member_segments;
			PostfixDependentMemberSegmentInfo member_segment;
			member_segment.name = qualified_member_token.handle().isValid()
				? qualified_member_token.handle()
				: StringTable::getOrInternStringHandle(qualified_member_token.value());
			if (member_template_args.has_value()) {
				member_segment.template_args =
					toTemplateArgInfoList(*member_template_args);
			}
			member_segments.push_back(std::move(member_segment));

			auto type_spec = emplace_node<TypeSpecifierNode>(
				TypeIndex{}.withCategory(TypeCategory::Auto),
				0,
				qualified_member_token,
				CVQualifier::None,
				ReferenceQualifier::None);
			auto& member_decl =
				emplace_node<DeclarationNode>(type_spec, qualified_member_token)
					.as<DeclarationNode>();
			std::string_view deferred_qualified_call_name =
				buildPostfixDependentQualifiedCallName(
					member_name_token.value(),
					member_segments);
			Token deferred_call_token(
				Token::Type::Identifier,
				deferred_qualified_call_name,
				qualified_member_token.line(),
				qualified_member_token.column(),
				qualified_member_token.file_index());
			result = emplace_node<ExpressionNode>(
				makeDirectCallExpr(
					member_decl,
					std::move(args),
					deferred_call_token));
			setCallQualifiedName(
				result->as<ExpressionNode>(),
				deferred_qualified_call_name);
			setCallDependentQualifiedLookupRecord(
				result->as<ExpressionNode>(),
				makePostfixDependentQualifiedNameRecord(
					member_name_token.handle().isValid()
						? member_name_token.handle()
						: StringTable::getOrInternStringHandle(member_name_token.value()),
					lookupPostfixRecordedDependentOwnerType(member_name_token.handle()),
					TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization,
					toTemplateArgInfoList(*owner_template_args),
					member_segments));
			if (!member_template_arg_nodes.empty()) {
				setCallTemplateArguments(
					result->as<ExpressionNode>(),
					std::move(member_template_arg_nodes));
			}
			return ParseResult::success(*result);
		}

		AliasTemplateMaterializationResult materialized_owner =
			resolveCanonicalInstantiatedOwnerForLookup(
				member_name_token.value(),
				std::span<const TemplateTypeArg>(
					owner_template_args->data(),
					owner_template_args->size()));
		std::string_view qualified_owner_name =
			materialized_owner.canonicalName();
		std::optional<ASTNode> instantiated_func;
		bool member_call_ambiguous = false;
		const bool delay_overload_resolution =
			callArgumentsRequireDelayedOverloadResolution(args);
		if (!qualified_owner_name.empty()) {
			FlashCpp::ScopedState guard_explicit_member_token(current_explicit_member_token_);
			current_explicit_member_token_ = &qualified_member_token;
			instantiated_func = tryInstantiateMemberFunctionTemplateCall(qualified_owner_name, qualified_member_token.value(), member_template_args, arg_types,
				!args.empty(), delay_overload_resolution, inferPostfixMemberReceiverValueCategory(*this, *result), &member_call_ambiguous);
		}
		if (!instantiated_func.has_value() && member_call_ambiguous && isHardUseLikeInstantiationMode()) {
			const std::string message =
				"Ambiguous member function overload for '" + std::string(qualified_member_token.value()) + "'";
			context_.diagnostics().report(
				DiagnosticId::AmbiguousMemberFunctionCall,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(qualified_member_token),
				message,
				{});
			return ParseResult::error(message, qualified_member_token);
		}

		if (instantiated_func.has_value() &&
			instantiated_func->is<FunctionDeclarationNode>()) {
			const auto& resolved_func =
				instantiated_func->as<FunctionDeclarationNode>();
			result = emplace_node<ExpressionNode>(
				makeResolvedMemberCallExpr(
					*result,
					resolved_func,
					std::move(args),
					qualified_member_token));
			attachResolvedMemberCallMetadata(
				result->as<ExpressionNode>(),
				current_template_definition_lookup_context_,
				qualified_member_token,
				arg_types,
				false,
				resolved_func);
			return ParseResult::success(*result);
		}

		result = makeUnresolvedMemberCallExpr(
			*result,
			std::move(args),
			qualified_member_token);
		if (!member_template_arg_nodes.empty()) {
			setCallTemplateArguments(
				result->as<ExpressionNode>(),
				std::move(member_template_arg_nodes));
		}
		const StringHandle qualified_owner_handle =
			materialized_owner.canonicalNameHandle();
		const std::string_view deferred_qualified_call_name =
			StringBuilder()
				.append(qualified_owner_name.empty()
					? member_name_token.value()
					: qualified_owner_name)
				.append("::")
				.append(qualified_member_token.value())
				.commit();
		setCallQualifiedName(
			result->as<ExpressionNode>(),
			deferred_qualified_call_name);
		if (qualified_owner_handle.isValid()) {
			TypeIndex owner_type =
				lookupPostfixRecordedDependentOwnerType(
					qualified_owner_handle);
			TemplateArgInfoVector
				owner_template_arguments;
			if (materialized_owner.resolved_type_info != nullptr) {
				owner_type =
					materialized_owner.resolved_type_info
						->registeredTypeIndex();
				owner_template_arguments =
					materialized_owner.resolved_type_info
						->templateArgs();
			}
			setCallDependentQualifiedLookupRecord(
				result->as<ExpressionNode>(),
				makeSingleSegmentPostfixDependentQualifiedNameRecord(
					qualified_owner_handle,
					owner_type,
					TypeInfo::DependentQualifiedNameRecord::OwnerKind::
						DependentInstantiation,
					std::move(owner_template_arguments),
					qualified_member_token.handle().isValid()
						? qualified_member_token.handle()
						: StringTable::getOrInternStringHandle(
								qualified_member_token.value()),
					member_template_args.has_value()
						? std::make_optional(
							  toTemplateArgInfoList(*member_template_args))
						: std::nullopt));
		}
		return ParseResult::success(*result);
	}

	if (peek() == "("_tok) {
		explicit_template_args.destroy_pattern_ = TokenDestroyPattern::Discard;

		const FunctionDeclarationNode* known_member_func = nullptr;
		if (!explicit_template_args) {
			known_member_func = tryResolveConcreteMemberFunction(result, member_name_token.value());
		}
		// Note: when explicit_template_args is set, we do NOT do an early instantiation
		// here (before parsing arguments), because the result would be discarded and —
		// more importantly — it would cache the FIRST overload candidate, preventing the
		// later call (tryInstantiateMemberFunctionTemplateCall below, which has the actual
		// call-argument types) from selecting the correct overload.

		advance(); // consume '('

		auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
			.handle_pack_expansion = true,
			.collect_types = true,
			.expand_simple_packs = false,
			.callee_decl = known_member_func});
		if (!args_result.success) {
			return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
		}
		ChunkedVector<ASTNode> args = std::move(args_result.args);
		std::vector<TypeSpecifierNode> arg_types = std::move(args_result.arg_types);

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after function call arguments", current_token_);
		}

		const bool delay_overload_resolution =
			callArgumentsRequireDelayedOverloadResolution(args);

		std::optional<std::string_view> object_struct_name;
		if (auto type_opt = get_expression_type(*result); type_opt.has_value() &&
													  is_struct_type(type_opt->category())) {
			TypeIndex type_idx = type_opt->type_index();
			if (type_idx.is_valid()) {
				if (const TypeInfo* type_info = tryGetTypeInfo(type_idx)) {
					if (!type_info->is_incomplete_instantiation_) {
						object_struct_name = StringTable::getStringView(type_info->name());
						instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
					}
				}
			}
		}

		if (template_instantiation_mode_ == TemplateInstantiationMode::SoftProbe &&
			object_struct_name.has_value() && !sfinae_type_map_.empty()) {
			StringHandle obj_name_handle = StringTable::getOrInternStringHandle(*object_struct_name);
			auto subst_it = sfinae_type_map_.find(obj_name_handle);
			if (subst_it != sfinae_type_map_.end()) {
				TypeIndex concrete_idx = subst_it->second;
				if (const TypeInfo* concrete_type = tryGetTypeInfo(concrete_idx)) {
					object_struct_name = StringTable::getStringView(concrete_type->name());
				}
			}
			bool member_found = false;
			for (auto& node : ast_nodes_) {
				if (node.is<StructDeclarationNode>()) {
					auto& sn = node.as<StructDeclarationNode>();
					if (sn.name() == *object_struct_name) {
						for (const auto& member : sn.members()) {
							if (member.declaration.is<DeclarationNode>()) {
								if (member.declaration.as<DeclarationNode>().identifier_token().value() == member_name_token.value()) {
									member_found = true;
									break;
								}
							}
						}
						if (!member_found) {
							for (const auto& mf : sn.member_functions()) {
								if (mf.is_constructor || mf.is_destructor)
									continue;
								if (mf.function_declaration.is<FunctionDeclarationNode>()) {
									const auto& func = mf.function_declaration.as<FunctionDeclarationNode>();
									if (func.decl_node().identifier_token().value() == member_name_token.value()) {
										member_found = true;
										break;
									}
								}
							}
						}
						break;
					}
				}
			}
			if (!member_found) {
				return ParseResult::error("SFINAE: member not found on concrete type", member_name_token);
			}
		}

		if (delay_overload_resolution) {
			if (std::optional<ParseResult> const_error =
					diagnoseConstIncompatibleConcreteReceiverMember(
						*result,
						member_name_token.value(),
						member_name_token);
				const_error.has_value()) {
				return std::move(*const_error);
			}
			result = makeUnresolvedMemberCallExpr(
				*result,
				std::move(args),
				member_name_token);
			return ParseResult::success(*result);
		}

		std::optional<ASTNode> instantiated_func;
		bool member_call_ambiguous = false;
		if (object_struct_name.has_value()) {
			FlashCpp::ScopedState guard_explicit_member_token(current_explicit_member_token_);
			current_explicit_member_token_ = &member_name_token;
			std::optional<TemplateArgumentVector> member_template_args;
			if (explicit_template_args) {
				member_template_args = explicit_template_args.read_template_type_args();
			}
			instantiated_func = tryInstantiateMemberFunctionTemplateCall(
				*object_struct_name,
				member_name_token.value(),
				member_template_args,
				arg_types,
				!args.empty(),
				// parse_function_arguments already produced the concrete arg-type list used
				// by this postfix path; keep the existing "no extra dependent deferral" behavior.
				false,
				inferPostfixMemberReceiverValueCategory(*this, *result),
				&member_call_ambiguous);
		}
		if (!instantiated_func.has_value() && member_call_ambiguous && isHardUseLikeInstantiationMode()) {
			const std::string message =
				"Ambiguous member function overload for '" + std::string(member_name_token.value()) + "'";
			context_.diagnostics().report(
				DiagnosticId::AmbiguousMemberFunctionCall,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(member_name_token),
				message,
				{});
			return ParseResult::error(message, member_name_token);
		}

		if (object_struct_name.has_value() && !instantiating_lazy_member_ &&
			isHardUseLikeInstantiationMode()) {
			std::string_view func_name = member_name_token.value();
			if (!func_name.empty()) {
				if (!instantiated_func.has_value()) {
					instantiating_lazy_member_ = true;
					auto restore_lazy_instantiation = ScopeGuard([&]() {
						instantiating_lazy_member_ = false;
					});
					instantiated_func =
						instantiateLazyMemberForCanonicalOwner(
							*object_struct_name,
							func_name,
							std::span<const TemplateTypeArg>{});
				}
				if (instantiated_func.has_value()) {
					FLASH_LOG(Templates, Trace, "Lazy instantiation completed for: ", *object_struct_name, "::", func_name);
				}
			}
		}

		if (object_struct_name.has_value() &&
			isHardUseLikeInstantiationMode() &&
			!known_member_func && !instantiated_func.has_value()) {
			if (const TypeInfo* object_type_info =
					findTypeByName(
						StringTable::getOrInternStringHandle(*object_struct_name));
				object_type_info != nullptr &&
				concreteOwnerHasMemberFunctionTemplate(
					*object_type_info,
					member_name_token.handle())) {
				const std::string message =
					"No matching member function for call to '" + std::string(member_name_token.value()) + "'";
				context_.diagnostics().report(
					DiagnosticId::NoViableMemberFunctionCall,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(member_name_token),
					message,
					{});
				return ParseResult::error(message, member_name_token);
			}
		}
		if (explicit_template_args &&
			object_struct_name.has_value() &&
			isHardUseLikeInstantiationMode() &&
			!instantiated_func.has_value()) {
			const std::string message =
				"No matching member function template for call to '" + std::string(member_name_token.value()) + "'";
			context_.diagnostics().report(
				DiagnosticId::NoViableMemberFunctionTemplateCall,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(member_name_token),
				message,
				{});
			return ParseResult::error(message, member_name_token);
		}
		if (known_member_func && !instantiated_func.has_value()) {
			if (!functionAcceptsArgumentCount(*known_member_func, args.size())) {
				const std::string message =
					"No matching member function for call to '" + std::string(member_name_token.value()) + "'";
				context_.diagnostics().report(
					DiagnosticId::NoViableMemberFunctionCall,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(member_name_token),
					message,
					{});
				return ParseResult::error(message, member_name_token);
			}
		}

		// C++ [class.member.lookup]/1: when the derived class declares ANY overload
		// of the same name, all base-class overloads are hidden.  The single-match
		// arity check above handles the case where tryResolveConcreteMemberFunction
		// found exactly one concrete overload.  This block handles the multi-overload
		// case (2+ local overloads cause tryResolveConcreteMemberFunction to return
		// nullptr).  If the derived class owns the name but no local overload accepts
		// the argument count, the call is ill-formed.
		if (!known_member_func && !instantiated_func.has_value() &&
			!explicit_template_args && object_struct_name.has_value() &&
			isHardUseLikeInstantiationMode()) {
			if (auto type_opt = get_expression_type(*result); type_opt.has_value() &&
														  is_struct_type(type_opt->category())) {
				TypeIndex type_idx = type_opt->type_index();
				const TypeInfo* type_info = tryGetTypeInfo(type_idx);
				const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
				if (struct_info) {
					StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name_token.value());
					const ConstAwareMemberCandidateSet visible_candidates = collectConstAwareVisibleMemberFunctionCandidates(
						struct_info, member_name_handle, false, true,
						[](const StructMemberFunction& member_func, const FunctionDeclarationNode&) {
							return !member_func.is_constructor && !member_func.is_destructor;
						});
					bool has_any_visible_overload = !visible_candidates.compatible.empty();
					bool has_arity_match = false;
					for (const StructMemberFunction* candidate : visible_candidates.compatible) {
						const FunctionDeclarationNode* candidate_decl = candidate != nullptr ? get_function_decl_node(candidate->function_decl) : nullptr;
						if (candidate_decl != nullptr && functionAcceptsArgumentCount(*candidate_decl, args.size())) {
							has_arity_match = true;
							break;
						}
					}
					if (has_any_visible_overload && !has_arity_match) {
						const std::string message =
							"No matching member function for call to '" + std::string(member_name_token.value()) + "'";
						context_.diagnostics().report(
							DiagnosticId::NoViableMemberFunctionCall,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(member_name_token),
							message,
							{});
						return ParseResult::error(message, member_name_token);
					}
				}
			}
		}

		if (!known_member_func && !instantiated_func.has_value()) {
			if (std::optional<ParseResult> const_error =
					diagnoseConstIncompatibleConcreteReceiverMember(
						*result,
						member_name_token.value(),
						member_name_token);
				const_error.has_value()) {
				return std::move(*const_error);
			}
		}

		std::optional<TypeSpecifierNode> member_call_return_type_hint;
		bool is_function_pointer_member_call = false;
		const FunctionDeclarationNode* callable_object_operator = nullptr;
		if (!known_member_func && !instantiated_func.has_value()) {
			if (auto type_opt = get_expression_type(*result);
				type_opt.has_value() && is_struct_type(type_opt->category())) {
				const TypeInfo* type_info = tryGetTypeInfo(type_opt->type_index());
				const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
				if (struct_info) {
					StringHandle member_name_handle =
						StringTable::getOrInternStringHandle(member_name_token.value());
					if (std::optional<StructMember> member =
							struct_info->findMemberRecursive(member_name_handle);
						member.has_value() &&
						member->memberType() == TypeCategory::FunctionPointer &&
						member->function_signature.has_value()) {
						is_function_pointer_member_call = true;
						TypeSpecifierNode function_pointer_type(
							TypeCategory::FunctionPointer,
							TypeQualifier::None,
							64,
							member_name_token,
							CVQualifier::None);
						function_pointer_type.set_type_index(
							member->type_index.withCategory(TypeCategory::FunctionPointer));
						function_pointer_type.set_function_signature(
							*member->function_signature);
						member_call_return_type_hint =
							FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
								function_pointer_type,
								member_name_token);
					} else if (member.has_value() &&
						is_struct_type(member->memberType())) {
						// A data member of class type is invoked through its own
						// `operator()`. Resolve the overload from the argument value
						// categories so the parser-facing return type agrees with the
						// runtime call instead of falling back to the synthetic int
						// type. The receiver here is still the object, so build the
						// member-access expression the call operator is selected on.
						std::optional<ASTNode> member_access_expr =
							emplace_node<ExpressionNode>(MemberAccessNode(*result, member_name_token, is_arrow_access));
						const std::vector<TypeSpecifierNode> deduced_member_arg_types = apply_lvalue_reference_deduction(args, arg_types);
						const bool all_member_arg_types_known = deduced_member_arg_types.size() == args.size();
						const ConcreteCallOperatorResolution member_call_operator_resolution =
							tryResolveConcreteCallOperator(
								member_access_expr,
								deduced_member_arg_types,
								args,
								args.size(),
								all_member_arg_types_known);
						if (member_call_operator_resolution.state ==
								ConcreteCallOperatorResolution::State::Resolved &&
							member_call_operator_resolution.function != nullptr) {
							callable_object_operator = member_call_operator_resolution.function;
						}
					}
				}
			}
		}

		const FunctionDeclarationNode* instantiated_func_decl =
			get_function_decl_node(instantiated_func);
		const FunctionDeclarationNode* func_ref_ptr = nullptr;
		if (instantiated_func_decl != nullptr) {
			func_ref_ptr = instantiated_func_decl;
		} else if (known_member_func) {
			func_ref_ptr = known_member_func;
		} else if (callable_object_operator != nullptr) {
			func_ref_ptr = callable_object_operator;
		} else {
			ASTNode temp_type;
			if (member_call_return_type_hint.has_value()) {
				temp_type = emplace_node<TypeSpecifierNode>(*member_call_return_type_hint);
			} else {
				TypeCategory placeholder_type = is_function_pointer_member_call
					? TypeCategory::Auto
					: TypeCategory::Int;
				int placeholder_size_bits = is_function_pointer_member_call ? 0 : 32;
				temp_type = emplace_node<TypeSpecifierNode>(
					placeholder_type,
					TypeQualifier::None,
					placeholder_size_bits,
					member_name_token,
					CVQualifier::None);
			}
			auto temp_decl = emplace_node<DeclarationNode>(temp_type, member_name_token);
			auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(temp_decl.as<DeclarationNode>());
			func_ref_ptr = &func_ref;
		}

		result = emplace_node<ExpressionNode>(
			makeResolvedMemberCallExpr(*result, *func_ref_ptr, std::move(args), member_name_token));
		if (member_call_return_type_hint.has_value()) {
			setCallParserReturnTypeHint(
				result->as<ExpressionNode>(),
				*member_call_return_type_hint);
		}
		if (instantiated_func_decl != nullptr ||
			known_member_func != nullptr) {
			attachResolvedMemberCallMetadata(
				result->as<ExpressionNode>(),
				current_template_definition_lookup_context_,
				member_name_token,
				arg_types,
				false,
				*func_ref_ptr);
		}
		return ParseResult::success(*result);
	}

	result = emplace_node<ExpressionNode>(
		MemberAccessNode(*result, member_name_token, is_arrow_access));
	return ParseResult::success(*result);
}

// True when peek is '.' or '->' immediately followed by '*' (.* / ->*).
// Does not consume tokens.
bool Parser::peek_is_pointer_to_member_operator() {
	const bool is_dot = peek().is_punctuator() && peek() == "."_tok;
	const bool is_arrow = peek() == "->"_tok;
	if (!is_dot && !is_arrow) {
		return false;
	}
	SaveHandle saved = save_token_position();
	advance(); // tentatively consume '.' or '->'
	const bool is_pm = peek() == "*"_tok;
	restore_token_position(saved);
	return is_pm;
}

// Apply pointer-to-member operators (.* / ->*) per C++ [expr.mptr.oper].
// Not a postfix operator: binds weaker than unary/cast, stronger than multiplicative.
// RHS is a cast-expression (parse_unary_expression), left-associative.
ParseResult Parser::apply_pointer_to_member_operators(ASTNode start_result, ExpressionContext context) {
	std::optional<ASTNode> result = start_result;

	constexpr int MAX_PM_ITERATIONS = 100;
	int pm_iteration = 0;
	while (result.has_value() && !peek().is_eof() && pm_iteration < MAX_PM_ITERATIONS) {
		++pm_iteration;

		if (!peek_is_pointer_to_member_operator()) {
			break;
		}

		const bool is_arrow = peek() == "->"_tok;
		Token operator_token = peek_info();
		advance(); // consume '.' or '->'
		advance(); // consume '*'

		ParseResult member_ptr_result = parse_unary_expression(context);
		if (member_ptr_result.is_error()) {
			return member_ptr_result;
		}
		if (!member_ptr_result.node().has_value()) {
			return ParseResult::error(
				is_arrow ? "Expected expression after '->*' operator" : "Expected expression after '.*' operator",
				current_token_);
		}

		result = emplace_node<ExpressionNode>(
			PointerToMemberAccessNode(*result, *member_ptr_result.node(), operator_token, is_arrow));
	}

	if (pm_iteration >= MAX_PM_ITERATIONS) {
		return ParseResult::error("Parser error: too many pointer-to-member operator iterations", current_token_);
	}

	if (result.has_value()) {
		return ParseResult::success(*result);
	}
	return ParseResult();
}

// Apply postfix operators (., ->, [], (), ++, --) to an existing expression result
// This allows cast expressions (static_cast, dynamic_cast, etc.) to be followed by member access
// e.g., static_cast<T&&>(t).operator<=>(u)
// Note: .* / ->* are NOT postfix — see apply_pointer_to_member_operators.
ParseResult Parser::apply_postfix_operators(ASTNode& start_result) {
	std::optional<ASTNode> result = start_result;

	// Handle postfix operators in a loop
	constexpr int MAX_POSTFIX_ITERATIONS = 100;	// Safety limit to prevent infinite loops
	int postfix_iteration = 0;
	while (result.has_value() && !peek().is_eof() && postfix_iteration < MAX_POSTFIX_ITERATIONS) {
		++postfix_iteration;
		FLASH_LOG_FORMAT(Parser, Debug, "apply_postfix_operators iteration {}: peek token type={}, value='{}'",
						 postfix_iteration, static_cast<int>(peek_info().type()), peek_info().value());

		// Check for ++ and -- postfix operators
		if (peek().is_operator()) {
			std::string_view op = peek_info().value();
			if (op == "++" || op == "--") {
				Token operator_token = current_token_;
				advance(); // consume the postfix operator

				// Create a postfix unary operator node (is_prefix = false)
				result = emplace_node<ExpressionNode>(
					UnaryOperatorNode(operator_token, *result, false));
				continue;  // Check for more postfix operators
			}
		}

		// Check for member access (. or ->). Pointer-to-member (.* / ->*) is handled
		// by apply_pointer_to_member_operators after unary/cast, not here.
		if ((peek().is_punctuator() && peek() == "."_tok) || peek() == "->"_tok) {
			// Leave '.'/'->' + '*' for the pm-expression layer.
			if (peek_is_pointer_to_member_operator()) {
				break;
			}

			Token member_operator_token = peek_info();
			advance(); // consume '.' or '->'

			ParseResult member_result = parse_member_postfix(result, member_operator_token);
			if (member_result.is_error()) {
				return member_result;
			}
			continue;
		}

		// Check for function call operator () - e.g., static_cast<T&&>(x)(args...)
		if (peek().is_punctuator() && peek() == "("_tok) {
			Token paren_token = peek_info();
			advance(); // consume '('

			// Parse function arguments
			auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
				.handle_pack_expansion = true,
				.collect_types = true,
				.expand_simple_packs = false});
			if (!args_result.success) {
				return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
			}
			ChunkedVector<ASTNode> args = std::move(args_result.args);

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after function call arguments", current_token_);
			}

			if (ParseResult call_result = finalizePostfixCallExpression(
					result,
					paren_token,
					std::move(args),
					std::move(args_result.arg_types));
				call_result.is_error()) {
				return call_result;
			}
			continue;
		}

		// Check for array subscript operator [] - e.g., static_cast<T*>(p)[i]
		if (peek().is_punctuator() && peek() == "["_tok) {
			Token bracket_token = peek_info();
			advance(); // consume '['

			ParseResult index_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (index_result.is_error()) {
				return index_result;
			}

			if (peek() != "]"_tok) {
				return ParseResult::error("Expected ']' after array index", current_token_);
			}
			advance(); // consume ']'

			if (auto index_node = index_result.node()) {
				result = emplace_node<ExpressionNode>(
					ArraySubscriptNode(*result, *index_node, bracket_token));
				continue;
			} else {
				return ParseResult::error("Invalid array index expression", bracket_token);
			}
		}

		// No more postfix operators we handle here - break
		break;
	}

	if (postfix_iteration >= MAX_POSTFIX_ITERATIONS) {
		return ParseResult::error("Parser error: too many postfix operator iterations", current_token_);
	}

	if (result.has_value()) {
		return ParseResult::success(*result);
	}

	return ParseResult();
}

// Phase 3: New postfix expression layer
// This function handles postfix operators: ++, --, [], (), ::, ., ->
// It calls parse_primary_expression and then handles postfix operators in a loop
ParseResult Parser::parse_postfix_expression(ExpressionContext context) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(PostfixExpression);
#endif
	// First, parse the primary expression
	ParseResult prim_result = parse_primary_expression(context);
	if (prim_result.is_error()) {
		return prim_result;
	}

	// Phase 3: Postfix operator loop moved from parse_primary_expression
	// This handles postfix operators: ++, --, [], (), ::, ., ->
	// The loop continues until we run out of postfix operators
	// Note: result is now an optional<ASTNode> (extracted from ParseResult) for compatibility with the postfix loop

	std::optional<ASTNode> result = prim_result.node();
	auto tryResolveQualifiedOwnerStruct = [&](const ASTNode& object_expr, std::span<const StringHandle> owner_segments) -> const StructTypeInfo* {
		auto type_opt = get_expression_type(object_expr);
		if (!type_opt.has_value()) {
			return nullptr;
		}
		const TypeInfo* type_info = tryResolveConcreteStructOwnerType(*type_opt, true);
		if (!type_info) {
			return nullptr;
		}
		if (type_info->is_incomplete_instantiation_) {
			instantiateLazyClassToPhase(type_info->name(), ClassInstantiationPhase::Full);
			type_info = findTypeByName(type_info->name());
			if (!type_info || type_info->is_incomplete_instantiation_) {
				return nullptr;
			}
		}

		auto refreshStructInfo = [&](const StructTypeInfo* owner_struct) -> const StructTypeInfo* {
			if (!owner_struct) {
				return nullptr;
			}
			instantiateLazyClassToPhase(owner_struct->name, ClassInstantiationPhase::Full);
			if (const TypeInfo* refreshed = findTypeByName(owner_struct->name)) {
				if (const StructTypeInfo* refreshed_struct = refreshed->getStructInfo()) {
					return refreshed_struct;
				}
			}
			return owner_struct;
		};

		auto matchesOwnerSegment = [&](const StructTypeInfo& owner_struct, StringHandle segment) -> bool {
			if (!segment.isValid()) {
				return false;
			}
			const std::string_view segment_name = StringTable::getStringView(segment);
			const std::string_view owner_name = StringTable::getStringView(owner_struct.name);
			if (owner_name == segment_name) {
				return true;
			}
			if (const size_t scope_pos = owner_name.rfind("::");
				scope_pos != std::string_view::npos) {
				return owner_name.substr(scope_pos + 2) == segment_name;
			}
			return false;
		};

		const StructTypeInfo* owner_struct = refreshStructInfo(type_info->getStructInfo());
		for (StringHandle segment : owner_segments) {
			if (!owner_struct) {
				return nullptr;
			}
			if (matchesOwnerSegment(*owner_struct, segment)) {
				continue;
			}

			const StructTypeInfo* matched_owner = nullptr;
			for (const auto& base_class : owner_struct->base_classes) {
				if (base_class.is_deferred || !base_class.type_index.is_valid()) {
					continue;
				}
				const TypeInfo* base_type_info = tryGetTypeInfo(base_class.type_index);
				const StructTypeInfo* base_struct =
					base_type_info ? refreshStructInfo(base_type_info->getStructInfo()) : nullptr;
				if (!base_struct) {
					continue;
				}
				if (base_class.name == StringTable::getStringView(segment) ||
					matchesOwnerSegment(*base_struct, segment)) {
					if (matched_owner && matched_owner != base_struct) {
						return nullptr;
					}
					matched_owner = base_struct;
				}
			}

			for (StructTypeInfo* nested_owner : owner_struct->getNestedClasses()) {
				const StructTypeInfo* nested_struct = refreshStructInfo(nested_owner);
				if (!nested_struct ||
					!matchesOwnerSegment(*nested_struct, segment)) {
					continue;
				}
				if (matched_owner && matched_owner != nested_struct) {
					return nullptr;
				}
				matched_owner = nested_struct;
			}

			if (!matched_owner) {
				return nullptr;
			}
			owner_struct = matched_owner;
		}

		return owner_struct;
	};
	auto tryResolveQualifiedMemberFunctionCall = [&](const ASTNode& object_expr,
												   std::span<const StringHandle> owner_segments,
												   StringHandle member_name_handle,
												   std::span<const TypeSpecifierNode> arg_types,
												   const ChunkedVector<ASTNode>& argument_nodes,
												   size_t argument_count) -> const FunctionDeclarationNode* {
		const StructTypeInfo* owner_struct =
			tryResolveQualifiedOwnerStruct(object_expr, owner_segments);
		if (!owner_struct || !member_name_handle.isValid()) {
			return nullptr;
		}

		DefinitionPreferredMemberOverloadSet candidate_set =
			collectVisibleMemberFunctionOverloadNodes(
				owner_struct,
				member_name_handle,
				true,
				[](const StructMemberFunction& member_func,
				   const FunctionDeclarationNode& candidate) {
					return !member_func.is_constructor &&
						!member_func.is_destructor &&
						!candidate.failed_substitution();
				});
		std::span<const ASTNode> candidates(
			candidate_set.all.data(),
			candidate_set.all.size());
		if (candidates.empty()) {
			return nullptr;
		}

		if (arg_types.size() == argument_count) {
			OverloadResolutionResult overload_result;
			if (auto object_type = get_expression_type(object_expr);
				object_type.has_value()) {
				overload_result = resolve_member_overload_with_argument_nodes_using_conversion(
					candidates,
					*object_type,
					arg_types,
					argument_nodes,
					[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
						return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
					});
			} else {
				overload_result = resolve_overload_with_argument_nodes_using_conversion(
					candidates,
					arg_types,
					argument_nodes,
					[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
						return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
					});
			}
			if (overload_result.has_match &&
				!overload_result.is_ambiguous &&
				overload_result.selected_overload != nullptr &&
				overload_result.selected_overload->is<FunctionDeclarationNode>()) {
				return &overload_result.selected_overload->as<FunctionDeclarationNode>();
			}
		}

		const FunctionDeclarationNode* matched_candidate = nullptr;
		for (const ASTNode& candidate_node : candidates) {
			const FunctionDeclarationNode& candidate =
				candidate_node.as<FunctionDeclarationNode>();
			if (!functionAcceptsArgumentCount(candidate, argument_count)) {
				continue;
			}
			if (matched_candidate) {
				return nullptr;
			}
			matched_candidate = &candidate;
		}

		return matched_candidate;
	};
	auto tryResolveCanonicalQualifiedOwnerName =
		[&](const ASTNode& object_expr,
			std::span<const StringHandle> owner_segments)
			-> std::optional<std::string_view> {
			if (owner_segments.empty()) {
				return std::nullopt;
			}

			if (owner_segments.front().isValid()) {
				const std::string_view root_owner_name =
					StringTable::getStringView(owner_segments.front());
				ResolvedQualifiedOwner resolved_root_owner =
					resolveQualifiedOwnerForLookup(root_owner_name);
				if (resolved_root_owner.resolved_from_current_context) {
					if (owner_segments.size() == 1) {
						return resolved_root_owner.lookup_name;
					}

					std::vector<QualifiedTypeMemberAccess> owner_chain;
					owner_chain.reserve(owner_segments.size() - 1);
					for (size_t owner_index = 1;
						 owner_index < owner_segments.size();
						 ++owner_index) {
						QualifiedTypeMemberAccess member_access;
						member_access.member_name = owner_segments[owner_index];
						owner_chain.push_back(std::move(member_access));
					}

					if (const TypeInfo* resolved_owner =
							resolveBaseClassMemberTypeChain(
								resolved_root_owner.lookup_name,
								std::span<const QualifiedTypeMemberAccess>(
									owner_chain.data(),
									owner_chain.size()));
						resolved_owner != nullptr) {
						return StringTable::getStringView(
							resolved_owner->name());
					}
				}
			}

			if (const StructTypeInfo* owner_struct =
					tryResolveQualifiedOwnerStruct(
						object_expr,
						owner_segments);
				owner_struct != nullptr) {
				return StringTable::getStringView(owner_struct->name);
			}

			return std::nullopt;
		};
	auto attachNestedNameSpecifierLookupRecord =
		[&](ExpressionNode& call_expr,
			std::span<const StringHandle> owner_segments,
			const Token& member_token,
			const std::optional<TemplateArgumentVector>& member_template_args) {
			// C++20 [class.qual]: persist the nested-name-specifier so later
			// substitution looks up in the nominated class, not the complete
			// object type.
			ResolvedQualifiedOwner resolved_root_owner;
			StringHandle current_owner_handle{};
			TypeIndex current_owner_type_index{};
			bool current_owner_is_valid = false;
			if (!owner_segments.empty() && owner_segments.front().isValid()) {
				resolved_root_owner = resolveQualifiedOwnerForLookup(
					StringTable::getStringView(owner_segments.front()));
			}
			if (resolved_root_owner.resolved_from_current_context &&
				resolved_root_owner.lookupNameHandle().isValid()) {
				current_owner_handle = resolved_root_owner.lookupNameHandle();
				if (resolved_root_owner.type_info != nullptr) {
					current_owner_type_index =
						resolved_root_owner.type_info->registeredTypeIndex();
				}
				current_owner_is_valid = true;
			} else if (!member_function_context_stack_.empty()) {
				current_owner_handle =
					member_function_context_stack_.back().struct_name;
				current_owner_type_index =
					member_function_context_stack_.back().struct_type_index;
				current_owner_is_valid = current_owner_handle.isValid();
			} else if (!struct_parsing_context_stack_.empty() &&
					   !struct_parsing_context_stack_.back().struct_name.empty()) {
				current_owner_handle = StringTable::getOrInternStringHandle(
					struct_parsing_context_stack_.back().struct_name);
				current_owner_is_valid = current_owner_handle.isValid();
			}
			if (!current_owner_is_valid) {
				return;
			}

			std::vector<PostfixDependentMemberSegmentInfo> member_segments;
			if (!resolved_root_owner.resolved_from_current_context) {
				member_segments.reserve(owner_segments.size() + 1);
				for (StringHandle owner_segment : owner_segments) {
					PostfixDependentMemberSegmentInfo member_segment;
					member_segment.name = owner_segment;
					member_segments.push_back(std::move(member_segment));
				}
			}
			PostfixDependentMemberSegmentInfo final_member_segment;
			final_member_segment.name =
				member_token.handle().isValid()
					? member_token.handle()
					: StringTable::getOrInternStringHandle(member_token.value());
			final_member_segment.template_args =
				member_template_args.has_value()
					? std::optional<TemplateArgInfoVector>(toTemplateArgInfoList(*member_template_args))
					: std::optional<TemplateArgInfoVector>{};
			member_segments.push_back(std::move(final_member_segment));
			TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind =
				resolved_root_owner.resolved_from_current_context
					? TypeInfo::DependentQualifiedNameRecord::OwnerKind::
						  DependentInstantiation
					: TypeInfo::DependentQualifiedNameRecord::OwnerKind::
						  CurrentInstantiation;
			TemplateArgInfoVector owner_template_arguments;
			if (resolved_root_owner.resolved_from_current_context &&
				resolved_root_owner.type_info != nullptr) {
				owner_template_arguments =
					resolved_root_owner.type_info->templateArgs();
			}
			setCallDependentQualifiedLookupRecord(
				call_expr,
				makePostfixDependentQualifiedNameRecord(
					current_owner_handle,
					current_owner_type_index,
					owner_kind,
					std::move(owner_template_arguments),
					member_segments));
		};
	auto tryInstantiateQualifiedMemberTemplateCall =
		[&](const ASTNode& object_expr,
			std::span<const StringHandle> owner_segments,
			std::string_view member_name,
			const std::optional<TemplateArgumentVector>& explicit_template_args,
			std::span<const TypeSpecifierNode> arg_types,
			bool has_call_args,
			bool has_dependent_call_args) -> std::optional<ASTNode> {
			if (explicit_template_args.has_value() &&
				postfixExplicitTemplateArgsRequireDeferredInstantiation(
					*explicit_template_args)) {
				return std::nullopt;
			}
			std::optional<std::string_view> canonical_owner_name =
				tryResolveCanonicalQualifiedOwnerName(
					object_expr,
					owner_segments);
			if (!canonical_owner_name.has_value()) {
				return std::nullopt;
			}
			return tryInstantiateMemberFunctionTemplateCall(*canonical_owner_name, member_name, explicit_template_args, arg_types, has_call_args,
				has_dependent_call_args, inferPostfixExpressionValueCategory(*this, object_expr), nullptr);
		};
	auto buildDeferredQualifiedMemberTemplatePlaceholder =
		[&](const ASTNode& object_expr,
			std::span<const StringHandle> owner_segments,
			const Token& member_token,
			const TemplateArgumentVector& member_template_args,
			std::vector<ASTNode>&& member_template_arg_nodes,
			ChunkedVector<ASTNode>&& args) -> ASTNode {
			std::string_view qualified_member_call_name =
				buildQualifiedMemberCallName(
					owner_segments,
					member_token.value());
			std::string_view qualified_member_template_lookup_name =
				qualified_member_call_name;
			const FunctionDeclarationNode*
				qualified_member_template_return_hint = nullptr;
			ResolvedQualifiedOwner resolved_root_owner;
			if (owner_segments.size() == 1) {
				resolved_root_owner =
					resolveQualifiedOwnerForLookup(
						StringTable::getStringView(owner_segments.front()));
				if (resolved_root_owner.resolved_from_current_context) {
					qualified_member_call_name =
						StringBuilder()
							.append(resolved_root_owner.lookup_name)
							.append("::")
							.append(member_token.value())
							.commit();
					qualified_member_template_lookup_name =
						StringBuilder()
							.append(resolved_root_owner.lookup_name)
							.append("::")
							.append(member_token.value())
							.commit();
				}
			}
			if (std::optional<std::string_view> canonical_owner_name =
					tryResolveCanonicalQualifiedOwnerName(
						object_expr,
						owner_segments);
				canonical_owner_name.has_value()) {
				qualified_member_template_lookup_name =
					StringBuilder()
						.append(*canonical_owner_name)
						.append("::")
						.append(member_token.value())
						.commit();
			}
			const std::vector<TemplateNameLookupCandidate>
				template_candidates =
					lookupFunctionTemplateCandidatesForInstantiation(
						qualified_member_template_lookup_name,
						0);
			std::vector<ASTNode> template_candidate_nodes;
			template_candidate_nodes.reserve(template_candidates.size());
			for (const TemplateNameLookupCandidate& candidate :
				 template_candidates) {
				template_candidate_nodes.push_back(candidate.declaration);
			}
			if (!template_candidate_nodes.empty()) {
				qualified_member_template_return_hint =
					this->trySelectUnambiguousParserReturnTypeHint(
						std::span<const ASTNode>(
							template_candidate_nodes.data(),
							template_candidate_nodes.size()));
			}

			ASTNode type_spec;
			if (qualified_member_template_return_hint != nullptr) {
				type_spec = emplace_node<TypeSpecifierNode>(
					qualified_member_template_return_hint
						->decl_node()
						.type_specifier_node());
			} else {
				type_spec = emplace_node<TypeSpecifierNode>(
					TypeIndex{}.withCategory(TypeCategory::Auto),
					0,
					member_token,
					CVQualifier::None,
					ReferenceQualifier::None);
			}
			auto& member_decl =
				emplace_node<DeclarationNode>(type_spec, member_token)
					.as<DeclarationNode>();
			auto& func_decl_node =
				emplace_node<FunctionDeclarationNode>(member_decl)
					.as<FunctionDeclarationNode>();
			ASTNode deferred_call = emplace_node<ExpressionNode>(
				makeResolvedMemberCallExpr(
					object_expr,
					func_decl_node,
					std::move(args),
					member_token));
			if (!member_template_arg_nodes.empty()) {
				setCallTemplateArguments(
					deferred_call.as<ExpressionNode>(),
					std::move(member_template_arg_nodes));
			}
			setCallQualifiedName(
				deferred_call.as<ExpressionNode>(),
				qualified_member_call_name);
			if (qualified_member_template_return_hint != nullptr) {
				setCallParserReturnTypeHint(
					deferred_call.as<ExpressionNode>(),
					qualified_member_template_return_hint
						->decl_node()
						.type_specifier_node());
			}

			attachNestedNameSpecifierLookupRecord(
				deferred_call.as<ExpressionNode>(),
				owner_segments,
				member_token,
				member_template_args);
			return deferred_call;
		};

	// Handle postfix operators in a loop
	constexpr int MAX_POSTFIX_ITERATIONS = 100;	// Safety limit to prevent infinite loops
	int postfix_iteration = 0;
	while (result.has_value() && !peek().is_eof() && postfix_iteration < MAX_POSTFIX_ITERATIONS) {
		++postfix_iteration;
		FLASH_LOG_FORMAT(Parser, Debug, "Postfix operator iteration {}: peek token type={}, value='{}'",
						 postfix_iteration, static_cast<int>(peek_info().type()), peek_info().value());
		if (peek().is_operator()) {
			std::string_view op = peek_info().value();
			if (op == "++" || op == "--") {
				Token operator_token = current_token_;
				advance(); // consume the postfix operator

				// Create a postfix unary operator node (is_prefix = false)
				result = emplace_node<ExpressionNode>(
					UnaryOperatorNode(operator_token, *result, false));
				continue;  // Check for more postfix operators
			}
		}

		// Check for function call operator () - for operator() overload or function pointer call
		if (peek().is_punctuator() && peek() == "("_tok) {
			Token paren_token = peek_info();
			advance(); // consume '('

			// Parse function arguments using unified helper
			auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
				.handle_pack_expansion = true,
				.collect_types = true,
				.expand_simple_packs = false});
			if (!args_result.success) {
				return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
			}
			ChunkedVector<ASTNode> args = std::move(args_result.args);
			std::vector<TypeSpecifierNode> arg_types = std::move(args_result.arg_types);

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after function call arguments", current_token_);
			}

			if (ParseResult call_result = finalizePostfixCallExpression(
					result,
					paren_token,
					std::move(args),
					std::move(arg_types));
				call_result.is_error()) {
				return call_result;
			}
			continue;
		}

		// Check for array subscript operator []
		if (peek().is_punctuator() && peek() == "["_tok) {
			Token bracket_token = peek_info();
			advance(); // consume '['

			// Parse the index expression
			ParseResult index_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (index_result.is_error()) {
				return index_result;
			}

			// Expect closing ']'
			if (peek() != "]"_tok) {
				return ParseResult::error("Expected ']' after array index", current_token_);
			}
			advance(); // consume ']'

			if (auto index_node = index_result.node()) {
				result = emplace_node<ExpressionNode>(
					ArraySubscriptNode(*result, *index_node, bracket_token));
				continue;  // Check for more postfix operators (e.g., arr[i][j])
			} else {
				return ParseResult::error("Invalid array index expression", bracket_token);
			}
		}

		// Check for scope resolution operator :: (namespace/class member access)
		if (peek().is_punctuator() && peek() == "::"_tok) {
			// Handle namespace::member or class::static_member syntax
			// We have an identifier (in result), now parse :: and the member name

			// Special case: obj.Base::member() - qualified member access through base class
			// When result is a MemberAccessNode, the :: is qualifying the member, not
			// the expression. Rewrite as member access with the final qualified name.
			if (result->is<ExpressionNode>()) {
				const ExpressionNode& expr = result->as<ExpressionNode>();
				if (std::holds_alternative<MemberAccessNode>(expr)) {
					const auto& member_access = std::get<MemberAccessNode>(expr);
					ASTNode object = member_access.object();
					bool is_arrow = member_access.is_arrow();
					std::vector<StringHandle> qualified_owner_segments;
					if (member_access.member_token().handle().isValid()) {
						qualified_owner_segments.push_back(member_access.member_token().handle());
					} else {
						qualified_owner_segments.push_back(
							StringTable::getOrInternStringHandle(member_access.member_name()));
					}

					// Save position before consuming any tokens so we can restore the
					// entire chain if we hit a non-identifier after any '::' in the chain
					// (e.g., obj.Base::~Base(), obj.Base::Inner::~Inner(), obj.Base::operator==())
					auto saved_pos = save_token_position();
					advance(); // consume '::'

					// Skip 'template' keyword if present (dependent context disambiguator)
					if (peek() == "template"_tok)
						advance();

					// Consume all qualified parts: Base::Inner::member
					// Each iteration consumes one identifier; if followed by :: we loop again
					bool handled = false;
					while (peek().is_identifier()) {
						Token qualified_member_token = peek_info();
						advance();

						if (peek() == "::"_tok) {
							qualified_owner_segments.push_back(
								qualified_member_token.handle().isValid()
									? qualified_member_token.handle()
									: StringTable::getOrInternStringHandle(qualified_member_token.value()));
							advance(); // consume '::'
							if (peek() == "template"_tok)
								advance();
							continue; // keep consuming qualified parts
						}

						// This is the final member name
						TemplateTypeArgParsingResult explicit_template_args =
							parse_explicit_template_arguments_as_result(
								TokenDestroyPattern::Restore);
						// Check if it's a member function call
						if (peek() == "("_tok) {
							explicit_template_args.destroy_pattern_ =
								TokenDestroyPattern::Discard;
							advance(); // consume '('
							auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
								.handle_pack_expansion = true,
								.collect_types = true,
								.expand_simple_packs = false});
							if (!args_result.success) {
								return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
							}
							ChunkedVector<ASTNode> args = std::move(args_result.args);
							if (!consume(")"_tok)) {
								return ParseResult::error("Expected ')' after qualified member function call", current_token_);
							}
							std::optional<TemplateArgumentVector>
								member_template_args;
							std::vector<ASTNode> member_template_arg_nodes;
							if (explicit_template_args) {
								member_template_args =
									explicit_template_args.read_template_type_args();
								member_template_arg_nodes =
									materializeTemplateArgumentNodes(
										*member_template_args,
										qualified_member_token);
							}
							std::optional<ASTNode> instantiated_func =
								tryInstantiateQualifiedMemberTemplateCall(
									object,
									qualified_owner_segments,
									qualified_member_token.value(),
									member_template_args,
									args_result.arg_types,
									!args.empty(),
									false);
							const FunctionDeclarationNode* resolved_func = nullptr;
							if (instantiated_func.has_value() &&
								instantiated_func->is<FunctionDeclarationNode>()) {
								resolved_func =
									&instantiated_func
										 ->as<FunctionDeclarationNode>();
							} else if (!member_template_args.has_value()) {
								resolved_func =
									tryResolveQualifiedMemberFunctionCall(
										object,
										qualified_owner_segments,
										qualified_member_token.handle().isValid()
											? qualified_member_token.handle()
											: StringTable::getOrInternStringHandle(qualified_member_token.value()),
										args_result.arg_types,
										args,
										args.size());
							}
							if (resolved_func != nullptr) {
								result = emplace_node<ExpressionNode>(
									makeResolvedMemberCallExpr(object, *resolved_func, std::move(args), qualified_member_token));
								attachResolvedMemberCallMetadata(
									result->as<ExpressionNode>(),
									current_template_definition_lookup_context_,
									qualified_member_token,
									args_result.arg_types,
									false,
									*resolved_func);
								attachNestedNameSpecifierLookupRecord(
									result->as<ExpressionNode>(),
									qualified_owner_segments,
									qualified_member_token,
									member_template_args);
							} else {
								if (member_template_args.has_value()) {
									result =
										buildDeferredQualifiedMemberTemplatePlaceholder(
											object,
											qualified_owner_segments,
											qualified_member_token,
											*member_template_args,
											std::move(
												member_template_arg_nodes),
											std::move(args));
								} else {
									ASTNode type_spec =
										emplace_node<TypeSpecifierNode>(
											TypeIndex{}.withCategory(
												TypeCategory::Auto),
											0,
											qualified_member_token,
											CVQualifier::None,
											ReferenceQualifier::None);
									auto& member_decl =
										emplace_node<DeclarationNode>(
											type_spec,
											qualified_member_token)
											.as<DeclarationNode>();
									auto& func_decl_node =
										emplace_node<FunctionDeclarationNode>(
											member_decl)
											.as<FunctionDeclarationNode>();
									result = emplace_node<ExpressionNode>(
										makeResolvedMemberCallExpr(
											object,
											func_decl_node,
											std::move(args),
											qualified_member_token));
									attachNestedNameSpecifierLookupRecord(
										result->as<ExpressionNode>(),
										qualified_owner_segments,
										qualified_member_token,
										member_template_args);
								}
							}
						} else {
							// Simple qualified member access
							result = emplace_node<ExpressionNode>(
								MemberAccessNode(object, qualified_member_token, is_arrow));
						}
						handled = true;
						break;
					}

					// Handle qualified operator call on member: obj.Base::operator=()
					if (!handled && peek() == "operator"_tok) {
						advance(); // consume 'operator'
						Token operator_keyword_token = current_token_;
						std::string_view op_name;
						if (auto err = parse_operator_name(operator_keyword_token, op_name)) {
							discard_saved_token(saved_pos);
							return std::move(*err);
						}
						Token op_token(Token::Type::Identifier, op_name,
									   operator_keyword_token.line(), operator_keyword_token.column(), operator_keyword_token.file_index());
						TemplateTypeArgParsingResult explicit_template_args =
							parse_explicit_template_arguments_as_result(
								TokenDestroyPattern::Restore);
						if (peek() == "("_tok) {
							explicit_template_args.destroy_pattern_ =
								TokenDestroyPattern::Discard;
							advance(); // consume '('
							auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
								.handle_pack_expansion = true,
								.collect_types = true,
								.expand_simple_packs = false});
							if (!args_result.success) {
								discard_saved_token(saved_pos);
								return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
							}
							if (!consume(")"_tok)) {
								discard_saved_token(saved_pos);
								return ParseResult::error("Expected ')' after qualified operator member call", current_token_);
							}
							std::optional<TemplateArgumentVector>
								member_template_args;
							std::vector<ASTNode> member_template_arg_nodes;
							if (explicit_template_args) {
								member_template_args =
									explicit_template_args.read_template_type_args();
								member_template_arg_nodes =
									materializeTemplateArgumentNodes(
										*member_template_args,
										op_token);
							}
							std::optional<ASTNode> instantiated_func =
								tryInstantiateQualifiedMemberTemplateCall(
									object,
									qualified_owner_segments,
									op_token.value(),
									member_template_args,
									args_result.arg_types,
									!args_result.args.empty(),
									false);
							const FunctionDeclarationNode* resolved_func = nullptr;
							if (instantiated_func.has_value() &&
								instantiated_func->is<FunctionDeclarationNode>()) {
								resolved_func =
									&instantiated_func
										 ->as<FunctionDeclarationNode>();
							} else if (!member_template_args.has_value()) {
								resolved_func =
									tryResolveQualifiedMemberFunctionCall(
										object,
										qualified_owner_segments,
										op_token.handle().isValid()
											? op_token.handle()
											: StringTable::getOrInternStringHandle(op_token.value()),
										args_result.arg_types,
										args_result.args,
										args_result.args.size());
							}
							if (resolved_func != nullptr) {
								result = emplace_node<ExpressionNode>(
									makeResolvedMemberCallExpr(object, *resolved_func, std::move(args_result.args), op_token));
								attachResolvedMemberCallMetadata(
									result->as<ExpressionNode>(),
									current_template_definition_lookup_context_,
									op_token,
									args_result.arg_types,
									false,
									*resolved_func);
								attachNestedNameSpecifierLookupRecord(
									result->as<ExpressionNode>(),
									qualified_owner_segments,
									op_token,
									member_template_args);
							} else {
								if (member_template_args.has_value()) {
									result =
										buildDeferredQualifiedMemberTemplatePlaceholder(
											object,
											qualified_owner_segments,
											op_token,
											*member_template_args,
											std::move(
												member_template_arg_nodes),
											std::move(args_result.args));
								} else {
									auto type_spec =
										emplace_node<TypeSpecifierNode>(
											TypeIndex{}.withCategory(
												TypeCategory::Auto),
											0,
											op_token,
											CVQualifier::None,
											ReferenceQualifier::None);
									auto& member_decl =
										emplace_node<DeclarationNode>(
											type_spec,
											op_token)
											.as<DeclarationNode>();
									auto& func_decl_node =
										emplace_node<FunctionDeclarationNode>(
											member_decl)
											.as<FunctionDeclarationNode>();
									result = emplace_node<ExpressionNode>(
										makeResolvedMemberCallExpr(
											object,
											func_decl_node,
											std::move(args_result.args),
											op_token));
									attachNestedNameSpecifierLookupRecord(
										result->as<ExpressionNode>(),
										qualified_owner_segments,
										op_token,
										member_template_args);
								}
							}
							handled = true;
						}
					}

					if (handled) {
						discard_saved_token(saved_pos);
						continue;
					}

					// Non-identifier after :: (e.g., ~, operator) — restore entire chain
					// and fall through to the normal :: handler
					restore_token_position(saved_pos);
				}
			}

			advance(); // consume '::'

			// Handle qualified operator call: Type::operator=()
			if (peek() == "operator"_tok) {
				// Get the namespace/class name from the current result
				std::string_view namespace_name;
				if (result->is<ExpressionNode>()) {
					const ExpressionNode& expr = result->as<ExpressionNode>();
					if (const auto* identifier_ptr = std::get_if<IdentifierNode>(&expr)) {
						namespace_name = identifier_ptr->name();
					} else {
						return ParseResult::error("Invalid left operand for '::'", current_token_);
					}
				} else {
					return ParseResult::error("Expected identifier before '::'", current_token_);
				}
				advance(); // consume 'operator'
				std::vector<StringType<32>> namespaces;
				namespaces.emplace_back(StringType<32>(namespace_name));
				return parse_qualified_operator_call(current_token_, namespaces);
			}

			// Expect an identifier after ::
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected identifier after '::'", current_token_);
			}

			// Get the namespace/class name from the current result
			std::string_view namespace_name;
			if (result->is<ExpressionNode>()) {
				const ExpressionNode& expr = result->as<ExpressionNode>();
				if (const auto* identifier_ptr = std::get_if<IdentifierNode>(&expr)) {
					namespace_name = identifier_ptr->name();
				} else {
					return ParseResult::error("Invalid left operand for '::'", current_token_);
				}
			} else {
				return ParseResult::error("Expected identifier before '::'", current_token_);
			}

			// Now parse the rest as a qualified identifier
			std::vector<StringType<32>> namespaces;
			namespaces.emplace_back(StringType<32>(namespace_name));

			Token final_identifier = peek_info();
			advance(); // consume the identifier after ::

			// Check if there are more :: following (e.g., A::B::C)
			while (peek() == "::"_tok) {
				namespaces.emplace_back(StringType<32>(final_identifier.value()));
				advance(); // consume ::

				// Handle qualified operator call: A::B::operator=()
				if (peek() == "operator"_tok) {
					advance(); // consume 'operator'
					return parse_qualified_operator_call(current_token_, namespaces);
				}

				if (!peek().is_identifier()) {
					return ParseResult::error("Expected identifier after '::'", current_token_);
				}
				final_identifier = peek_info();
				advance(); // consume identifier
			}

			// Look up the qualified identifier
			auto qualified_symbol = gSymbolTable.lookup_qualified(namespaces, final_identifier.value());

			// Check if this is followed by template arguments: ns::func<Args>
			std::optional<TemplateArgumentVector> template_args;
			if (peek() == "<"_tok) {
				template_args = parse_explicit_template_arguments();
				// If parsing failed, it might be a less-than operator, continue normally
			}

			// Check if this is a brace initialization: ns::Class<Args>{}
			if (template_args.has_value() && peek() == "{"_tok) {
				// Build the qualified name for lookup
				std::string_view qualified_name = buildQualifiedNameFromStrings(namespaces, final_identifier.value());

				// Parse the brace initialization using the helper
				ParseResult brace_init_result = parse_template_brace_initialization(*template_args, qualified_name, final_identifier);
				if (brace_init_result.is_error()) {
					// If parsing failed, fall through to error handling
					FLASH_LOG_FORMAT(Parser, Debug, "Brace initialization parsing failed: {}", brace_init_result.error_message());
				} else if (brace_init_result.node().has_value()) {
					result = brace_init_result.node();
					continue; // Check for more postfix operators
				}
			}

			// Check if this is a function call
			if (peek() == "("_tok) {
				advance(); // consume '('

				// Parse function arguments using unified helper (collect types for template deduction)
				auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
					.handle_pack_expansion = true,
					.collect_types = true,
					.expand_simple_packs = false});
				if (!args_result.success) {
					return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
				}
				ChunkedVector<ASTNode> args = std::move(args_result.args);

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after function call arguments", current_token_);
				}
				std::vector<TypeSpecifierNode> arg_types =
					apply_lvalue_reference_deduction(
						args,
						args_result.arg_types);
				// Get the DeclarationNode
				auto getDeclarationNode = [](const ASTNode& node) -> const DeclarationNode* {
					if (node.is<DeclarationNode>()) {
						return &node.as<DeclarationNode>();
					} else if (node.is<FunctionDeclarationNode>()) {
						return &node.as<FunctionDeclarationNode>().decl_node();
					} else if (node.is<VariableDeclarationNode>()) {
						return &node.as<VariableDeclarationNode>().declaration();
					} else if (node.is<TemplateFunctionDeclarationNode>()) {
						// Handle template function declarations - extract the inner function declaration
						return &node.as<TemplateFunctionDeclarationNode>().function_declaration().as<FunctionDeclarationNode>().decl_node();
					}
					return nullptr;
				};
				StringBuilder class_scope_builder;
				for (size_t i = 0; i < namespaces.size(); ++i) {
					if (i > 0) {
						class_scope_builder.append("::");
					}
					class_scope_builder.append(std::string_view(namespaces[i]));
				}
				std::string_view class_scope = class_scope_builder.commit();
				StringHandle class_name_handle =
					StringTable::getOrInternStringHandle(class_scope);
				const FunctionDeclarationNode* class_owner_return_hint = nullptr;
				bool recognized_class_owner_qualification = false;
				auto resolveQualifiedStaticMemberFromOwner =
					[&]() -> const FunctionDeclarationNode* {
						class_owner_return_hint = nullptr;
						const TypeInfo* owner_type_info =
							lookupSubstitutedTypeParameter(class_name_handle);
						if (owner_type_info == nullptr) {
							owner_type_info = lookupTypeInCurrentContext(class_name_handle);
						}
						if (owner_type_info == nullptr) {
							auto class_type_it = getTypesByNameMap().find(class_name_handle);
							if (class_type_it != getTypesByNameMap().end()) {
								owner_type_info = class_type_it->second;
							}
						}
						if (owner_type_info == nullptr) {
							return nullptr;
						}
						if (owner_type_info->isTypeAlias() &&
							owner_type_info->type_index_.is_valid()) {
							ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
								owner_type_info->registeredTypeIndex().withCategory(
									owner_type_info->typeEnum()));
							if (resolved_alias.terminal_type_info != nullptr) {
								owner_type_info = resolved_alias.terminal_type_info;
							} else if (resolved_alias.type_index.is_valid()) {
								if (const TypeInfo* resolved_type =
										tryGetTypeInfo(resolved_alias.type_index)) {
									owner_type_info = resolved_type;
								}
							}
						}
						instantiateLazyClassToPhase(
							owner_type_info->name(),
							ClassInstantiationPhase::Full);
						std::string_view owner_name =
							StringTable::getStringView(owner_type_info->name());
						instantiateLazyMemberForCanonicalOwner(
							owner_name,
							final_identifier.value(),
							std::span<const TemplateTypeArg>{});
						const StructTypeInfo* struct_info = owner_type_info->getStructInfo();
						if (struct_info == nullptr) {
							struct_info = tryGetStructTypeInfo(
								owner_type_info->registeredTypeIndex());
						}
						if (struct_info == nullptr) {
							return nullptr;
						}
						recognized_class_owner_qualification = true;
						DefinitionPreferredMemberOverloadSet candidate_set =
							collectVisibleMemberFunctionOverloadNodes(
								struct_info,
								final_identifier.handle(),
								true,
								[](const StructMemberFunction& member_func,
								   const FunctionDeclarationNode& candidate) {
									return !member_func.is_constructor &&
										!member_func.is_destructor &&
										candidate.is_static();
								});
						auto resolve_from_candidates =
							[&](std::span<const ASTNode> overloads)
								-> const FunctionDeclarationNode* {
								if (overloads.empty()) {
									return nullptr;
								}
								const OverloadResolutionResult overload_result =
									resolve_overload_with_argument_nodes_using_conversion(
										overloads,
										arg_types,
										args,
										[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
											return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
										});
								if (overload_result.has_match &&
									!overload_result.is_ambiguous &&
									overload_result.selected_overload != nullptr) {
									return get_function_decl_node(
										*overload_result.selected_overload);
								}
								return nullptr;
							};
						if (const FunctionDeclarationNode* definition_match =
								resolve_from_candidates(
									std::span<const ASTNode>(
										candidate_set.definition_preferred.data(),
										candidate_set.definition_preferred.size()));
							definition_match != nullptr) {
							return definition_match;
						}
						if (const FunctionDeclarationNode* resolved_match =
								resolve_from_candidates(
									std::span<const ASTNode>(
										candidate_set.all.data(),
										candidate_set.all.size()));
							resolved_match != nullptr) {
							return resolved_match;
						}
						class_owner_return_hint =
							this->trySelectUnambiguousParserReturnTypeHint(
								std::span<const ASTNode>(
									candidate_set.definition_preferred.data(),
									candidate_set.definition_preferred.size()));
						if (class_owner_return_hint == nullptr) {
							class_owner_return_hint =
								this->trySelectUnambiguousParserReturnTypeHint(
									std::span<const ASTNode>(
										candidate_set.all.data(),
										candidate_set.all.size()));
						}
						return nullptr;
					};

				const DeclarationNode* decl_ptr = qualified_symbol.has_value() ? getDeclarationNode(*qualified_symbol) : nullptr;
				if (!decl_ptr) {
					if (const FunctionDeclarationNode* resolved_member =
							resolveQualifiedStaticMemberFromOwner();
						resolved_member != nullptr) {
						qualified_symbol = ASTNode(resolved_member);
						decl_ptr = &resolved_member->decl_node();
					}
				}
				if (qualified_symbol.has_value() && qualified_symbol->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& func_decl = qualified_symbol->as<FunctionDeclarationNode>();
					if (!func_decl.is_materialized()) {
						auto class_type_it = getTypesByNameMap().find(class_name_handle);
						if (class_type_it != getTypesByNameMap().end() && class_type_it->second->isTemplateInstantiation()) {
							if (!instantiating_lazy_member_) {
								instantiating_lazy_member_ = true;
								auto restore_lazy_instantiation = ScopeGuard([&]() {
									instantiating_lazy_member_ = false;
								});
								auto instantiated_func =
									instantiateLazyMemberForCanonicalOwner(
										class_scope,
										final_identifier.value(),
										std::span<const TemplateTypeArg>{});
								if (const FunctionDeclarationNode* instantiated_func_decl =
										get_function_decl_node(instantiated_func);
									instantiated_func_decl != nullptr) {
									qualified_symbol = ASTNode(instantiated_func_decl);
									decl_ptr = &instantiated_func_decl->decl_node();
								}
							}
						}
					}
					if (const FunctionDeclarationNode* resolved_member =
							resolveQualifiedStaticMemberFromOwner();
						resolved_member != nullptr &&
						(!func_decl.get_definition().has_value() ||
						 resolved_member->get_definition().has_value())) {
						qualified_symbol = ASTNode(resolved_member);
						decl_ptr = &resolved_member->decl_node();
					}
				}

				// If symbol not found and we're not in extern "C", try template instantiation
				if (!decl_ptr && current_linkage_ != Linkage::C) {
					// Build qualified template name (e.g., "std::move")
					std::string_view qualified_name = buildQualifiedNameFromStrings(namespaces, final_identifier.value());

					// Try explicit template instantiation first if template arguments were provided
					// (e.g., ns::func<true>(args) should use try_instantiate_template_explicit)
					if (template_args.has_value()) {
						std::optional<ASTNode> template_inst = try_instantiate_template_explicit(qualified_name, *template_args, arg_types);
						if (!template_inst.has_value()) {
							// Also try without namespace prefix
							template_inst = try_instantiate_template_explicit(final_identifier.value(), *template_args, arg_types);
						}
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(template_inst);
							func_decl != nullptr) {
							qualified_symbol = ASTNode(func_decl);
							decl_ptr = &func_decl->decl_node();
							FLASH_LOG(Parser, Debug, "Successfully instantiated qualified template with explicit args: ", qualified_name);
						}
					}

					// Fall back to argument-type-based deduction
					if (!decl_ptr) {
						// Try to instantiate the qualified template function
						if (!arg_types.empty()) {
							std::optional<ASTNode> template_inst = try_instantiate_template(qualified_name, arg_types);
							if (const FunctionDeclarationNode* func_decl =
									get_function_decl_node(template_inst);
								func_decl != nullptr) {
								qualified_symbol = ASTNode(func_decl);
								decl_ptr = &func_decl->decl_node();
								FLASH_LOG(Parser, Debug, "Successfully instantiated qualified template: ", qualified_name);
							}
						}
					}
				}

				if (!decl_ptr && recognized_class_owner_qualification) {
					auto placeholder_type = emplace_node<TypeSpecifierNode>(
						TypeCategory::Int,
						TypeQualifier::None,
						32,
						final_identifier,
						CVQualifier::None);
					ASTNode placeholder_decl =
						emplace_node<DeclarationNode>(placeholder_type, final_identifier);
					ASTNode function_call_node = emplace_node<ExpressionNode>(
						makeDeferredOrdinaryDirectCallExpr(
							placeholder_decl,
							std::move(args),
							final_identifier));
					setCallQualifiedName(
						function_call_node.as<ExpressionNode>(),
						buildQualifiedNameFromStrings(
							namespaces,
							final_identifier.value()));
					setCallDependentQualifiedLookupRecord(
						function_call_node.as<ExpressionNode>(),
						makeSingleSegmentPostfixDependentQualifiedNameRecord(
							class_name_handle,
							lookupPostfixRecordedDependentOwnerType(
								class_name_handle),
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::
								UnknownSpecialization,
							{},
							final_identifier.handle(),
							template_args.has_value()
								? std::make_optional(
									  toTemplateArgInfoList(*template_args))
								: std::nullopt));
					if (class_owner_return_hint != nullptr) {
						setCallParserReturnTypeHint(
							function_call_node.as<ExpressionNode>(),
							class_owner_return_hint->decl_node().type_specifier_node());
					}
					if (template_args.has_value()) {
						setCallTemplateArguments(
							function_call_node.as<ExpressionNode>(),
							materializeTemplateArgumentNodes(
								*template_args,
								final_identifier));
					}
					result = function_call_node;
					continue;
				}

				if (!decl_ptr) {
					// Validate that the namespace path actually exists before creating a forward declaration.
					// This catches errors like f2::func() when only namespace f exists.
					NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces);
					if (!validateQualifiedNamespace(ns_handle, final_identifier, (parsing_template_depth_ > 0))) {
						const std::string message = std::string(StringBuilder()
							.append("Use of undeclared identifier '")
							.append(buildQualifiedNameFromStrings(namespaces, final_identifier.value()))
							.append("'")
							.commit());
						context_.diagnostics().report(
							DiagnosticId::UndeclaredQualifiedIdentifier,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(final_identifier),
							message,
							{});
						return ParseResult::error(message, final_identifier);
					}
					// Namespace exists — create forward declaration for external functions (e.g., std::print)
					auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, final_identifier, CVQualifier::None);
					auto forward_decl = emplace_node<DeclarationNode>(type_node, final_identifier);
					decl_ptr = &forward_decl.as<DeclarationNode>();
				}

				// Create function call node
				auto function_call_node = emplace_node<ExpressionNode>(
					qualified_symbol.has_value() && qualified_symbol->is<FunctionDeclarationNode>()
						? makeResolvedCallExpr(qualified_symbol->as<FunctionDeclarationNode>(), std::move(args), final_identifier)
						: makeDirectCallExpr(*decl_ptr, std::move(args), final_identifier));

				// If the function has a pre-computed mangled name, set it on the call expression
				if (qualified_symbol.has_value() && qualified_symbol->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& func_decl = qualified_symbol->as<FunctionDeclarationNode>();
					attachResolvedPostfixDirectCallMetadata(
						function_call_node.as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						final_identifier,
						arg_types,
						false,
						func_decl,
						true,
						false,
						buildQualifiedNameFromStrings(namespaces, final_identifier.value()));
					if (func_decl.has_mangled_name()) {
						FLASH_LOG(Parser, Debug, "Set mangled name on qualified call expression (postfix path): {}", func_decl.mangled_name());
					}
				}

				result = function_call_node;
				continue; // Check for more postfix operators
			}

			// DEBUG: Log what we have at this point
			if (!peek().is_eof()) {
				FLASH_LOG(Templates, Trace, "After function call check: template_args.has_value()=", template_args.has_value(),
						  ", peek='", peek_info().value(), "', peek.empty()=", peek_info().value().empty());
			}

			if (template_args.has_value() && !peek_info().value().empty() && peek() != "("_tok) {
				// This might be a variable template usage with qualified name: ns::var_template<Args>
				// Build the qualified name for lookup
				std::string_view qualified_name = buildQualifiedNameFromStrings(namespaces, final_identifier.value());
				FLASH_LOG(Templates, Trace, "Checking for qualified template: ", qualified_name, ", peek='", peek_info().value(), "'");

				TemplateNameLookupResult qualified_var_lookup = gTemplateRegistry.lookupTemplateName(
					buildTemplateNameLookupRequest(
						StringTable::getOrInternStringHandle(qualified_name),
						TemplateNameLookupKind::Qualified,
						false));
				TemplateNameLookupResult unqualified_var_lookup;
				std::string_view variable_template_lookup_name = qualified_name;
				if (!qualified_var_lookup.hasVariableTemplate()) {
					unqualified_var_lookup = gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							final_identifier.handle(),
							TemplateNameLookupKind::Ordinary,
							false));
					if (unqualified_var_lookup.hasVariableTemplate()) {
						variable_template_lookup_name = final_identifier.value();
					}
				}

				const bool has_variable_template =
					qualified_var_lookup.hasVariableTemplate() ||
					unqualified_var_lookup.hasVariableTemplate();
				if (has_variable_template) {
					FLASH_LOG(Templates, Debug, "Found variable template: ", variable_template_lookup_name);
					auto instantiated_var = try_instantiate_variable_template(variable_template_lookup_name, *template_args, nullptr);
					if (instantiated_var.has_value()) {
						// Get the instantiated variable name
						std::string_view inst_name;
						if (instantiated_var->is<VariableDeclarationNode>()) {
							const auto& var_decl = instantiated_var->as<VariableDeclarationNode>();
							const auto& decl = var_decl.declaration();
							inst_name = decl.identifier_token().value();
						} else if (instantiated_var->is<DeclarationNode>()) {
							const auto& decl = instantiated_var->as<DeclarationNode>();
							inst_name = decl.identifier_token().value();
						} else {
							inst_name = qualified_name;	// Fallback
						}

						// Return identifier reference to the instantiated variable
						Token inst_token(Token::Type::Identifier, inst_name,
										 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
						result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
						FLASH_LOG(Templates, Debug, "Successfully instantiated qualified variable template: ", variable_template_lookup_name);
						continue; // Check for more postfix operators
					}
				}

				// Not a variable template - check if it's a class template that needs instantiation
				// If we have template args, try to instantiate the class template
				// This handles patterns like: std::is_integral<int>::value
				if (!has_variable_template) {
					FLASH_LOG(Templates, Debug, "Attempting class template instantiation for: ", qualified_name);
					auto instantiation_result = try_instantiate_class_template(qualified_name, *template_args);
					// Update the type_name to use the fully instantiated name (with defaults filled in)
					if (instantiation_result.has_value() && instantiation_result->is<StructDeclarationNode>()) {
						const StructDeclarationNode& inst_struct = instantiation_result->as<StructDeclarationNode>();
						std::string_view instantiated_name = StringTable::getStringView(inst_struct.name());
						// Replace the base template name in namespaces with the instantiated name
						if (!namespaces.empty()) {
							namespaces.back() = StringType<32>(instantiated_name);
							FLASH_LOG(Templates, Trace, "Updated namespace to use instantiated name: ", instantiated_name);
						}
					}
				}

				// Fall through to handle as regular qualified identifier if not a variable template
			}

			// Check if this might be accessing a static member (e.g., MyClass::value)
			// Try this before checking qualified_symbol, as static member access might not be in symbol table
			std::string_view type_name = namespaces.empty() ? std::string_view() : std::string_view(namespaces.back());
			std::string_view member_name = final_identifier.value();

			// Try to resolve the type and trigger lazy static member instantiation if needed
			if (!type_name.empty()) {
				auto type_handle = StringTable::getOrInternStringHandle(type_name);
				auto type_it = getTypesByNameMap().find(type_handle);
				if (type_it != getTypesByNameMap().end()) {
					const TypeInfo* type_info = type_it->second;
					FLASH_LOG(Parser, Debug, "Found type '", type_name, "' with type=", (int)type_info->typeEnum(),
							  " type_index=", type_info->type_index_);

					// For type aliases, resolve to the actual type
					if (type_info->isStruct()) {
						const TypeInfo* actual_type = tryGetTypeInfo(type_info->type_index_);
						const StructTypeInfo* struct_info = actual_type ? actual_type->getStructInfo() : nullptr;
						if (struct_info) {
							StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);
							FLASH_LOG(Parser, Debug, "Triggering lazy instantiation for ",
									  StringTable::getStringView(struct_info->name), "::", member_name);
							// Trigger lazy static member instantiation if needed
							instantiateLazyStaticMember(struct_info->name, member_handle);
						}
					} else if (type_info->isStruct()) {
						// Direct struct type (not an alias)
						const StructTypeInfo* struct_info = type_info->getStructInfo();
						if (struct_info) {
							StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);
							FLASH_LOG(Parser, Debug, "Triggering lazy instantiation for ",
									  StringTable::getStringView(struct_info->name), "::", member_name);
							// Trigger lazy static member instantiation if needed
							instantiateLazyStaticMember(struct_info->name, member_handle);
						}
					}
				}
			}

			if (qualified_symbol.has_value()) {
				// Just a qualified identifier reference (e.g., Namespace::globalValue or Class::staticMember)
				NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces);
				QualifiedIdentifierNode qual_node(ns_handle, final_identifier);
				result = emplace_node<ExpressionNode>(qual_node);
				continue; // Check for more postfix operators
			} else {
				return ParseResult::error("Undefined qualified identifier", final_identifier);
			}
		}

		// Check for member access operator . or ->.
		// Pointer-to-member (.* / ->*) is handled by apply_pointer_to_member_operators
		// after unary/cast (C++ [expr.mptr.oper]), not as postfix.
		Token operator_start_token;	// Track the operator token for error reporting

		if (peek() == "."_tok || peek() == "->"_tok) {
			// Leave '.'/'->' + '*' for the pm-expression layer.
			if (peek_is_pointer_to_member_operator()) {
				break;
			}

			operator_start_token = peek_info();
			advance(); // consume '.' or '->'

			// Note: We don't transform ptr->member to (*ptr).member here anymore.
			// Instead, we pass the is_arrow flag to MemberAccessNode, and CodeGen will
			// handle operator-> overload resolution. For raw pointers, it will generate
			// the equivalent of (*ptr).member; for objects with operator->, it will call that.
		} else {
			if (!peek().is_eof()) {
				FLASH_LOG_FORMAT(Parser, Debug, "Postfix loop: breaking, peek token type={}, value='{}'",
								 static_cast<int>(peek_info().type()), peek_info().value());
			} else {
				FLASH_LOG(Parser, Debug, "Postfix loop: breaking, no more tokens");
			}
			break;  // No more postfix operators
		}

		ParseResult member_result = parse_member_postfix(result, operator_start_token);
		if (member_result.is_error()) {
			return member_result;
		}
		continue;  // Check for more postfix operators (e.g., obj.member1.member2)
	}

	// Check if we hit the iteration limit (indicates potential infinite loop)
	if (postfix_iteration >= MAX_POSTFIX_ITERATIONS) {
		FLASH_LOG_FORMAT(Parser, Error, "Hit MAX_POSTFIX_ITERATIONS limit ({}) - possible infinite loop in postfix operator parsing", MAX_POSTFIX_ITERATIONS);
		return ParseResult::error("Parser error: too many postfix operator iterations", current_token_);
	}

	if (result.has_value())
		return ParseResult::success(*result);

	// No result was produced - this should not happen in a well-formed expression
	return ParseResult();  // Return monostate instead of empty success
}
