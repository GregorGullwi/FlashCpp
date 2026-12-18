#include "Parser.h"
#include "IrGenerator.h"
#include "MigrationStats.h"
#include "AstTraversal.h"
#include "CallNodeHelpers.h"
#include "ConstExprEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "TemplatePackExpansion.h"
#include "CanonicalTypeAdapter.h"
#include "CanonicalIdentityCompare.h"
#include "FrontendContext.h"
#include "CanonicalShapeTelemetry.h"
#include "MemberFunctionLookupShared.h"
#include "FlatHashTable.h"
#include <span>
#include <unordered_map>
#include <unordered_set>
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "SemanticAnalysis.h"
#include "ParserTemplateClassShared.h"
#include "TemplateArgumentMaterialization.h"
#include "TypeTraitEvaluator.h"
#include "StringLiteralTokenUtils.h"

#include "LambdaHelpers.h"

namespace {
bool identifierRefersToActiveTemplateParam(
	StringHandle identifier,
	const TemplateParamNameVector& current_template_param_names) {
	return std::find(
		current_template_param_names.begin(),
		current_template_param_names.end(),
		identifier) != current_template_param_names.end();
}

bool expressionResultTypeIsNeverDependent(const ASTNode& node) {
	// C++20 [temp.dep.expr]: sizeof / alignof / noexcept / sizeof... result
	// types are non-dependent even when an operand is dependent.
	if (node.is<SizeofExprNode>() ||
		node.is<SizeofPackNode>() ||
		node.is<AlignofExprNode>() ||
		node.is<NoexceptExprNode>() ||
		node.is<OffsetofExprNode>()) {
		return true;
	}
	if (!node.is<ExpressionNode>()) {
		return false;
	}
	const ExpressionNode& expr = node.as<ExpressionNode>();
	return std::holds_alternative<SizeofExprNode>(expr) ||
		   std::holds_alternative<SizeofPackNode>(expr) ||
		   std::holds_alternative<AlignofExprNode>(expr) ||
		   std::holds_alternative<NoexceptExprNode>(expr) ||
		   std::holds_alternative<OffsetofExprNode>(expr);
}

bool memberTypeIsDependent(
	TypeIndex owner_type_index,
	StringHandle member_name) {
	if (!owner_type_index.is_valid() || !member_name.isValid()) {
		return true;
	}
	auto member_result =
		FlashCpp::gLazyMemberResolver.resolve(owner_type_index, member_name);
	if (!member_result || member_result.member == nullptr) {
		// Unknown / dependent member lookup remains type-dependent.
		return true;
	}
	if (typeIndexContainsDependentPlaceholder(member_result.member->type_index)) {
		return true;
	}
	TypeSpecifierNode member_type = typeSpecifierFromStructMemberProjection(*member_result.member);
	return typeSpecStillUsesDependentPlaceholder(member_type);
}
}

static TypeSpecifierNode buildMemberFunctionAddressType(const FunctionDeclarationNode& function) {
	return function.is_static()
		? FlashCpp::ParserFunctionTypeHelpers::buildFunctionPointerTypeFromFunctionDeclaration(function)
		: FlashCpp::ParserFunctionTypeHelpers::buildMemberFunctionPointerTypeFromFunctionDeclaration(function);
}

bool Parser::currentImplicitObjectTypeIsDependent() const {
	if (member_function_context_stack_.empty() ||
		!member_function_context_stack_.back().has_implicit_this) {
		return false;
	}

	const MemberFunctionContext& member_context = member_function_context_stack_.back();
	if (!member_context.has_implicit_this) {
		return false;
	}

	if (parsing_template_class_) {
		for (StringHandle param_name : currentTemplateParamNames()) {
			const bool has_substitution = std::find_if(
				template_param_substitutions_.begin(),
				template_param_substitutions_.end(),
				[param_name](const TemplateParamSubstitution& substitution) {
					return substitution.param_name == param_name;
				}) != template_param_substitutions_.end();
			if (!has_substitution) {
				return true;
			}
		}
	}

	if (typeIndexContainsDependentPlaceholder(member_context.struct_type_index)) {
		return true;
	}

	const TypeInfo* type_info = tryGetTypeInfo(member_context.struct_type_index);
	return type_info != nullptr && type_info->isDependentPlaceholder();
}

std::optional<TypeSpecifierNode> Parser::lookupSubstitutedLocalBindingType(
	StringHandle name) const {
	if (active_template_body_substitution_ == nullptr || !name.isValid()) {
		return std::nullopt;
	}

	const auto& bindings = active_template_body_substitution_->local_bindings;
	for (size_t i = bindings.size(); i > 0; --i) {
		const SubstitutedLocalBinding& binding = bindings[i - 1];
		if (binding.name == name && binding.declaration != nullptr) {
			return binding.declaration->type_specifier_node();
		}
	}
	return std::nullopt;
}

const TypeInfo* Parser::lookupSubstitutedTypeParameter(StringHandle name) const {
	if (!name.isValid()) {
		return nullptr;
	}
	for (const auto& subst : template_param_substitutions_) {
		if (!subst.is_type_param || subst.param_name != name) {
			continue;
		}
		if (subst.substituted_type.is_dependent) {
			return nullptr;
		}
		TypeIndex substituted_index = subst.substituted_type.type_index;
		if (!substituted_index.is_valid()) {
			return nullptr;
		}
		const TypeInfo* substituted_info = tryGetTypeInfo(substituted_index);
		if (substituted_info != nullptr && substituted_info->isTypeAlias()) {
			ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(substituted_index);
			if (resolved_alias.terminal_type_info != nullptr) {
				return resolved_alias.terminal_type_info;
			}
			if (resolved_alias.type_index.is_valid()) {
				if (const TypeInfo* resolved_info = tryGetTypeInfo(resolved_alias.type_index)) {
					return resolved_info;
				}
			}
		}
		return substituted_info;
	}
	return nullptr;
}

bool Parser::isTypeDependentExpression(const ASTNode& expr) {
	// C++20 [temp.dep.expr]-oriented classification for placeholder deduction.
	return AstTraversal::visitASTWithDecisions(expr, [&](const ASTNode& current) {
		if (expressionResultTypeIsNeverDependent(current)) {
			return AstTraversal::VisitDecision::SkipChildren;
		}

		if (current.is<TemplateParameterReferenceNode>()) {
			return AstTraversal::VisitDecision::Stop;
		}

		if (current.is<TypeSpecifierNode>()) {
			const TypeSpecifierNode& type_spec = current.as<TypeSpecifierNode>();
			if (identifierRefersToActiveTemplateParam(
					type_spec.token().handle(),
					currentTemplateParamNames()) ||
				typeSpecStillUsesDependentPlaceholder(type_spec)) {
				return AstTraversal::VisitDecision::Stop;
			}
			const TemplateTypeArg type_arg(type_spec);
			if (type_arg.is_dependent || type_arg.dependent_name.isValid()) {
				return AstTraversal::VisitDecision::Stop;
			}
			return AstTraversal::VisitDecision::Continue;
		}

		if (current.is<QualifiedIdentifierNode>()) {
			const QualifiedIdentifierNode& qualified_identifier =
				current.as<QualifiedIdentifierNode>();
			const std::string_view namespace_name =
				gNamespaceRegistry.getQualifiedName(qualified_identifier.namespace_handle());
			if (!namespace_name.empty()) {
				auto type_it = getTypesByNameMap().find(
					StringTable::getOrInternStringHandle(namespace_name));
				if (type_it != getTypesByNameMap().end() &&
					type_it->second != nullptr &&
					(type_it->second->isDependentPlaceholder() ||
					 type_it->second->is_incomplete_instantiation_)) {
					return AstTraversal::VisitDecision::Stop;
				}
			}
			return AstTraversal::VisitDecision::Continue;
		}

		if (current.is<MemberAccessNode>()) {
			const MemberAccessNode& member_access = current.as<MemberAccessNode>();
			std::optional<TypeSpecifierNode> object_type;
			const ASTNode& object_node = member_access.object();
			if (object_node.is<ExpressionNode>()) {
				const ExpressionNode& object_expr = object_node.as<ExpressionNode>();
				if (std::holds_alternative<IdentifierNode>(object_expr)) {
					const IdentifierNode& object_ident =
						std::get<IdentifierNode>(object_expr);
					if (object_ident.name() == "this"sv &&
						!member_function_context_stack_.empty() &&
						member_function_context_stack_.back().has_implicit_this) {
						const MemberFunctionContext& member_ctx =
							member_function_context_stack_.back();
						if (const TypeInfo* type_info =
								tryGetTypeInfo(member_ctx.struct_type_index)) {
							object_type = TypeSpecifierNode(
								type_info->type_index_.withCategory(TypeCategory::Struct),
								type_info->sizeInBits(),
								Token{},
								currentMemberFunctionThisCv(),
								ReferenceQualifier::None);
						}
					}
				}
			} else if (object_node.is<IdentifierNode>()) {
				const IdentifierNode& object_ident = object_node.as<IdentifierNode>();
				if (object_ident.name() == "this"sv &&
					!member_function_context_stack_.empty() &&
					member_function_context_stack_.back().has_implicit_this) {
					const MemberFunctionContext& member_ctx =
						member_function_context_stack_.back();
					if (const TypeInfo* type_info =
							tryGetTypeInfo(member_ctx.struct_type_index)) {
						object_type = TypeSpecifierNode(
							type_info->type_index_.withCategory(TypeCategory::Struct),
							type_info->sizeInBits(),
							Token{},
							currentMemberFunctionThisCv(),
							ReferenceQualifier::None);
					}
				}
			}
			if (!object_type.has_value()) {
				object_type = get_expression_type(object_node);
			}
			if (!object_type.has_value()) {
				return AstTraversal::VisitDecision::Stop;
			}
			if (!is_struct_type(object_type->category()) ||
				!object_type->type_index().is_valid()) {
				return AstTraversal::VisitDecision::Stop;
			}
			if (memberTypeIsDependent(
					object_type->type_index(),
					StringTable::getOrInternStringHandle(member_access.member_name()))) {
				return AstTraversal::VisitDecision::Stop;
			}
			// Member type is non-dependent; do not treat `this` dependence alone
			// as making the access type-dependent ([temp.dep.expr]).
			return AstTraversal::VisitDecision::SkipChildren;
		}

		if (current.is<CallExprNode>()) {
			const CallExprNode& call = current.as<CallExprNode>();
			if (call.has_dependent_qualified_lookup_record() ||
				call.has_dependent_unqualified_lookup_record()) {
				return AstTraversal::VisitDecision::Stop;
			}
			if (call.has_parser_return_type_hint() &&
				typeSpecStillUsesDependentPlaceholder(
					call.parser_return_type_hint().value())) {
				return AstTraversal::VisitDecision::Stop;
			}
			if (call.has_qualified_name()) {
				std::string_view qualified_name = call.qualified_name();
				const size_t scope_pos = qualified_name.find("::");
				std::string_view owner_name = scope_pos == std::string_view::npos
					? qualified_name
					: qualified_name.substr(0, scope_pos);
				if (identifierRefersToActiveTemplateParam(
						StringTable::getOrInternStringHandle(owner_name),
						currentTemplateParamNames())) {
					return AstTraversal::VisitDecision::Stop;
				}
			}
		}

		if (current.is<IdentifierNode>()) {
			const IdentifierNode& identifier = current.as<IdentifierNode>();
			if (identifier.name() == "this"sv) {
				return currentImplicitObjectTypeIsDependent()
					? AstTraversal::VisitDecision::Stop
					: AstTraversal::VisitDecision::Continue;
			}

			if (identifierRefersToActiveTemplateParam(
					identifier.nameHandle(),
					currentTemplateParamNames())) {
				return AstTraversal::VisitDecision::Stop;
			}

			if (auto substituted_local =
					lookupSubstitutedLocalBindingType(identifier.nameHandle())) {
				return typeSpecStillUsesDependentPlaceholder(*substituted_local)
					? AstTraversal::VisitDecision::Stop
					: AstTraversal::VisitDecision::Continue;
			}

			if (identifier.binding() == IdentifierBinding::NonStaticMember) {
				TypeIndex owner_type_index{};
				if (!member_function_context_stack_.empty()) {
					owner_type_index =
						member_function_context_stack_.back().struct_type_index;
				} else if (active_template_body_substitution_ != nullptr) {
					owner_type_index =
						active_template_body_substitution_->owner_type_index;
				}
				if (memberTypeIsDependent(owner_type_index, identifier.nameHandle())) {
					return AstTraversal::VisitDecision::Stop;
				}
				return AstTraversal::VisitDecision::Continue;
			}

			auto symbol = lookup_symbol(identifier.nameHandle());
			if (symbol.has_value()) {
				const DeclarationNode* declaration = get_decl_from_symbol(*symbol);
				if (declaration != nullptr &&
					typeSpecStillUsesDependentPlaceholder(
						declaration->type_specifier_node())) {
					return AstTraversal::VisitDecision::Stop;
				}
			}
		}

		return AstTraversal::VisitDecision::Continue;
	});
}

bool Parser::expressionTypeDeductionIsStillDependent(const ASTNode& expr) {
	return isTypeDependentExpression(expr);
}

ParseResult Parser::parseResolvedClassConstruction(const Token& type_token, TypeIndex type_index, SizeInBits type_size) {
	const bool is_brace = peek() == "{"_tok;
	if (!is_brace && peek() != "("_tok) {
		return ParseResult::error("Expected '(' or '{' for class construction", peek_info());
	}
	if (is_brace) {
		TypeSpecifierNode type_spec(type_index, type_size, type_token, CVQualifier::None, ReferenceQualifier::None);
		ParseResult init_result = parse_brace_initializer(type_spec);
		if (init_result.is_error()) {
			return init_result;
		}
		if (init_result.node().has_value() && init_result.node()->is<InitializerListNode>()) {
			const InitializerListNode& initializer = init_result.node()->as<InitializerListNode>();
			const StructTypeInfo* struct_info = tryGetStructTypeInfo(type_index);
			if (typeSpecStillUsesDependentPlaceholder(type_spec) ||
				(is_struct_type(type_spec.category()) && (struct_info == nullptr || struct_info->isAggregate()))) {
				ASTNode construction = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec, *init_result.node(), type_token));
				return ParseResult::success(construction);
			}

			ChunkedVector<ASTNode> arguments;
			for (const ASTNode& argument : initializer.initializers()) {
				arguments.push_back(argument);
			}
			ASTNode construction = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec, std::move(arguments), type_token));
			return ParseResult::success(construction);
		}
		return init_result;
	}

	advance();
	ChunkedVector<ASTNode> args;
	const std::string_view closing = is_brace ? "}" : ")";
	while (!current_token_.kind().is_eof() && current_token_.value() != closing) {
		ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return arg_result;
		}
		if (auto arg = arg_result.node()) {
			args.push_back(*arg);
		}
		if (current_token_.value() == ",") {
			advance();
		} else if (current_token_.kind().is_eof() || current_token_.value() != closing) {
			return ParseResult::error(
				is_brace ? "Expected ',' or '}' in brace initializer" : "Expected ',' or ')' in constructor arguments",
				current_token_);
		}
	}
	if (!(is_brace ? consume("}"_tok) : consume(")"_tok))) {
		return ParseResult::error(
			is_brace ? "Expected '}' after brace initializer" : "Expected ')' after constructor arguments",
			current_token_);
	}
	auto type_spec_node = emplace_node<TypeSpecifierNode>(type_index, type_size, type_token, CVQualifier::None, ReferenceQualifier::None);
	ASTNode construction = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), type_token));
	return ParseResult::success(construction);
}

// Resolve the specialization before parsing its typed initializer.
ParseResult Parser::parse_template_brace_initialization(
	std::span<const TemplateTypeArg> template_args, std::string_view template_name, const Token& identifier_token) {
	AliasTemplateMaterializationResult materialized_type = materializeTemplateTypeForConstruction(template_name, template_args);
	if (materialized_type.instantiated_name.empty() || materialized_type.resolved_type_info == nullptr) {
		return ParseResult::error("Template instantiation failed or type not found", identifier_token);
	}
	Token type_token(Token::Type::Identifier, materialized_type.instantiated_name, identifier_token.line(), identifier_token.column(),
		identifier_token.file_index());
	ASTNode type_node = makeFunctionalCastTypeSpecifierNode(*materialized_type.resolved_type_info, type_token);
	const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();
	return parseResolvedClassConstruction(type_token, type_spec.type_index(), SizeInBits{type_spec.size_in_bits()});
}

// Helper: Parse qualified identifier path after template arguments (Template<T>::member)
// Assumes we're positioned right after template arguments and next token is ::
// Returns a QualifiedIdentifierNode wrapped in ExpressionNode if successful
ParseResult Parser::parse_qualified_identifier_after_template(const Token& template_base_token, bool* had_template_keyword) {
	std::vector<StringType<32>> namespaces;
	Token final_identifier = template_base_token;  // Start with the template name
	bool encountered_template_keyword = false;

	// Collect the qualified path after ::
	while (peek() == "::"_tok) {
		// Current identifier becomes a namespace part
		namespaces.emplace_back(StringType<32>(final_identifier.value()));
		advance(); // consume ::

		// Handle optional 'template' keyword in dependent contexts
		// e.g., typename Base<T>::template member<U>
		if (peek() == "template"_tok) {
			advance(); // consume 'template'
			encountered_template_keyword = true;	 // Track that we saw 'template' keyword
		}

		// Get next identifier
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected identifier after '::'", peek_info());
		}
		final_identifier = peek_info();
		advance(); // consume the identifier
	}

	// Report whether we encountered a 'template' keyword
	if (had_template_keyword) {
		*had_template_keyword = encountered_template_keyword;
	}

	// Create a QualifiedIdentifierNode wrapped in ExpressionNode
	NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces);
	auto result = emplace_node<ExpressionNode>(QualifiedIdentifierNode(ns_handle, final_identifier));
	return ParseResult::success(result);
}

std::optional<ParseResult> Parser::materializeQualifiedTemplateStaticFunctionDesignator(
	const TypeInfo* owner_type_info,
	const StructDeclarationNode* owner_struct_node,
	const Token& member_token) {
	if (!isHardUseLikeInstantiationMode() || owner_type_info == nullptr || !owner_type_info->isTemplateInstantiation()) {
		return std::nullopt;
	}
	const StringHandle owner_name = owner_type_info->name();
	bool found_static_function = false;
	auto materialize_candidate = [&](const FunctionDeclarationNode* function_decl) -> std::optional<ParseResult> {
		if (function_decl == nullptr || function_decl->decl_node().identifier_token().handle() != member_token.handle() || !function_decl->is_static()) {
			return std::nullopt;
		}
		found_static_function = true;
		if (!function_decl->lazy_member_registry_key().isValid()) {
			return std::nullopt;
		}
		const LazyMemberKey member_key = LazyMemberKey::exact(owner_name, *function_decl);
		if (!LazyMemberInstantiationRegistry::getInstance().needsInstantiation(member_key)) {
			return std::nullopt;
		}
		auto instantiated_function = instantiateLazyMemberIfNeeded(member_key);
		if (!instantiated_function.has_value() || !instantiated_function->is<FunctionDeclarationNode>()) {
			return ParseResult::error("Failed to materialize lazy member function '" + std::string(member_token.value()) + "'", member_token);
		}
		return std::nullopt;
	};
	if (owner_struct_node != nullptr) {
		for (const StructMemberFunctionDecl& member_function : owner_struct_node->member_functions()) {
			if (auto materialization_error = materialize_candidate(get_function_decl_node(member_function.function_declaration));
				materialization_error.has_value()) {
				return *materialization_error;
			}
		}
	}
	if (const StructTypeInfo* owner_struct_info = owner_type_info->getStructInfo(); owner_struct_info != nullptr) {
		for (const StructMemberFunction& member_function : owner_struct_info->member_functions) {
			if (auto materialization_error = materialize_candidate(get_function_decl_node(member_function.function_decl));
				materialization_error.has_value()) {
				return *materialization_error;
			}
		}
	}
	if (found_static_function && owner_struct_node != nullptr && !owner_struct_node->is_shape_only()) {
		registerAndNormalizeLateMaterializedTopLevelNode(ASTNode(owner_struct_node));
	}
	return std::nullopt;
}

std::optional<ParseResult> Parser::try_parse_instantiated_owner_member_variable_template(
	std::string_view instantiated_owner_name,
	std::string_view member_name,
	const Token& member_token,
	std::optional<TemplateArgumentVector> pre_parsed_member_template_args) {
	std::optional<TemplateArgumentVector> member_template_args =
		std::move(pre_parsed_member_template_args);
	if (!member_template_args.has_value()) {
		if (peek() != "<"_tok && current_token_.value() != "<") {
			return std::nullopt;
		}
	}

	auto parent_type_it = getTypesByNameMap().find(
		StringTable::getOrInternStringHandle(instantiated_owner_name));
	StringHandle pattern_var_name;
	if (parent_type_it != getTypesByNameMap().end() &&
		parent_type_it->second != nullptr &&
		parent_type_it->second->isTemplateInstantiation()) {
		pattern_var_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(parent_type_it->second->baseTemplateName())
				.append("::")
				.append(member_name)
				.commit());
	}
	StringHandle hashed_var_name = StringTable::getOrInternStringHandle(
		StringBuilder()
			.append(instantiated_owner_name)
			.append("::")
			.append(member_name)
			.commit());

	std::optional<ASTNode> identity_var_template =
		findVariableTemplateBySpelling(StringTable::getStringView(hashed_var_name));
	if (!identity_var_template.has_value() && pattern_var_name.isValid()) {
		identity_var_template = findVariableTemplateBySpelling(
			StringTable::getStringView(pattern_var_name));
	}
	if (!identity_var_template.has_value() ||
		!identity_var_template->is<TemplateVariableDeclarationNode>()) {
		return std::nullopt;
	}

	StringHandle instantiate_name =
		pattern_var_name.isValid() ? pattern_var_name : hashed_var_name;
	// Call only after try_parse_member_template_function_call returned nullopt.
	// That helper restores tentatively-parsed `<args>` when the form is not a
	// call; pre-parsed args are already consumed and arrive via the optional.
	if (!member_template_args.has_value()) {
		member_template_args = parse_explicit_template_arguments();
	}
	if (!member_template_args.has_value() || member_template_args->empty()) {
		return std::nullopt;
	}

	if (parent_type_it != getTypesByNameMap().end() &&
		parent_type_it->second != nullptr) {
		if (std::optional<OuterTemplateBinding> outer_binding =
				buildOuterBindingForOwner(
					StringTable::getOrInternStringHandle(instantiated_owner_name));
			outer_binding.has_value() && !outer_binding->params.empty()) {
			gTemplateRegistry.registerOuterTemplateBinding(
				instantiate_name,
				std::move(*outer_binding));
		}
	}

	auto instantiated_var = try_instantiate_variable_template(
		StringTable::getStringView(instantiate_name),
		*member_template_args,
		nullptr);
	if (!instantiated_var.has_value()) {
		return std::nullopt;
	}

	std::string_view inst_name;
	if (instantiated_var->is<VariableDeclarationNode>()) {
		inst_name = instantiated_var->as<VariableDeclarationNode>()
						.declaration()
						.identifier_token()
						.value();
	} else if (instantiated_var->is<DeclarationNode>()) {
		inst_name = instantiated_var->as<DeclarationNode>()
						.identifier_token()
						.value();
	}
	if (inst_name.empty()) {
		return std::nullopt;
	}

	Token inst_token(
		Token::Type::Identifier,
		inst_name,
		member_token.line(),
		member_token.column(),
		member_token.file_index());
	return ParseResult::success(
		emplace_node<ExpressionNode>(IdentifierNode(inst_token)));
}

// Helper to parse member template function calls: Template<T>::member<U>()
// This consolidates the logic for parsing member template arguments and function calls
// that appears in multiple places when handling qualified identifiers after template instantiation.
std::optional<ParseResult> Parser::try_parse_member_template_function_call(
	std::string_view instantiated_class_name,
	std::string_view member_name,
	const Token& member_token,
	std::optional<TemplateArgumentVector> pre_parsed_member_template_args,
	std::vector<ASTNode> pre_parsed_member_template_arg_nodes) {

	FLASH_LOG(Templates, Debug, "try_parse_member_template_function_call called for: ", instantiated_class_name, "::", member_name);

	// Check for member template arguments: Template<T>::member<U>
	std::optional<TemplateArgumentVector> member_template_args =
		std::move(pre_parsed_member_template_args);
	std::vector<ASTNode> member_template_arg_nodes =
		std::move(pre_parsed_member_template_arg_nodes);
	SaveHandle member_template_args_start = 0;
	bool parsed_member_template_args = member_template_args.has_value();
	bool tentatively_parsed_member_template_args = false;
	if (!parsed_member_template_args &&
		(peek() == "<"_tok || current_token_.value() == "<")) {
		// Parse tentatively and only keep the parse if this is a call form.
		member_template_args_start = save_token_position();
		last_failed_template_arg_parse_handle_ = SIZE_MAX;
		member_template_args =
			parse_explicit_template_arguments(&member_template_arg_nodes);
		if (member_template_args.has_value()) {
			parsed_member_template_args = true;
			tentatively_parsed_member_template_args = true;
		} else {
			restore_token_position(member_template_args_start);
		}
	}

	// Check for function call: Template<T>::member() or Template<T>::member<U>()
	if (peek() != "("_tok && current_token_.value() != "(") {
		if (tentatively_parsed_member_template_args) {
			restore_token_position(member_template_args_start);
		}
		return std::nullopt;	 // Not a function call
	}

	advance(); // consume '('

	// Parse function arguments
	ChunkedVector<ASTNode> args;
	while (!peek().is_eof() && peek() != ")"_tok) {
		ParseResult argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (argResult.is_error()) {
			return argResult;
		}

		if (argResult.node().has_value()) {
			// Check for pack expansion (...) after the argument
			if (peek() == "..."_tok) {
				Token ellipsis_token = peek_info();
				advance(); // consume '...'
				if (!expressionReferencesKnownEmptyFunctionParameterPack(
						*argResult.node())) {
					auto pack_expr = emplace_node<ExpressionNode>(
						PackExpansionExprNode(*argResult.node(), ellipsis_token));
					args.push_back(pack_expr);
				}
			} else {
				args.push_back(*argResult.node());
			}
		}

		// Check for comma between arguments
		if (peek() == ","_tok) {
			advance(); // consume ','
		} else if (!peek().is_eof() && peek() != ")"_tok) {
			return ParseResult::error("Expected ',' or ')' in function arguments", peek_info());
		}
	}

	// Expect closing parenthesis
	if (!consume(")"_tok)) {
		return ParseResult::error("Expected ')' after function arguments", current_token_);
	}

	// Try to instantiate the member template function.
	// Three sub-cases:
	// 1. Explicit template args (e.g. Type::member<U>(args)) — use explicit instantiation.
	// 2. No call args and no explicit args — try zero-arg explicit instantiation.
	// 3. Call args but no explicit args (e.g. Type::member(args)) — deduce from args.
	//    This covers static member function templates like `S<T1,T2>::f(a, b)` where
	//    `try_parse_member_template_function_call` is the only path that reaches
	//    these qualified static member template calls, so this path still has to
	//    collect call-arg types before delegating to the shared helper below.
	std::vector<TypeSpecifierNode> deduced_arg_types;
	deduced_arg_types.reserve(args.size());
	bool has_dependent_call_arg = false;
	for (const auto& arg : args) {
		auto type_opt = get_expression_type(arg);
		if (!type_opt.has_value()) {
			if (!currentTemplateParamNames().empty()) {
				has_dependent_call_arg = true;
				continue;
			}
			throw InternalError("Could not determine type of call argument during qualified static member template deduction");
		}
		deduced_arg_types.push_back(*type_opt);
	}
	has_dependent_call_arg =
		deduced_arg_types.size() != args.size() ||
		ParserExpressionDependency::argsHaveDeferredTemplateDependency(
			args,
			currentTemplateParamNames()) ||
		ParserExpressionDependency::argTypesAreDeferredTemplateDependent(
			deduced_arg_types,
			currentTemplateParamNames());
	AliasTemplateMaterializationResult canonical_owner =
		resolveCanonicalInstantiatedOwnerForLookup(instantiated_class_name);
	if (!canonical_owner.instantiated_name.empty()) {
		instantiated_class_name = canonical_owner.instantiated_name;
	}
	const bool has_dependent_template_args =
		member_template_args.has_value() &&
		std::any_of(
			member_template_args->begin(),
			member_template_args->end(),
			[](const TemplateTypeArg& arg) {
				return arg.is_dependent;
			});
	const bool has_deferred_template_call_args =
		has_dependent_call_arg || has_dependent_template_args;
	std::optional<ASTNode> instantiated_func = tryInstantiateMemberFunctionTemplateCall(instantiated_class_name, member_name, member_template_args,
		deduced_arg_types, !args.empty(), has_dependent_call_arg, std::nullopt, nullptr);

	// Trigger lazy member function instantiation if needed
	if (!instantiated_func.has_value() &&
		isHardUseLikeInstantiationMode()) {
		FLASH_LOG(Templates, Trace, "Checking lazy instantiation for: ", instantiated_class_name, "::", member_name);
		instantiated_func =
			instantiateLazyMemberForCanonicalOwner(
				instantiated_class_name,
				member_name,
				std::span<const TemplateTypeArg>{});
	}
	const std::string_view qualified_name =
		StringBuilder()
			.append(instantiated_class_name)
			.append("::")
			.append(member_name)
			.commit();
	const StringHandle owner_name_handle =
		StringTable::getOrInternStringHandle(instantiated_class_name);
	const StringHandle member_name_handle =
		StringTable::getOrInternStringHandle(member_name);
	const bool can_use_nontemplate_owner_lookup =
		!parsed_member_template_args;
	const bool have_complete_call_arg_types =
		!has_dependent_call_arg &&
		deduced_arg_types.size() == args.size();
	DefinitionPreferredMemberOverloadSet static_member_overloads;
	bool has_template_member_candidates = false;
	auto collectOwnerStaticMemberOverloads = [&]() {
		if (!can_use_nontemplate_owner_lookup) {
			return;
		}
		const TypeInfo* owner_lookup_type_info =
			canonical_owner.resolved_type_info;
		if (owner_lookup_type_info == nullptr) {
			auto type_it = getTypesByNameMap().find(owner_name_handle);
			if (type_it != getTypesByNameMap().end()) {
				owner_lookup_type_info = type_it->second;
			}
		}
		if (owner_lookup_type_info == nullptr) {
			return;
		}
		instantiateLazyClassToPhase(
			owner_lookup_type_info->name(),
			ClassInstantiationPhase::Full);
		const StructTypeInfo* struct_info =
			owner_lookup_type_info->getStructInfo();
		if (struct_info == nullptr) {
			struct_info = tryGetStructTypeInfo(
				owner_lookup_type_info->registeredTypeIndex());
		}
		if (struct_info == nullptr) {
			return;
		}
		static_member_overloads =
			collectVisibleMemberFunctionOverloadNodes(
				struct_info,
				member_name_handle,
				true,
				[](const StructMemberFunction& member_func,
				   const FunctionDeclarationNode& candidate) {
					return !member_func.is_constructor &&
						!member_func.is_destructor &&
						candidate.is_static();
				});
	};
	auto resolveStaticOwnerMemberOverload =
		[&](std::span<const ASTNode> overloads) -> const FunctionDeclarationNode* {
		if (!have_complete_call_arg_types || overloads.empty()) {
			return nullptr;
		}
		const OverloadResolutionResult overload_result =
			resolve_overload_with_argument_nodes_using_conversion(
				overloads,
				deduced_arg_types,
				args,
				[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
					return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
				});
		if (overload_result.has_match &&
			!overload_result.is_ambiguous &&
			overload_result.selected_overload != nullptr) {
			return get_function_decl_node(*overload_result.selected_overload);
		}
		return nullptr;
	};
	collectOwnerStaticMemberOverloads();

	// If we successfully instantiated the function, use its declaration
	const FunctionDeclarationNode* resolved_function = nullptr;
	const FunctionDeclarationNode* parser_hint_function = nullptr;
	if (instantiated_func.has_value() && instantiated_func->is<FunctionDeclarationNode>()) {
		resolved_function = &instantiated_func->as<FunctionDeclarationNode>();
		parser_hint_function = resolved_function;
	} else {
		// For non-template member functions (e.g. Template<T>::allocate()),
		// prefer real static-member overload selection on the instantiated owner.
		if (const FunctionDeclarationNode* definition_match =
				resolveStaticOwnerMemberOverload(
					std::span<const ASTNode>(
						static_member_overloads.definition_preferred.data(),
						static_member_overloads.definition_preferred.size()));
			definition_match != nullptr) {
			resolved_function = definition_match;
		} else if (const FunctionDeclarationNode* resolved_match =
				resolveStaticOwnerMemberOverload(
					std::span<const ASTNode>(
						static_member_overloads.all.data(),
						static_member_overloads.all.size()));
			resolved_match != nullptr) {
			resolved_function = resolved_match;
		}

		if (resolved_function == nullptr) {
			parser_hint_function =
				this->trySelectUnambiguousParserReturnTypeHint(
					std::span<const ASTNode>(
						static_member_overloads.definition_preferred.data(),
						static_member_overloads.definition_preferred.size()));
			if (parser_hint_function == nullptr) {
				parser_hint_function =
					this->trySelectUnambiguousParserReturnTypeHint(
						std::span<const ASTNode>(
							static_member_overloads.all.data(),
							static_member_overloads.all.size()));
			}
		}
		if (parser_hint_function == nullptr &&
			member_template_args.has_value()) {
			if (const std::vector<ASTNode>* template_overloads =
					gTemplateRegistry.lookupAllTemplates(qualified_name);
				template_overloads != nullptr &&
				!template_overloads->empty()) {
				has_template_member_candidates = true;
				parser_hint_function =
					this->trySelectUnambiguousParserReturnTypeHint(
						std::span<const ASTNode>(
							template_overloads->data(),
							template_overloads->size()));
			}
		}
	}
	if (resolved_function != nullptr &&
		!resolved_function->get_definition().has_value()) {
		if (const FunctionDeclarationNode* definition_match =
				resolveStaticOwnerMemberOverload(
					std::span<const ASTNode>(
						static_member_overloads.definition_preferred.data(),
						static_member_overloads.definition_preferred.size()));
			definition_match != nullptr) {
			resolved_function = definition_match;
			parser_hint_function = resolved_function;
		} else if (parser_hint_function == nullptr) {
			parser_hint_function =
				this->trySelectUnambiguousParserReturnTypeHint(
					std::span<const ASTNode>(
						static_member_overloads.definition_preferred.data(),
						static_member_overloads.definition_preferred.size()));
		}
	}
	const TypeInfo* owner_type_info = canonical_owner.resolved_type_info;
	if (owner_type_info == nullptr) {
		auto owner_type_it = getTypesByNameMap().find(owner_name_handle);
		owner_type_info =
			owner_type_it != getTypesByNameMap().end()
			? owner_type_it->second
			: nullptr;
	}
	const bool owner_is_dependent_instantiation =
		owner_type_info != nullptr &&
		owner_type_info->isTemplateInstantiation() &&
		std::any_of(
			owner_type_info->templateArgs().begin(),
			owner_type_info->templateArgs().end(),
			[](const TypeInfo::TemplateArgInfo& arg_info) {
				return templateArgInfoContainsDependentPlaceholder(arg_info);
			});
	const bool owner_is_current_instantiation_context =
		this->resolveQualifiedOwnerForLookup(instantiated_class_name)
			.resolved_from_current_context;
	if (resolved_function == nullptr &&
		static_member_overloads.all.empty() &&
		!has_template_member_candidates &&
		!has_deferred_template_call_args &&
		!owner_is_dependent_instantiation &&
		!owner_is_current_instantiation_context) {
		return ParseResult::error(
			std::string(
				StringBuilder()
					.append("No matching function for call to '")
					.append(qualified_name)
					.append("'")
					.commit()),
			member_token);
	}

	std::optional<ExpressionNode> call_expr;
	if (resolved_function != nullptr) {
		call_expr = makeResolvedCallExpr(
			*resolved_function,
			std::move(args),
			member_token);
	} else {
		auto placeholder_type = emplace_node<TypeSpecifierNode>(
			TypeCategory::Int,
			TypeQualifier::None,
			32,
			member_token,
			CVQualifier::None);
		auto placeholder_decl = emplace_node<DeclarationNode>(
			placeholder_type.as<TypeSpecifierNode>(),
			member_token);
		call_expr = makeDeferredOrdinaryDirectCallExpr(
			placeholder_decl,
			std::move(args),
			member_token);
	}
	auto result = emplace_node<ExpressionNode>(std::move(*call_expr));
	setCallQualifiedName(result.as<ExpressionNode>(), qualified_name);
	if (!member_template_arg_nodes.empty()) {
		setCallTemplateArguments(
			result.as<ExpressionNode>(),
			std::move(member_template_arg_nodes));
	}
	if (resolved_function == nullptr) {
		const bool preserve_qualified_owner_for_deferred_call =
			owner_type_info != nullptr &&
			(owner_is_dependent_instantiation ||
			 has_deferred_template_call_args);
		if (preserve_qualified_owner_for_deferred_call) {
			TypeInfo::DependentQualifiedNameRecord dependent_record;
			dependent_record.owner_kind = owner_type_info->isTemplateInstantiation()
				? TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation
				: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization;
			dependent_record.owner_name = owner_name_handle;
			dependent_record.owner_type =
				owner_type_info->registeredTypeIndex();
			dependent_record.owner_template_arguments =
				TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(owner_type_info->templateArgs());
			TypeInfo::DependentQualifiedNameRecord::Member member_record;
			member_record.name = member_name_handle;
			if (member_template_args.has_value()) {
				member_record.template_arguments =
					TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(toTemplateArgInfoList(*member_template_args));
				member_record.has_template_arguments = true;
			}
			dependent_record.member_chain.push_back(std::move(member_record));
			setCallDependentQualifiedLookupRecord(
				result.as<ExpressionNode>(),
				dependent_record);
		}
	}

	if (resolved_function != nullptr && resolved_function->has_mangled_name()) {
		setCallMangledName(
			result.as<ExpressionNode>(),
			resolved_function->mangled_name());
	}
	if (resolved_function != nullptr) {
		if (std::optional<FunctionCallDefinitionLookupRecord> record =
				tryBuildFunctionCallDefinitionLookupRecord(
					current_template_definition_lookup_context_,
					member_token,
					deduced_arg_types,
					has_deferred_template_call_args,
					*resolved_function,
					true,
					false);
			record.has_value()) {
			setCallDefinitionLookupRecord(result.as<ExpressionNode>(), *record);
		}
	} else if (parser_hint_function != nullptr) {
		setCallParserReturnTypeHint(
			result.as<ExpressionNode>(),
			parser_hint_function->decl_node().type_specifier_node());
	}

	return ParseResult::success(result);
}

std::string Parser::buildPrettyFunctionSignature(const FunctionDeclarationNode& func_node) const {
	StringBuilder result;

	// Get return type from the function's declaration node
	const DeclarationNode& decl = func_node.decl_node();
	const TypeSpecifierNode& ret_type = decl.type_specifier_node();
	result.append(ret_type.getReadableString()).append(" ");

	// Add namespace prefix if we're in a namespace
	NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
	std::string_view qualified_namespace = gNamespaceRegistry.getQualifiedName(current_handle);
	if (!qualified_namespace.empty()) {
		result.append(qualified_namespace).append("::");
	}

	// Add class/struct prefix if this is a member function
	if (func_node.is_member_function()) {
		result.append(func_node.parent_struct_name()).append("::");
	}

	// Add function name
	result.append(decl.identifier_token().value());

	// Add parameters
	result.append("(");
	const auto& params = func_node.parameter_nodes();
	for (size_t i = 0; i < params.size(); ++i) {
		if (i > 0)
			result.append(", ");
		const auto& param_decl = params[i].as<DeclarationNode>();
		const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
		result.append(param_type.getReadableString());
	}

	// Add variadic ellipsis if this is a variadic function
	if (func_node.is_variadic()) {
		if (!params.empty())
			result.append(", ");
		result.append("...");
	}

	result.append(")");

	return std::string(result.commit());
}

// Check if an identifier name is a template parameter in current scope
bool Parser::is_template_parameter(std::string_view name) const {
	bool result = std::find(template_param_names_.begin(), template_param_names_.end(), name) != template_param_names_.end();
	return result;
}

// Helper: Check if a base class name is a template parameter
// Returns true if the name matches any template parameter in the current template scope
bool Parser::is_base_class_template_parameter(std::string_view base_class_name) const {
	for (const auto& param_name : currentTemplateParamNames()) {
		if (StringTable::getStringView(param_name) == base_class_name) {
			FLASH_LOG_FORMAT(Templates, Trace,
							 "Base class '{}' is a template parameter - deferring resolution",
							 base_class_name);
			return true;
		}
	}
	return false;
}

// Helper: Attempt to resolve a deferred base class to a concrete struct TypeInfo.
// When a base class is marked is_deferred but carries a valid type_index (e.g.
// is_dependent_type_alias cases from process_base_class), we can still look up
// the underlying concrete struct rather than blindly skipping the base.
// Returns nullptr when no concrete struct can be found (conservative: same
// behavior as before this helper was introduced).
static const TypeInfo* tryResolveDeferredBaseToConcreteStruct(
	const BaseClassSpecifier& base_class) {
	if (!base_class.type_index.is_valid()) {
		FLASH_LOG_FORMAT(Templates, Trace, "Skipping deferred base class '{}'", base_class.name);
		return nullptr;
	}
	const TypeInfo* deferred_type = tryGetTypeInfo(base_class.type_index);
	if (deferred_type == nullptr) {
		FLASH_LOG_FORMAT(Templates, Trace,
			"Deferred base '{}' has type_index but couldn't resolve, skipping",
			base_class.name);
		return nullptr;
	}
	if (deferred_type->getStructInfo()) {
		FLASH_LOG_FORMAT(Templates, Trace,
			"Deferred base '{}' has valid type_index, resolved to concrete struct '{}', recursing",
			base_class.name, StringTable::getStringView(deferred_type->name()));
		return deferred_type;
	}
	// Underlying type is itself an alias — follow one more level.
	if (deferred_type->type_index_.is_valid()) {
		const TypeInfo* chained_type = tryGetTypeInfo(deferred_type->type_index_);
		if (chained_type != nullptr && chained_type->getStructInfo()) {
			FLASH_LOG_FORMAT(Templates, Trace,
				"Deferred base '{}' resolved via alias chain to '{}', recursing",
				base_class.name, StringTable::getStringView(chained_type->name()));
			return chained_type;
		}
		FLASH_LOG_FORMAT(Templates, Trace,
			"Deferred base '{}' has type_index but no concrete struct found via alias chain, skipping",
			base_class.name);
		return nullptr;
	}
	FLASH_LOG_FORMAT(Templates, Trace,
		"Deferred base '{}' has type_index but no concrete struct found, skipping",
		base_class.name);
	return nullptr;
}

// Helper: Look up a type alias including inherited ones from base classes
// Searches base classes in declaration order using an explicit depth-first worklist.
const TypeInfo* Parser::lookup_inherited_type_alias(StringHandle struct_name, StringHandle member_name) {
	struct LookupFrame {
		StringHandle current_name{};
		const StructTypeInfo* struct_info = nullptr;
		size_t next_base = 0;
		size_t alias_path_begin = 0;
		bool direct_lookup_checked = false;
		bool cacheable = true;
	};

	FLASH_LOG_FORMAT(Templates, Trace, "lookup_inherited_type_alias: looking for '{}::{}' ",
		StringTable::getStringView(struct_name), StringTable::getStringView(member_name));

	auto try_lookup_direct_alias = [&](StringHandle owner_name)
		-> std::optional<const TypeInfo*> {
		StringBuilder qualified_name_builder;
		qualified_name_builder.append(StringTable::getStringView(owner_name))
			.append("::")
			.append(StringTable::getStringView(member_name));
		std::string_view qualified_name = qualified_name_builder.commit();
		StringHandle qualified_name_handle =
			StringTable::getOrInternStringHandle(qualified_name);

		if (LazyTypeAliasRegistry::getInstance().needsEvaluation(owner_name, member_name)) {
			if (std::optional<TypeIndex> lazy_alias_type =
					evaluateLazyTypeAlias(owner_name, member_name);
				lazy_alias_type.has_value()) {
				uint32_t size_bits = 0;
				const TypeInfo* lazy_type_info = tryGetTypeInfo(*lazy_alias_type);
				if (lazy_type_info != nullptr) {
					SizeInBits lazy_size_bits = lazy_type_info->sizeInBits();
					if (lazy_size_bits.is_set()) {
						size_bits = lazy_size_bits.value;
					}
				}

				auto direct_register_it = getTypesByNameMap().find(qualified_name_handle);
				if (direct_register_it != getTypesByNameMap().end() &&
					direct_register_it->second != nullptr) {
					update_type_alias_copy(
						*direct_register_it->second,
						*lazy_alias_type,
						size_bits,
						nullptr,
						lazy_type_info);
				} else {
					add_type_alias_copy(qualified_name_handle, *lazy_alias_type, size_bits);
				}
			}
		}

		auto direct_it = getTypesByNameMap().find(qualified_name_handle);
		if (direct_it != getTypesByNameMap().end()) {
			FLASH_LOG_FORMAT(Templates, Trace, "Found direct type alias '{}'", qualified_name);
			return direct_it->second;
		}
		return std::nullopt;
	};
	std::vector<LookupFrame> frames;
	std::vector<StringHandle> active_alias_path;
	FlashCpp::FlatHashSet<StringHandle, StringHandleHash, std::equal_to<StringHandle>> active_names;
	FlashCpp::FlatHashSet<StringHandle, StringHandleHash, std::equal_to<StringHandle>> completed_misses;
	auto pop_frame = [&](bool remember_miss, bool safe_miss) {
		const size_t alias_path_begin = frames.back().alias_path_begin;
		const bool cacheable_miss = safe_miss && frames.back().cacheable;
		if (remember_miss && cacheable_miss) {
			for (size_t index = alias_path_begin; index < active_alias_path.size(); ++index) {
				completed_misses.insert(active_alias_path[index]);
			}
		}
		while (active_alias_path.size() > alias_path_begin) {
			active_names.erase(active_alias_path.back());
			active_alias_path.pop_back();
		}
		frames.pop_back();
		if (!cacheable_miss && !frames.empty()) {
			frames.back().cacheable = false;
		}
	};
	const bool root_cacheable =
		!LazyTypeAliasRegistry::getInstance().needsEvaluation(struct_name, member_name);
	if (std::optional<const TypeInfo*> direct_alias =
			try_lookup_direct_alias(struct_name);
		direct_alias.has_value()) {
		return *direct_alias;
	}
	frames.push_back(LookupFrame{struct_name, nullptr, 0, 0, true, root_cacheable});
	while (!frames.empty()) {
		LookupFrame& frame = frames.back();
		if (frame.struct_info == nullptr) {
			if (active_names.contains(frame.current_name)) {
				pop_frame(false, false);
				continue;
			}
			active_names.insert(frame.current_name);
			active_alias_path.push_back(frame.current_name);
			if (!frame.direct_lookup_checked) {
				frame.direct_lookup_checked = true;
				if (LazyTypeAliasRegistry::getInstance().needsEvaluation(
						frame.current_name,
						member_name)) {
					frame.cacheable = false;
				}
				if (std::optional<const TypeInfo*> direct_alias =
						try_lookup_direct_alias(frame.current_name);
					direct_alias.has_value()) {
					return *direct_alias;
				}
			}
			if (completed_misses.contains(frame.current_name)) {
				pop_frame(false, true);
				continue;
			}

			auto struct_it = getTypesByNameMap().find(frame.current_name);
			if (struct_it == getTypesByNameMap().end()) {
				FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' not found in getTypesByNameMap()",
					StringTable::getStringView(frame.current_name));
				pop_frame(true, true);
				continue;
			}

			const TypeInfo* struct_type_info = struct_it->second;
			if (!struct_type_info->getStructInfo()) {
				frame.cacheable = false;
				if (struct_type_info->isTemplateInstantiation()) {
					AliasTemplateMaterializationResult canonical_owner =
						materializeCanonicalOwnerTypeForLookup(*struct_type_info, {});
					if (canonical_owner.resolved_type_info != nullptr &&
						canonical_owner.resolved_type_info->name().isValid() &&
						canonical_owner.resolved_type_info != struct_type_info) {
						StringHandle canonical_owner_name = canonical_owner.resolved_type_info->name();
						if (canonical_owner_name != frame.current_name) {
							FLASH_LOG_FORMAT(
								Templates,
								Debug,
								"Canonicalized placeholder owner '{}' -> '{}' while resolving '{}'",
								StringTable::getStringView(frame.current_name),
								StringTable::getStringView(canonical_owner_name),
								StringTable::getStringView(member_name));
							frame.current_name = canonical_owner_name;
							frame.direct_lookup_checked = false;
							continue;
						}
					}
				}

				if (struct_type_info->isTemplateInstantiation()) {
					StringHandle alias_template_name = gNamespaceRegistry.buildQualifiedIdentifier(
						struct_type_info->sourceNamespace(),
						struct_type_info->baseTemplateName());
					TemplateNameLookupResult alias_template_lookup = gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							alias_template_name,
							TemplateNameLookupKind::Qualified,
						false));
					if (!alias_template_lookup.hasAliasTemplate()) {
						alias_template_lookup = gTemplateRegistry.lookupTemplateName(
							buildTemplateNameLookupRequest(
								struct_type_info->baseTemplateName(),
								TemplateNameLookupKind::Ordinary,
								false));
					}
					std::optional<ASTNode> alias_template_entry =
						alias_template_lookup.firstDeclarationOfKind(TemplateDeclarationKind::AliasTemplate);
					if (alias_template_entry.has_value() && alias_template_entry->is<TemplateAliasNode>()) {
						std::vector<TemplateTypeArg> concrete_args;
						concrete_args.reserve(struct_type_info->templateArgs().size());
						for (const auto& arg_info : struct_type_info->templateArgs()) {
							TemplateTypeArg concrete_arg = toTemplateTypeArg(arg_info);
							concrete_arg.setCategory(arg_info.category());
							concrete_args.push_back(concrete_arg);
						}

						if (std::optional<TemplateTypeArg> rebound_arg =
								tryRebindAliasTargetTemplateArg(
									alias_template_entry->as<TemplateAliasNode>(),
									concrete_args);
							rebound_arg.has_value() &&
							!rebound_arg->is_value &&
							rebound_arg->type_index.is_valid()) {
							if (const TypeInfo* rebound_type = tryGetTypeInfo(rebound_arg->type_index)) {
								FLASH_LOG_FORMAT(
									Templates,
									Debug,
									"Alias-template placeholder '{}' resolved '{}' through alias target '{}'",
									StringTable::getStringView(frame.current_name),
									StringTable::getStringView(member_name),
									StringTable::getStringView(rebound_type->name()));
								if (member_name == StringTable::getOrInternStringHandle("type")) {
									return rebound_type;
								}
								frame.current_name = rebound_type->name();
								frame.direct_lookup_checked = false;
								continue;
							}
						}
					}
				}

				if (const TypeInfo* underlying_type = tryGetTypeInfo(struct_type_info->type_index_)) {
					if (underlying_type != struct_type_info && underlying_type->getStructInfo()) {
						StringHandle underlying_name = underlying_type->name();
						FLASH_LOG_FORMAT(
							Templates,
							Trace,
							"Type '{}' is an alias for '{}', following alias",
							StringTable::getStringView(frame.current_name),
							StringTable::getStringView(underlying_name));
						frame.current_name = underlying_name;
						frame.direct_lookup_checked = false;
						continue;
					}
				}
				FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' has no struct_info_ and couldn't resolve alias",
					StringTable::getStringView(frame.current_name));
				pop_frame(true, true);
				continue;
			}

			frame.struct_info = struct_type_info->getStructInfo();
			FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' has {} base classes",
				StringTable::getStringView(frame.current_name), frame.struct_info->base_classes.size());
		}

		const auto& base_classes = frame.struct_info->base_classes;
		if (frame.next_base == base_classes.size()) {
			pop_frame(true, true);
			continue;
		}

		const auto& base_class = base_classes[frame.next_base++];
		StringHandle base_name_handle;
		if (base_class.is_deferred) {
			frame.cacheable = false;
			const TypeInfo* resolved = tryResolveDeferredBaseToConcreteStruct(base_class);
			if (resolved == nullptr) {
				continue;
			}
			base_name_handle = resolved->name();
			FLASH_LOG_FORMAT(Templates, Trace, "Checking deferred base class '{}'", base_class.name);
		} else {
			FLASH_LOG_FORMAT(Templates, Trace, "Checking base class '{}'", base_class.name);
			base_name_handle = StringTable::getOrInternStringHandle(base_class.name);
		}
		frames.push_back(LookupFrame{
			base_name_handle,
			nullptr,
			0,
			active_alias_path.size(),
			false,
			true});
	}

	return nullptr;
}
// Helper: Look up a template function including inherited ones from base classes
const std::vector<ASTNode>* Parser::lookup_inherited_template(StringHandle struct_name, std::string_view template_name, int depth) {
	// Prevent infinite recursion with a reasonable depth limit
	constexpr int kMaxInheritanceDepth = 100;
	if (depth > kMaxInheritanceDepth) {
		FLASH_LOG_FORMAT(Templates, Warning, "lookup_inherited_template: max depth exceeded for '{}::{}'",
						 StringTable::getStringView(struct_name), template_name);
		return nullptr;
	}

	FLASH_LOG_FORMAT(Templates, Trace, "lookup_inherited_template: looking for '{}::{}' ",
					 StringTable::getStringView(struct_name), template_name);

	// First try direct lookup through the semantic member-template lookup service.
	TemplateNameLookupRequest request = buildMemberFunctionTemplateLookupRequest(
		struct_name,
		StringTable::getOrInternStringHandle(template_name),
		false);
	TemplateNameLookupResult lookup_result = gTemplateRegistry.lookupTemplateName(request);
	const std::vector<ASTNode>* direct_templates = nullptr;
	if (lookup_result.hasFunctionTemplate()) {
		direct_templates = gTemplateRegistry.lookupAllTemplates(lookup_result.resolved_name);
	}
	if (direct_templates != nullptr && !direct_templates->empty()) {
		FLASH_LOG_FORMAT(Templates, Trace, "Found direct template function '{}'", lookup_result.resolved_name.view());
		return direct_templates;
	}

	// Not found directly, look up the struct and search its base classes
	auto struct_it = getTypesByNameMap().find(struct_name);
	if (struct_it == getTypesByNameMap().end()) {
		FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' not found in getTypesByNameMap()", StringTable::getStringView(struct_name));
		return nullptr;
	}

	const TypeInfo* struct_type_info = struct_it->second;

	// If this is a type alias (no struct_info_), resolve the underlying type
	if (!struct_type_info->getStructInfo()) {
		// This might be a type alias - try to find the actual struct type
		// Type aliases have a type_index that points to the underlying type
		// Check if type_index_ is valid and points to a different TypeInfo entry
		if (const TypeInfo* underlying_type = tryGetTypeInfo(struct_type_info->type_index_)) {
			// Check if this is actually an alias (points to a different TypeInfo)
			// by comparing the pointer addresses
			if (underlying_type != struct_type_info && underlying_type->getStructInfo()) {
				StringHandle underlying_name = underlying_type->name();
				FLASH_LOG_FORMAT(Templates, Trace, "Type '{}' is an alias for '{}', following alias",
								 StringTable::getStringView(struct_name), StringTable::getStringView(underlying_name));
				return lookup_inherited_template(underlying_name, template_name, depth + 1);
			}
		}
		FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' has no struct_info_ and couldn't resolve alias", StringTable::getStringView(struct_name));
		return nullptr;
	}

	// Search base classes recursively
	const StructTypeInfo* struct_info = struct_type_info->getStructInfo();
	FLASH_LOG_FORMAT(Templates, Trace, "Struct '{}' has {} base classes", StringTable::getStringView(struct_name), struct_info->base_classes.size());
	for (const auto& base_class : struct_info->base_classes) {
		if (base_class.is_deferred) {
			const TypeInfo* resolved = tryResolveDeferredBaseToConcreteStruct(base_class);
			if (resolved != nullptr) {
				const std::vector<ASTNode>* base_result = lookup_inherited_template(resolved->name(), template_name, depth + 1);
				if (base_result != nullptr && !base_result->empty()) {
					FLASH_LOG_FORMAT(Templates, Trace, "Found inherited template function '{}::{}' via deferred base '{}'",
									 StringTable::getStringView(struct_name), template_name, base_class.name);
					return base_result;
				}
			}
			continue;
		}

		FLASH_LOG_FORMAT(Templates, Trace, "Checking base class '{}'", base_class.name);
		// Recursively look up in base class - convert base_class.name to StringHandle for performance
		StringHandle base_name_handle = StringTable::getOrInternStringHandle(base_class.name);
		const std::vector<ASTNode>* base_result = lookup_inherited_template(base_name_handle, template_name, depth + 1);
		if (base_result != nullptr && !base_result->empty()) {
			FLASH_LOG_FORMAT(Templates, Trace, "Found inherited template function '{}::{}' via base class '{}'",
							 StringTable::getStringView(struct_name), template_name, base_class.name);
			return base_result;
		}
	}

	return nullptr;
}

StringHandle Parser::buildQualifiedMemberNameHandle(StringHandle owner_name, StringHandle member_name) const {
	return StringTable::getOrInternStringHandle(
		StringBuilder()
			.append(StringTable::getStringView(owner_name))
			.append("::")
			.append(StringTable::getStringView(member_name))
			.commit());
}

std::string_view Parser::lookup_direct_member_template_name(
	StringHandle owner_name,
	StringHandle member_name) const {
	auto has_registered_member_template = [&](StringHandle qualified_name) {
		TemplateNameLookupResult lookup_result = gTemplateRegistry.lookupTemplateName(
			buildTemplateNameLookupRequest(
				qualified_name,
				TemplateNameLookupKind::Qualified,
				false));
		return lookup_result.hasAliasTemplate() || lookup_result.hasClassTemplate();
	};

	StringHandle qualified_member_template_name =
		buildQualifiedMemberNameHandle(owner_name, member_name);
	if (has_registered_member_template(qualified_member_template_name)) {
		return StringTable::getStringView(qualified_member_template_name);
	}

	std::string_view owner_name_view = StringTable::getStringView(owner_name);
	for (size_t scope_pos = owner_name_view.find("::");
		 scope_pos != std::string_view::npos;
		 scope_pos = owner_name_view.find("::", scope_pos + 2)) {
		StringHandle nested_owner_handle = StringTable::getOrInternStringHandle(
			owner_name_view.substr(scope_pos + 2));
		StringHandle nested_member_template_name =
			buildQualifiedMemberNameHandle(nested_owner_handle, member_name);
		if (has_registered_member_template(nested_member_template_name)) {
			return StringTable::getStringView(nested_member_template_name);
		}
	}

	auto owner_it = getTypesByNameMap().find(owner_name);
	const TypeInfo* owner_type_info =
		owner_it != getTypesByNameMap().end() ? owner_it->second : nullptr;
	if (owner_type_info == nullptr) {
		return {};
	}

	if (auto pattern_name_opt = gTemplateRegistry.get_instantiation_pattern(owner_name);
		pattern_name_opt.has_value()) {
		StringHandle pattern_member_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(*pattern_name_opt)
				.append("::")
				.append(StringTable::getStringView(member_name))
				.commit());
		if (has_registered_member_template(pattern_member_name)) {
			return StringTable::getStringView(pattern_member_name);
		}
	}

	if (owner_type_info->isTemplateInstantiation()) {
		StringHandle primary_owner_name = gNamespaceRegistry.buildQualifiedIdentifier(
			owner_type_info->sourceNamespace(),
			owner_type_info->baseTemplateName());
		StringHandle primary_member_name =
			buildQualifiedMemberNameHandle(primary_owner_name, member_name);
		if (has_registered_member_template(primary_member_name)) {
			return StringTable::getStringView(primary_member_name);
		}
	}

	return {};
}

std::optional<OuterTemplateBinding> Parser::buildOuterBindingForOwner(StringHandle owner_name) {
	auto owner_it = getTypesByNameMap().find(owner_name);
	const TypeInfo* owner_type_info =
		owner_it != getTypesByNameMap().end() ? owner_it->second : nullptr;
	if (owner_type_info == nullptr || !owner_type_info->hasInstantiationContext()) {
		return std::nullopt;
	}
	const TypeInfo::InstantiationContext* owner_context = owner_type_info->instantiationContext();
	if (owner_context == nullptr) {
		return std::nullopt;
	}

	const size_t pair_count = std::min(
		owner_context->param_names.size(),
		owner_context->param_args().size());
	if (pair_count == 0 && owner_context->bindings.empty()) {
		return std::nullopt;
	}
	if (owner_context->param_names.size() != owner_context->param_args().size()) {
		FLASH_LOG_FORMAT(
			Templates,
			Warning,
			"Outer binding size mismatch for '{}': names={}, args={}",
			StringTable::getStringView(owner_name),
			owner_context->param_names.size(),
			owner_context->param_args().size());
	}

	OuterTemplateBinding binding;
	binding.param_names.reserve(pair_count);
	binding.param_args.reserve(pair_count);
	binding.all_args.reserve(owner_context->param_args().size());
	for (size_t i = 0; i < pair_count; ++i) {
		binding.param_names.push_back(owner_context->param_names[i]);
		TemplateTypeArg arg = toTemplateTypeArg(owner_context->param_args()[i]);
		arg.setCategory(owner_context->param_args()[i].category());
		binding.param_args.push_back(arg);
	}
	for (const TypeInfo::TemplateArgInfo& owner_arg : owner_context->param_args()) {
		TemplateTypeArg arg = toTemplateTypeArg(owner_arg);
		arg.setCategory(owner_arg.category());
		binding.all_args.push_back(arg);
	}

	// Nested non-template classes of a class-template specialization carry the
	// enclosing InstantiationContext but are not themselves template
	// instantiations. Walk the owner-chain prefix to recover parameter metadata
	// from the nearest template-instantiation ancestor.
	std::string_view owner_view = StringTable::getStringView(owner_name);
	const TypeInfo* pattern_owner = owner_type_info;
	while (binding.params.empty() && pattern_owner != nullptr) {
		if (pattern_owner->isTemplateInstantiation()) {
			StringHandle base_template_name =
				gNamespaceRegistry.buildQualifiedIdentifier(
					pattern_owner->sourceNamespace(),
					pattern_owner->baseTemplateName());
			auto template_opt = gTemplateRegistry.lookupTemplate(base_template_name);
			if (!template_opt.has_value()) {
				template_opt = gTemplateRegistry.lookupTemplate(
					pattern_owner->baseTemplateName());
			}
			if (template_opt.has_value() &&
				template_opt->is<TemplateClassDeclarationNode>()) {
				const auto& template_params =
					template_opt->as<TemplateClassDeclarationNode>()
						.template_parameters();
				binding.params.reserve(template_params.size());
				for (const TemplateParameterNode& template_param : template_params) {
					binding.params.push_back(
						ASTNode::emplace_node<TemplateParameterNode>(template_param));
				}
				break;
			}
		}
		const size_t separator = owner_view.rfind("::");
		if (separator == std::string_view::npos || separator == 0) {
			break;
		}
		owner_view = owner_view.substr(0, separator);
		auto ancestor_it = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle(owner_view));
		pattern_owner =
			ancestor_it != getTypesByNameMap().end() ? ancestor_it->second : nullptr;
	}
	std::vector<TemplateParameterNode> recovered_params;
	recovered_params.reserve(binding.params.size());
	for (const ASTNode& parameter_node : binding.params) {
		if (const TemplateParameterNode* parameter = tryGetTemplateParameterNode(parameter_node)) {
			recovered_params.push_back(*parameter);
		}
	}
	TemplateEnvironment environment = buildTemplateEnvironment(*owner_context);
	populateOuterTemplateBinding(environment, recovered_params, binding);
	return binding;
}

std::string_view Parser::lookup_direct_member_variable_template_name(
	StringHandle owner_name,
	StringHandle member_name) {
	auto has_registered_member_variable_template = [&](StringHandle qualified_name) {
		return gTemplateRegistry.lookupVariableTemplate(qualified_name).has_value();
	};

	StringHandle qualified_member_template_name =
		buildQualifiedMemberNameHandle(owner_name, member_name);
	if (has_registered_member_variable_template(qualified_member_template_name)) {
		return StringTable::getStringView(qualified_member_template_name);
	}

	auto owner_it = getTypesByNameMap().find(owner_name);
	const TypeInfo* owner_type_info =
		owner_it != getTypesByNameMap().end() ? owner_it->second : nullptr;
	if (owner_type_info == nullptr) {
		return {};
	}

	if (auto pattern_name_opt = gTemplateRegistry.get_instantiation_pattern(owner_name);
		pattern_name_opt.has_value()) {
		StringHandle pattern_member_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(*pattern_name_opt)
				.append("::")
				.append(StringTable::getStringView(member_name))
				.commit());
		if (has_registered_member_variable_template(pattern_member_name)) {
			return StringTable::getStringView(pattern_member_name);
		}
	}

	if (owner_type_info->isTemplateInstantiation()) {
		StringHandle primary_owner_name = gNamespaceRegistry.buildQualifiedIdentifier(
			owner_type_info->sourceNamespace(),
			owner_type_info->baseTemplateName());
		StringHandle primary_member_name =
			buildQualifiedMemberNameHandle(primary_owner_name, member_name);
		if (has_registered_member_variable_template(primary_member_name)) {
			return StringTable::getStringView(primary_member_name);
		}
	}

	return {};
}

std::string_view Parser::lookup_inherited_member_variable_template_name(
	StringHandle struct_name,
	StringHandle member_name,
	int depth) {
	constexpr int kMaxInheritanceDepth = 100;
	if (depth > kMaxInheritanceDepth) {
		FLASH_LOG_FORMAT(
			Templates,
			Warning,
			"lookup_inherited_member_variable_template_name: max depth exceeded for '{}::{}'",
			StringTable::getStringView(struct_name),
			StringTable::getStringView(member_name));
		return {};
	}

	auto struct_it = getTypesByNameMap().find(struct_name);
	if (struct_it != getTypesByNameMap().end() &&
		struct_it->second != nullptr) {
		if (std::string_view direct_name =
				lookup_direct_member_variable_template_name(struct_name, member_name);
			!direct_name.empty()) {
			return direct_name;
		}
	}

	if (struct_it == getTypesByNameMap().end()) {
		return {};
	}

	const TypeInfo* struct_type_info = struct_it->second;
	if (struct_type_info == nullptr) {
		return {};
	}

	if (!struct_type_info->getStructInfo()) {
		if (const TypeInfo* underlying_type = tryGetTypeInfo(struct_type_info->type_index_)) {
			if (underlying_type != struct_type_info && underlying_type->getStructInfo()) {
				return lookup_inherited_member_variable_template_name(
					underlying_type->name(),
					member_name,
					depth + 1);
			}
		}
		return {};
	}

	const StructTypeInfo* struct_info = struct_type_info->getStructInfo();
	for (const auto& base_class : struct_info->base_classes) {
		if (base_class.is_deferred) {
			const TypeInfo* resolved = tryResolveDeferredBaseToConcreteStruct(base_class);
			if (resolved != nullptr) {
				if (std::string_view base_result =
						lookup_inherited_member_variable_template_name(
							resolved->name(),
							member_name,
							depth + 1);
					!base_result.empty()) {
					return base_result;
				}
			}
			continue;
		}

		if (std::string_view base_result =
				lookup_inherited_member_variable_template_name(
					StringTable::getOrInternStringHandle(base_class.name),
					member_name,
					depth + 1);
			!base_result.empty()) {
			return base_result;
		}
	}

	return {};
}

std::string_view Parser::lookup_inherited_member_template_name(
	StringHandle struct_name,
	StringHandle member_name,
	int depth) {
	constexpr int kMaxInheritanceDepth = 100;
	if (depth > kMaxInheritanceDepth) {
		FLASH_LOG_FORMAT(
			Templates,
			Warning,
			"lookup_inherited_member_template_name: max depth exceeded for '{}::{}'",
			StringTable::getStringView(struct_name),
			StringTable::getStringView(member_name));
		return {};
	}

	auto struct_it = getTypesByNameMap().find(struct_name);
	if (struct_it != getTypesByNameMap().end() &&
		struct_it->second != nullptr) {
		if (std::string_view direct_name =
				lookup_direct_member_template_name(struct_name, member_name);
			!direct_name.empty()) {
			return direct_name;
		}
	}

	if (struct_it == getTypesByNameMap().end()) {
		return {};
	}

	const TypeInfo* struct_type_info = struct_it->second;
	if (struct_type_info == nullptr) {
		return {};
	}

	if (!struct_type_info->getStructInfo()) {
		if (struct_type_info->isTemplateInstantiation()) {
			StringHandle alias_template_name = gNamespaceRegistry.buildQualifiedIdentifier(
				struct_type_info->sourceNamespace(),
				struct_type_info->baseTemplateName());
			TemplateNameLookupResult alias_template_lookup = gTemplateRegistry.lookupTemplateName(
				buildTemplateNameLookupRequest(
					alias_template_name,
					TemplateNameLookupKind::Qualified,
					false));
			if (!alias_template_lookup.hasAliasTemplate()) {
				alias_template_lookup = gTemplateRegistry.lookupTemplateName(
					buildTemplateNameLookupRequest(
						struct_type_info->baseTemplateName(),
						TemplateNameLookupKind::Ordinary,
						false));
			}
			std::optional<ASTNode> alias_template_entry =
				alias_template_lookup.firstDeclarationOfKind(TemplateDeclarationKind::AliasTemplate);
			if (alias_template_entry.has_value() && alias_template_entry->is<TemplateAliasNode>()) {
				std::vector<TemplateTypeArg> concrete_args;
				concrete_args.reserve(struct_type_info->templateArgs().size());
				for (const auto& arg_info : struct_type_info->templateArgs()) {
					TemplateTypeArg concrete_arg = toTemplateTypeArg(arg_info);
					concrete_arg.setCategory(arg_info.category());
					concrete_args.push_back(concrete_arg);
				}

				if (std::optional<TemplateTypeArg> rebound_arg =
						tryRebindAliasTargetTemplateArg(
							alias_template_entry->as<TemplateAliasNode>(),
							concrete_args);
					rebound_arg.has_value() &&
					!rebound_arg->is_value &&
					rebound_arg->type_index.is_valid()) {
					if (const TypeInfo* rebound_type = tryGetTypeInfo(rebound_arg->type_index)) {
						return lookup_inherited_member_template_name(
							rebound_type->name(),
							member_name,
							depth + 1);
					}
				}
			}
		}

		if (const TypeInfo* underlying_type = tryGetTypeInfo(struct_type_info->type_index_)) {
			if (underlying_type != struct_type_info && underlying_type->getStructInfo()) {
				return lookup_inherited_member_template_name(
					underlying_type->name(),
					member_name,
					depth + 1);
			}
		}
		return {};
	}

	const StructTypeInfo* struct_info = struct_type_info->getStructInfo();
	for (const auto& base_class : struct_info->base_classes) {
		if (base_class.is_deferred) {
			const TypeInfo* resolved = tryResolveDeferredBaseToConcreteStruct(base_class);
			if (resolved != nullptr) {
				if (std::string_view base_result =
						lookup_inherited_member_template_name(
							resolved->name(),
							member_name,
							depth + 1);
					!base_result.empty()) {
					return base_result;
				}
			}
			continue;
		}

		if (std::string_view base_result =
				lookup_inherited_member_template_name(
					StringTable::getOrInternStringHandle(base_class.name),
					member_name,
					depth + 1);
			!base_result.empty()) {
			return base_result;
		}
	}

	return {};
}

// Helper: After parsing template arguments for a base class specifier, consume
// optional ::member type access and ... pack expansion in the correct order.
// Returns std::nullopt if '::' is found but not followed by an identifier (parse error).
std::optional<BaseClassPostTemplateInfo> Parser::consume_base_class_qualifiers_after_template_args() {
	BaseClassPostTemplateInfo info;

	// Check if current_token_ is '::' (member type access like Base<Args>::type).
	// In this parser, peek() returns current_token_.kind(), so peek() == "::"_tok
	// is equivalent to this check. We advance() past '::' first, then check
	// the new current_token_ for the member name.
	while (peek() == "::"_tok) {
		advance(); // consume ::, now current_token_ is the token after ::
		if (current_token_.kind() == "template"_tok) {
			advance(); // consume optional template disambiguator
		}
		if (!current_token_.kind().is_identifier()) {
			// '::' not followed by identifier is a parse error
			return std::nullopt;
		}

		QualifiedTypeMemberAccess member_access;
		member_access.member_name = current_token_.handle();
		info.member_name_token = current_token_;
		advance(); // consume member name

		if (peek() == "<"_tok) {
			std::vector<ASTNode> member_template_arg_nodes;
			auto member_template_args = parse_explicit_template_arguments(&member_template_arg_nodes);
			if (!member_template_args.has_value()) {
				return std::nullopt;
			}
			member_access.has_template_arguments = true;
			member_access.template_arguments = &gChunkedAnyStorage.emplace_back<std::vector<TemplateTypeArg>>(std::move(member_template_args).value().toVector());
			member_access.template_argument_infos =
				build_template_arg_infos(*member_access.template_arguments, member_template_arg_nodes);
		}

		info.member_type_chain.push_back(std::move(member_access));
	}

	// Pack expansion '...' must be consumed AFTER ::member (handles both
	// Base<Args>... and Base<Args>::type... patterns)
	if (peek() == "..."_tok) {
		advance(); // consume '...'
		info.is_pack_expansion = true;
	}

	return info;
}

std::vector<QualifiedTypeMemberAccess> Parser::buildQualifiedTypeMemberChain(std::string_view member_chain) const {
	constexpr size_t scope_resolution_len = std::string_view{"::"}.size();
	std::vector<QualifiedTypeMemberAccess> member_type_chain;
	while (!member_chain.empty()) {
		size_t next_separator = member_chain.find("::");
		std::string_view member_name = member_chain.substr(0, next_separator);
		if (size_t template_pos = member_name.find('<'); template_pos != std::string_view::npos) {
			member_name = member_name.substr(0, template_pos);
		}
		QualifiedTypeMemberAccess member_access;
		member_access.member_name = StringTable::getOrInternStringHandle(member_name);
		member_type_chain.push_back(std::move(member_access));
		if (next_separator == std::string_view::npos) {
			break;
		}
		member_chain = member_chain.substr(next_separator + scope_resolution_len);
	}
	return member_type_chain;
}

const TypeInfo* Parser::resolveBaseClassMemberTypeChain(std::string_view name, std::span<const QualifiedTypeMemberAccess> chain) {
	return resolveBaseClassMemberTypeChain(name, chain, nullptr);
}

const TypeInfo* Parser::resolveBaseClassMemberTypeChain(
	std::string_view base_class_name, std::span<const QualifiedTypeMemberAccess> member_type_chain, const TypeInfo* bound_owner) {
	if (member_type_chain.empty()) {
		return findTypeByName(StringTable::getOrInternStringHandle(base_class_name));
	}

	// An unqualified base can be a function-local alias rebound independently in
	// each template instantiation. Resolve that scoped alias to its concrete owner
	// before forming Owner::member keys; the process-wide type-name map retains the
	// first unqualified alias spelling and is not authoritative for block scope.
	if (bound_owner == nullptr && base_class_name.find("::") == std::string_view::npos) {
		StringHandle base_handle = StringTable::getOrInternStringHandle(base_class_name);
		const TypeInfo* contextual_base = lookupTypeInCurrentContext(base_handle);
		if (contextual_base != nullptr) {
			const TypeInfo* concrete_base = tryGetTypeInfo(contextual_base->type_index_);
			ResolvedAliasTypeInfo resolved_base;
			if (concrete_base == nullptr || concrete_base == contextual_base ||
				!concrete_base->name().isValid()) {
				resolved_base = resolveAliasTypeInfo(
					contextual_base->registeredTypeIndex().withCategory(contextual_base->typeEnum()));
				concrete_base = resolved_base.terminal_type_info;
			}
			if (concrete_base == nullptr && resolved_base.type_index.is_valid()) {
				concrete_base = tryGetTypeInfo(resolved_base.type_index);
			}
			if (concrete_base != nullptr && concrete_base->name().isValid()) {
				base_class_name = StringTable::getStringView(concrete_base->name());
			}
		}
	}

	auto normalizeResolvedMemberOwner =
		[&](const TypeInfo*& type_info, std::string_view& owner_name) {
		const std::string_view resolved_name =
			StringTable::getStringView(type_info->name());
		std::string_view sibling_suffix = resolved_name;
		if (size_t scope_pos = resolved_name.rfind("::");
			scope_pos != std::string_view::npos) {
			if (resolved_name.substr(0, scope_pos) == owner_name) {
				owner_name = resolved_name;
				return;
			}
			sibling_suffix = resolved_name.substr(scope_pos + 2);
		}

		StringHandle concrete_sibling_handle = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(owner_name)
				.append("::")
				.append(sibling_suffix)
				.commit());
		auto concrete_sibling_it = getTypesByNameMap().find(concrete_sibling_handle);
		if (concrete_sibling_it != getTypesByNameMap().end() &&
			concrete_sibling_it->second != nullptr) {
			type_info = concrete_sibling_it->second;
			owner_name = StringTable::getStringView(concrete_sibling_handle);
			return;
		}

		owner_name = resolved_name;
	};

	const TypeInfo* resolved_type = nullptr;
	std::string_view current_base_name = base_class_name;
	for (size_t member_index = 0; member_index < member_type_chain.size(); ++member_index) {
		const QualifiedTypeMemberAccess& member_access = member_type_chain[member_index];
		const bool is_last_member = member_index + 1 == member_type_chain.size();
		std::string_view member_name = StringTable::getStringView(member_access.member_name);
		if (member_access.has_template_arguments) {
			std::string_view qualified_member_template_name =
				lookup_inherited_member_template_name(
					StringTable::getOrInternStringHandle(current_base_name),
					member_access.member_name,
					0);
			if (qualified_member_template_name.empty()) {
				FLASH_LOG(Templates, Trace, "resolveBaseClassMemberTypeChain failed member-template lookup ",
						  current_base_name, "::", member_name);
				return nullptr;
			}
			const StringHandle template_handle = StringTable::getOrInternStringHandle(qualified_member_template_name);
			// Materialization consumes the registry binding; restore it after this lookup so another owner cannot inherit it.
			TemplateRegistry::ScopedOuterTemplateBinding binding_scope(gTemplateRegistry, template_handle, bound_owner != nullptr);
			if (bound_owner != nullptr) {
				OuterTemplateBinding& owner_binding = binding_scope.binding();
				buildAccumulatedOuterTemplateBindingInto(bound_owner, nullptr, StringHandle{}, owner_binding);
				// An empty binding masks unrelated ambient bindings until the scoped lookup finishes.
			}

			AliasTemplateMaterializationResult materialized_member =
				materializeTemplateInstantiationForLookup(
					qualified_member_template_name,
					*member_access.template_arguments);
			if (materialized_member.resolved_type_info == nullptr &&
				materialized_member.instantiated_name.empty()) {
				return nullptr;
			}

			resolved_type = materialized_member.resolved_type_info;
			if (resolved_type == nullptr) {
				resolved_type = findTypeByName(
					StringTable::getOrInternStringHandle(materialized_member.instantiated_name));
			}
			if (resolved_type == nullptr) {
				FLASH_LOG(Templates, Trace, "resolveBaseClassMemberTypeChain failed materialized member-template ",
						  qualified_member_template_name);
				return nullptr;
			}
			normalizeResolvedMemberOwner(resolved_type, current_base_name);
			if (bound_owner != nullptr) bound_owner = resolved_type;
			continue;
		}

		StringHandle qualified_member_handle = StringTable::getOrInternStringHandle(
			StringTable::getStringView(
				buildQualifiedMemberNameHandle(
					StringTable::getOrInternStringHandle(current_base_name),
					member_access.member_name)));

		auto alias_it = getTypesByNameMap().find(qualified_member_handle);
		resolved_type = alias_it != getTypesByNameMap().end() ? alias_it->second : nullptr;
		if (resolved_type == nullptr) {
			resolved_type = lookup_inherited_type_alias(current_base_name, member_name);
		}
		if (resolved_type == nullptr) {
			FLASH_LOG(Templates, Trace, "resolveBaseClassMemberTypeChain failed member lookup ",
					  current_base_name, "::", member_name);
			return nullptr;
		}

		if (!is_last_member) {
			size_t max_alias_depth = 10;
			while (max_alias_depth-- > 0) {
				ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
					resolved_type->registeredTypeIndex().withCategory(resolved_type->typeEnum()));
				const TypeInfo* underlying = resolved_alias.terminal_type_info;
				if (underlying == nullptr && resolved_alias.type_index.is_valid()) {
					underlying = tryGetTypeInfo(resolved_alias.type_index);
				}
				if (underlying == nullptr || underlying == resolved_type) {
					underlying = tryGetTypeInfo(resolved_type->type_index_);
				}
				if (underlying == nullptr || underlying == resolved_type) {
					break;
				}

				FLASH_LOG_FORMAT(
					Templates,
					Debug,
					"Resolving base member alias '{}::{}' -> underlying type_index={}, type={}",
					current_base_name,
					member_name,
					underlying->registeredTypeIndex(),
					static_cast<int>(underlying->category()));

				resolved_type = underlying;
				if (underlying->isStruct()) {
					break;
				}
			}
		}

		normalizeResolvedMemberOwner(resolved_type, current_base_name);
		if (bound_owner != nullptr) bound_owner = resolved_type;
	}

	return resolved_type;
}

// Helper: Build TemplateArgumentNodeInfo vector from parsed template args and AST nodes.
std::vector<TemplateArgumentNodeInfo> Parser::build_template_arg_infos(
	std::span<const TemplateTypeArg> template_args,
	std::span<const ASTNode> template_arg_nodes) {
	std::vector<TemplateArgumentNodeInfo> arg_infos;
	arg_infos.reserve(template_args.size());
	for (size_t i = 0; i < template_args.size(); ++i) {
		TemplateArgumentNodeInfo info;
		info.is_pack = template_args[i].is_pack;
		info.is_dependent = template_args[i].is_dependent;
		if (i < template_arg_nodes.size()) {
			info.node = template_arg_nodes[i];
		}
		arg_infos.push_back(std::move(info));
	}
	return arg_infos;
}

ParseResult Parser::resolveTemplateBase(BaseClassTarget& base, std::span<const TemplateTypeArg> args, const BaseClassPostTemplateInfo& post, Token& token) {
	const BaseClassTarget target = instantiateBaseTemplate(base.name, args);
	if (!target.name.empty()) {
		base = target;
	}
	if (post.member_type_chain.empty()) {
		return ParseResult::success();
	}

	if (post.member_name_token.has_value()) {
		token = *post.member_name_token;
	}
	const TypeInfo* member = resolveBaseClassMemberTypeChain(base.name, post.member_type_chain, base.type);
	if (member == nullptr) {
		StringBuilder name;
		name.append(base.name);
		for (const QualifiedTypeMemberAccess& access : post.member_type_chain) {
			name.append("::").append(access.member_name).append(access.has_template_arguments ? "<...>" : "");
		}
		return ParseResult::error("Base class '" + std::string(name.preview()) + "' not found", token);
	}
	base = {member->name().view(), member};
	return ParseResult::success();
}

// Compatibility lookup for source identifiers and instantiations that only publish a registry key.
const TypeInfo* Parser::lookupBaseClassByName(std::string_view base_class_name, const Token& error_token) {
	// A short registry alias can belong to a sibling namespace. Resolve an
	// unqualified source identifier in its declaration context before consulting that alias.
	const StringHandle base_handle = StringTable::getOrInternStringHandle(base_class_name);
	const TypeInfo* base_type_info = base_handle == error_token.handle() ? lookupTypeInCurrentContext(base_handle) : nullptr;
	if (base_type_info == nullptr) {
		base_type_info = findTypeByName(base_handle);
	}

	// If not found directly, try with current namespace prefix
	// This handles cases like: struct Derived : public inner::Base { }
	// where inner::Base is actually ns::inner::Base and we're inside ns
	if (base_type_info == nullptr) {
		NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
		std::string_view qualified_namespace = gNamespaceRegistry.getQualifiedName(current_handle);
		if (!qualified_namespace.empty()) {
			// Try the full namespace qualification first (e.g., ns::outer::inner::Base).
			StringBuilder qualified_name;
			qualified_name.append(qualified_namespace).append("::").append(base_class_name);
			std::string_view qualified_name_view = qualified_name.commit();
			base_type_info = findTypeByName(StringTable::getOrInternStringHandle(qualified_name_view));
			if (base_type_info != nullptr) {
				FLASH_LOG(Parser, Debug, "Found base class '", base_class_name,
						  "' as '", qualified_name_view, "' in current namespace context");
			}

			// Try suffixes like inner::Base, deep::Base for sibling namespace access.
			for (size_t pos = qualified_namespace.find("::");
				 pos != std::string_view::npos && base_type_info == nullptr;
				 pos = qualified_namespace.find("::", pos + 2)) {
				std::string_view suffix = qualified_namespace.substr(pos + 2);
				StringBuilder suffix_builder;
				suffix_builder.append(suffix).append("::").append(base_class_name);
				qualified_name_view = suffix_builder.commit();
				base_type_info = findTypeByName(StringTable::getOrInternStringHandle(qualified_name_view));

				if (base_type_info != nullptr) {
					FLASH_LOG(Parser, Debug, "Found base class '", base_class_name,
							  "' as '", qualified_name_view, "' in current namespace context");
				}
			}
		}
	}
	return base_type_info;
}

ParseResult Parser::validateBaseClass(const TypeInfo& type, std::string_view name, const Token& token) {
	if (!type.isStruct()) {
		return ParseResult::error("Base class '" + std::string(name) + "' is not a struct/class", token);
	}
	if (type.getStructInfo() != nullptr && type.getStructInfo()->is_final) {
		return ParseResult::error("Cannot inherit from final class '" + std::string(name) + "'", token);
	}
	return ParseResult::success();
}

void Parser::registerBaseClass(const BaseClassSpecifier& base, StructDeclarationNode& declaration, StructTypeInfo& layout, const Token& token) {
	declaration.add_base_class(base.name, base.type_index, base.access, base.is_virtual, base.is_deferred);
	layout.addBaseClass(base.name, base.type_index, base.access, base.is_virtual, base.is_deferred);
	layout.base_classes.back().source_location = SourceLocation::fromToken(token);
}

ParseResult Parser::resolveAndAddBaseClass(BaseClassTarget base, StructDeclarationNode& declaration, StructTypeInfo& layout, AccessSpecifier access,
	bool is_virtual, const Token& token) {
	const TypeInfo* base_type_info = base.type != nullptr ? base.type : lookupBaseClassByName(base.name, token);
	if (base_type_info == nullptr) {
		if (parsing_template_depth_ == 0) {
			return ParseResult::error("Base class '" + std::string(base.name) + "' not found", token);
		}
		registerBaseClass({base.name, TypeIndex{}, access, is_virtual, 0, true}, declaration, layout, token);
		return ParseResult::success();
	}

	const bool template_parameter = base.type == nullptr && is_base_class_template_parameter(base.name);
	if (!base_type_info->isStruct()) {
		const TypeIndex underlying = canonicalize_type_alias(base_type_info->type_index_).resolvedTypeIndex();
		if (const TypeInfo* terminal = tryGetTypeInfo(underlying)) {
			base_type_info = terminal;
		}
	}

	if (base_type_info->isTemplateInstantiation() &&
		(!base_type_info->getStructInfo() || !base_type_info->getStructInfo()->sizeInBytes().is_set())) {
		if (!std::ranges::any_of(base_type_info->templateArgs(), templateArgInfoContainsDependentPlaceholder)) {
			std::vector<ASTNode> no_template_params;
			std::vector<TemplateTypeArg> no_template_args;
			std::vector<TemplateTypeArg> concrete_args = materializeTemplateArgs(*base_type_info, no_template_params, no_template_args);
			std::string_view concrete_base_name = buildQualifiedNameFromHandle(base_type_info->sourceNamespace(), base_type_info->baseTemplateName().view());
			AliasTemplateMaterializationResult materialized_base = materializeTemplateInstantiationForLookup(concrete_base_name, concrete_args);
			if (materialized_base.resolved_type_info != nullptr) {
				base_type_info = materialized_base.resolved_type_info;
			}
		}
	}

	const bool template_placeholder = base_type_info->isTemplateInstantiation() && base_type_info->getStructInfo() == nullptr;
	const bool dependent_alias = !template_placeholder && base_type_info->resolvedType() == TypeCategory::UserDefined &&
		(parsing_template_depth_ > 0 || !struct_parsing_context_stack_.empty());
	const bool deferred = template_parameter || dependent_alias;
	if (!deferred && !template_placeholder) {
		ParseResult validation = validateBaseClass(*base_type_info, base.name, token);
		if (validation.is_error()) {
			return validation;
		}
	}
	registerBaseClass({base.name, base_type_info->type_index_, access, is_virtual, 0, deferred}, declaration, layout, token);
	return ParseResult::success();
}

// Substitute template parameter in a type specification
// Handles complex transformations like const T& -> const int&, T* -> int*, etc.
TypeIndex Parser::substitute_template_parameter(const TypeSpecifierNode& original_type, std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args) {
	return substitute_template_parameter(original_type, template_params, template_args, false);
}

TypeIndex Parser::substitute_template_parameter(const TypeSpecifierNode& original_type, std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args, bool expand_direct_type_packs) {
	TypeCategory current_type = original_type.type();
	TypeIndex current_type_index = original_type.type_index();

	const bool is_dependent_type =
		current_type == TypeCategory::UserDefined ||
		current_type == TypeCategory::Struct ||
		current_type == TypeCategory::TypeAlias ||
		current_type == TypeCategory::Template;
	if (!is_dependent_type) {
		return current_type_index.withCategory(current_type);
	}

	std::string_view type_name;
	if (original_type.token().type() != Token::Type::Uninitialized && !original_type.token().value().empty()) {
		type_name = original_type.token().value();
	}

	auto lookupTypeInfoByName = [&](std::string_view name) -> const TypeInfo* {
		if (name.empty()) {
			return nullptr;
		}
		auto found_type = getTypesByNameMap().find(StringTable::getOrInternStringHandle(name));
		return found_type != getTypesByNameMap().end() ? found_type->second : nullptr;
	};
	auto assignResolvedType = [&](const TypeInfo& resolved_info) {
		current_type_index = resolved_info.registeredTypeIndex();
		current_type = resolved_info.typeEnum();
	};
	auto materializePlaceholderArgs = [&](const TypeInfo& placeholder_info) {
		StringHandle placeholder_owner_handle;
		if (placeholder_info.name().isValid()) {
			std::string_view placeholder_name = StringTable::getStringView(placeholder_info.name());
			if (const size_t owner_sep = placeholder_name.rfind("::");
				owner_sep != std::string_view::npos && owner_sep > 0) {
				placeholder_owner_handle = StringTable::getOrInternStringHandle(
					placeholder_name.substr(0, owner_sep));
			}
		}
		if (!placeholder_owner_handle.isValid()) {
			if (!struct_parsing_context_stack_.empty()) {
				placeholder_owner_handle = StringTable::getOrInternStringHandle(
					struct_parsing_context_stack_.back().struct_name);
			} else if (!member_function_context_stack_.empty()) {
				placeholder_owner_handle = member_function_context_stack_.back().struct_name;
			}
		}
		return materializeTemplateArgs(placeholder_info, template_params, template_args,
			[this, placeholder_owner_handle](const ASTNode& expr, std::span<const ASTNode> params, std::span<const TemplateTypeArg> args) {
				TemplateParameterVector typed_params;
				typed_params.reserve(params.size());
				for (const ASTNode& param_node : params) {
					if (const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(param_node);
						typed_param != nullptr) {
						typed_params.push_back(*typed_param);
					}
				}
				return this->evaluateDependentNTTPExpression(
					expr,
					std::span<const TemplateParameterNode>(typed_params.data(), typed_params.size()),
					args,
					placeholder_owner_handle);
			});
	};
	auto rebindConcretePlaceholderArgsByTypeName = [&](std::vector<TemplateTypeArg>& concrete_args) {
		for (TemplateTypeArg& concrete_arg : concrete_args) {
			if (concrete_arg.is_value || concrete_arg.dependent_name.isValid() ||
				!is_struct_type(concrete_arg.category())) {
				continue;
			}

			const TypeInfo* arg_type_info = tryGetTypeInfo(concrete_arg.type_index);
			if (arg_type_info == nullptr) {
				continue;
			}

			const std::string_view arg_type_name = StringTable::getStringView(arg_type_info->name());
			bool rebound_arg = false;
			forEachNonPackTemplateParamArgBinding(
				template_params,
				template_args,
				[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
					if (rebound_arg || template_param.name() != arg_type_name) {
						return;
					}
					concrete_arg = rebindDependentTemplateTypeArg(template_arg, concrete_arg);
					rebound_arg = true;
				});
		}
	};
	std::optional<ExpressionSubstitutor> lockstep_substitutor;
	auto expandStoredPack = [&](const TypeInfo::TemplateArgInfo& arg_info) -> std::optional<TemplateArgumentVector> {
		if (!lockstep_substitutor.has_value()) {
			if (current_grouped_template_environment_ != nullptr && !current_grouped_template_environment_->bindings.empty()) {
				lockstep_substitutor.emplace(*current_grouped_template_environment_, *this);
			} else {
				TemplateInstantiationContext context;
				populateTemplateInstantiationContext(context, template_params, template_args, nullptr,
					currentTemplateSubstitutionFailurePolicy());
				lockstep_substitutor.emplace(context, *this);
			}
		}
		const bool grouped_bindings = current_grouped_template_environment_ != nullptr && !current_grouped_template_environment_->bindings.empty();
		return lockstep_substitutor->tryExpandStoredPack(arg_info, grouped_bindings);
	};
	auto materializeConcretePlaceholderArgsBase = [&](const TypeInfo& placeholder_info) {
		// Prefer folding `Owner::static_member` NTTP markers before generic
		// dependent-expression evaluation. Re-evaluating a stale MemberAccess
		// against the wrong owner often "succeeds" as 0 and clears dependence,
		// which then selects conditional_t's false branch.
		std::vector<TemplateTypeArg> concrete_args;
		concrete_args.reserve(placeholder_info.templateArgs().size());
		StringHandle placeholder_owner_handle;
		if (placeholder_info.name().isValid()) {
			std::string_view placeholder_name = StringTable::getStringView(placeholder_info.name());
			if (const size_t owner_sep = placeholder_name.rfind("::");
				owner_sep != std::string_view::npos && owner_sep > 0) {
				placeholder_owner_handle = StringTable::getOrInternStringHandle(
					placeholder_name.substr(0, owner_sep));
			}
		}
		if (!placeholder_owner_handle.isValid()) {
			if (!struct_parsing_context_stack_.empty()) {
				placeholder_owner_handle = StringTable::getOrInternStringHandle(
					struct_parsing_context_stack_.back().struct_name);
			} else if (!member_function_context_stack_.empty()) {
				placeholder_owner_handle = member_function_context_stack_.back().struct_name;
			}
		}
		auto eval_dependent_expr =
			[this, placeholder_owner_handle](
				const ASTNode& expr,
				std::span<const ASTNode> params,
				std::span<const TemplateTypeArg> args) -> std::optional<TemplateTypeArg> {
				TemplateParameterVector typed_params;
				typed_params.reserve(params.size());
				for (const ASTNode& param_node : params) {
					if (const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(param_node);
						typed_param != nullptr) {
						typed_params.push_back(*typed_param);
					}
				}
				return this->evaluateDependentNTTPExpression(
					expr,
					std::span<const TemplateParameterNode>(typed_params.data(), typed_params.size()),
					args,
					placeholder_owner_handle);
			};
		for (const TypeInfo::TemplateArgInfo& arg_info : placeholder_info.templateArgs()) {
			// Value packs must expand even when direct type-pack substitution is disabled.
			if (arg_info.is_pack && (arg_info.is_value || (expand_direct_type_packs && current_grouped_template_environment_ != nullptr))) {
				if (std::optional<TemplateArgumentVector> expanded = expandStoredPack(arg_info)) {
					for (TemplateTypeArg& element : *expanded) concrete_args.push_back(std::move(element));
					continue;
				}
				TemplateTypeArg unresolved = toTemplateTypeArg(arg_info);
				unresolved.is_dependent = true;
				concrete_args.push_back(std::move(unresolved));
				continue;
			}
			if (expand_direct_type_packs && appendDirectTypePackExpansion(concrete_args, arg_info, template_params, template_args)) continue;
			if (arg_info.is_pack && !arg_info.is_value && arg_info.type_index.is_valid()) {
				const TypeInfo* pattern_info = tryGetTypeInfo(arg_info.type_index);
				if (pattern_info != nullptr && pattern_info->isTemplateInstantiation()) {

					if (std::optional<TemplateArgumentVector> expanded = expandStoredPack(arg_info)) {
						for (TemplateTypeArg& expanded_arg : *expanded) {
							concrete_args.push_back(std::move(expanded_arg));
						}
						continue;
					}
					TemplateTypeArg unresolved = toTemplateTypeArg(arg_info);
					unresolved.is_dependent = true;
					concrete_args.push_back(std::move(unresolved));
					continue;
				}
			}
			if (expand_direct_type_packs && arg_info.is_pack && !arg_info.is_value) {
				TemplateTypeArg unresolved = toTemplateTypeArg(arg_info);
				unresolved.is_dependent = true;
				concrete_args.push_back(std::move(unresolved));
				continue;
			}
			TemplateTypeArg preliminary = toTemplateTypeArg(arg_info);
			if (preliminary.is_value && preliminary.dependent_name.isValid()) {
				std::string_view dependent_name_view =
					StringTable::getStringView(preliminary.dependent_name);
				if (dependent_name_view.find("::") != std::string_view::npos) {
					if (std::optional<TemplateTypeArg> folded =
							tryFoldDependentQualifiedStaticMemberNTTP(
								preliminary.dependent_name,
								template_params,
								template_args);
						folded.has_value()) {
						concrete_args.push_back(*folded);
						continue;
					}
					// Keep the dependent Owner::member marker. Falling through to
					// generic expression evaluation often "succeeds" as 0 against a
					// still-dependent owner and wrongly selects conditional_t's false
					// branch.
					preliminary.is_dependent = true;
					concrete_args.push_back(std::move(preliminary));
					continue;
				}
			}
			concrete_args.push_back(
				materializeTemplateArg(
					arg_info,
					template_params,
					template_args,
					eval_dependent_expr));
		}
		rebindConcretePlaceholderArgsByTypeName(concrete_args);
		return concrete_args;
	};
	auto extractPlaceholderMemberChain = [&](std::string_view placeholder_name) -> std::string_view {
		if (size_t chain_start = placeholder_name.find(">::"); chain_start != std::string_view::npos) {
			return placeholder_name.substr(chain_start + 3);
		}
		return {};
	};
	auto areTemplateArgsConcrete = [&](std::span<const TemplateTypeArg> args) {
		for (const TemplateTypeArg& arg : args) {
			if (arg.is_dependent || arg.dependent_name.isValid() || arg.dependent_expr.has_value()) {
				return false;
			}
			if (arg.is_value || !arg.type_index.is_valid()) {
				continue;
			}
			const TypeInfo* arg_type_info = tryGetTypeInfo(arg.type_index);
			if (arg_type_info &&
				(arg_type_info->is_incomplete_instantiation_ ||
				 (arg_type_info->isTemplateInstantiation() && arg_type_info->getStructInfo() == nullptr))) {
				return false;
			}
		}
		return true;
	};
	auto resolveConcreteInstantiatedMemberChain =
		[&](std::string_view base_template_name,
			std::span<const TemplateTypeArg> concrete_args,
			std::string_view member_chain) -> const TypeInfo* {
		if (base_template_name.empty() || !areTemplateArgsConcrete(concrete_args)) {
			return nullptr;
		}
		const auto resolve_chain = [&]() -> const TypeInfo* {
			AliasTemplateMaterializationResult materialized_base =
				resolveCanonicalInstantiatedOwnerForLookup(base_template_name, concrete_args);
			if (materialized_base.instantiated_name.empty()) {
				if (materialized_base.resolved_type_info == nullptr) {
					return nullptr;
				}
				materialized_base.instantiated_name =
					StringTable::getStringView(materialized_base.resolved_type_info->name());
			}
			if (member_chain.empty()) {
				if (materialized_base.resolved_type_info != nullptr) {
					return materialized_base.resolved_type_info;
				}
				return findTypeByName(
					StringTable::getOrInternStringHandle(materialized_base.instantiated_name));
			}
			if (const TypeInfo* qualified_member_type = lookupTypeInfoByName(
					StringBuilder()
						.append(materialized_base.instantiated_name)
						.append("::")
						.append(member_chain)
						.commit());
				qualified_member_type != nullptr) {
				return qualified_member_type;
			}

			return resolveBaseClassMemberTypeChain(
				materialized_base.instantiated_name,
				buildQualifiedTypeMemberChain(member_chain));
		};
		bool has_published_override = false;
		PublishedTemplateLookupOverride published_override{};
		forEachNonPackTemplateParamArgBinding(
			template_params,
			template_args,
			[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
				if (has_published_override ||
					template_param.kind() != TemplateParameterKind::Template ||
					template_param.name() != base_template_name ||
					!template_arg.is_template_template_arg ||
					!template_arg.template_decl_id ||
					!template_arg.template_name_handle.isValid()) {
					return;
				}
				has_published_override = true;
				published_override = PublishedTemplateLookupOverride{
					template_arg.template_name_handle,
					template_arg.template_decl_id};
			});
		if (has_published_override) {
			FlashCpp::ScopedStateCopy guard(published_template_lookup_override_);
			published_template_lookup_override_ = published_override;
			return resolve_chain();
		}
		return resolve_chain();
	};
	// Gray-set (DFS in-progress set) for cycle detection in the placeholder arg
	// graph.  A TypeIndex is present while we are actively recursing into it.
	// On exit we erase it, so a TypeIndex that appears in two independent
	// branches of a DAG (e.g. Pair<T,T> where T is a placeholder) is resolved
	// correctly for both occurrences; only a genuine back-edge (the same node
	// encountered while it is already on the current stack) is blocked.
	std::unordered_set<TypeIndex> in_progress_placeholder_types;
	auto resolveConcreteTemplateArgPlaceholders =
		[&](const auto& self, TemplateTypeArg& concrete_arg) -> void {
			if (concrete_arg.is_value || !concrete_arg.type_index.is_valid()) {
				return;
			}

			const TypeInfo* arg_type_info = tryGetTypeInfo(concrete_arg.type_index);
			if (arg_type_info == nullptr || !arg_type_info->isTemplateInstantiation()) {
				return;
			}

			// Cycle break: if this placeholder is already on the current recursion
			// stack (i.e. we are about to recurse into a type we're already
			// resolving higher up), bail out to prevent infinite recursion.
			auto [inserted_it, inserted] = in_progress_placeholder_types.insert(concrete_arg.type_index);
			if (!inserted) {
				return;
			}
			// RAII: always remove from the in-progress set when we leave, so
			// sibling / subsequent calls for the same TypeIndex are not blocked.
			struct GrayGuard {
				std::unordered_set<TypeIndex>& set;
				TypeIndex key;
				~GrayGuard() { set.erase(key); }
			} gray_guard{in_progress_placeholder_types, concrete_arg.type_index};

			std::vector<TemplateTypeArg> nested_args = materializeConcretePlaceholderArgsBase(*arg_type_info);
			for (TemplateTypeArg& nested_arg : nested_args) {
				self(self, nested_arg);
			}

			// Alias-template placeholders are not necessarily backed by a materialized
			// TypeInfo node for the substituted type.  For aliases whose type-id is a
			// dependent type-specifier such as `using identity_t = T` or
			// `using add_pointer_t = T*`, C++ substitution composes the alias target's
			// cv/ref/pointer metadata with the substituted template argument.  Preserve
			// that rich TemplateTypeArg here before falling back to TypeIndex-only
			// materialization, which cannot represent `int*` distinct from `int`.
			StringHandle alias_template_name = gNamespaceRegistry.buildQualifiedIdentifier(
				arg_type_info->sourceNamespace(),
				arg_type_info->baseTemplateName());
			TemplateNameLookupResult alias_template_lookup = gTemplateRegistry.lookupTemplateName(
				buildTemplateNameLookupRequest(
					alias_template_name,
					TemplateNameLookupKind::Qualified,
					false));
			if (!alias_template_lookup.hasAliasTemplate()) {
				alias_template_lookup = gTemplateRegistry.lookupTemplateName(
					buildTemplateNameLookupRequest(
						arg_type_info->baseTemplateName(),
						TemplateNameLookupKind::Ordinary,
						false));
			}
			std::optional<ASTNode> alias_template_entry =
				alias_template_lookup.firstDeclarationOfKind(TemplateDeclarationKind::AliasTemplate);
			if (alias_template_entry.has_value() && alias_template_entry->is<TemplateAliasNode>()) {
				const TemplateAliasNode& alias_node = alias_template_entry->as<TemplateAliasNode>();
				if (std::optional<TemplateTypeArg> rebound_arg =
						tryRebindAliasTargetTemplateArg(alias_node, nested_args);
					rebound_arg.has_value()) {
					concrete_arg = *rebound_arg;
					return;
				}
			}

			const TypeInfo* resolved_arg_type = resolveConcreteInstantiatedMemberChain(
				StringTable::getStringView(alias_template_name),
				nested_args,
				extractPlaceholderMemberChain(StringTable::getStringView(arg_type_info->name())));
			if (resolved_arg_type == nullptr) {
				return;
			}

			concrete_arg.type_index = resolved_arg_type->registeredTypeIndex();
			concrete_arg.setCategory(resolved_arg_type->typeEnum());
			concrete_arg.dependent_name = {};
			concrete_arg.dependent_expr = std::nullopt;
			concrete_arg.is_dependent = false;
		};
	auto materializeConcretePlaceholderArgs = [&](const TypeInfo& placeholder_info) {
		std::vector<TemplateTypeArg> concrete_args = materializeConcretePlaceholderArgsBase(placeholder_info);
		for (TemplateTypeArg& concrete_arg : concrete_args) {
			resolveConcreteTemplateArgPlaceholders(resolveConcreteTemplateArgPlaceholders, concrete_arg);
		}
		return concrete_args;
	};
	auto tryResolveConcreteTemplatePlaceholder = [&]() -> bool {
		const TypeInfo* placeholder_info = tryGetTypeInfo(current_type_index);
		if (placeholder_info != nullptr && !placeholder_info->isTemplateInstantiation()) {
			const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
				placeholder_info->registeredTypeIndex().withCategory(
					placeholder_info->typeEnum()));
			if (resolved_alias.terminal_type_info != nullptr) {
				placeholder_info = resolved_alias.terminal_type_info;
			}
		}
		if (placeholder_info == nullptr || !placeholder_info->isTemplateInstantiation()) {
			return false;
		}

		const std::string_view placeholder_name = StringTable::getStringView(placeholder_info->name());
		const std::string_view base_template_name = buildQualifiedNameFromHandle(
			placeholder_info->sourceNamespace(), StringTable::getStringView(placeholder_info->baseTemplateName()));
		for (const TemplateParameterNode& template_param : template_params) {
			if (template_param.kind() == TemplateParameterKind::Template &&
				template_param.name() == base_template_name) {
				return false;
			}
		}

		std::vector<TemplateTypeArg> concrete_args = materializeConcretePlaceholderArgs(*placeholder_info);
		if (!areTemplateArgsConcrete(concrete_args)) {
			return false;
		}
		AliasTemplateMaterializationResult materialized_alias =
			materializeAliasTemplateInstantiation(
				base_template_name,
				concrete_args);
		if ((materialized_alias.resolved_type_info == nullptr ||
			 materialized_alias.instantiated_name.empty()) &&
			placeholder_info->baseTemplateName().isValid() &&
			base_template_name !=
				StringTable::getStringView(placeholder_info->baseTemplateName())) {
			materialized_alias =
				materializeAliasTemplateInstantiation(
					StringTable::getStringView(placeholder_info->baseTemplateName()),
					concrete_args);
		}
		if (materialized_alias.resolved_type_info != nullptr) {
			assignResolvedType(*materialized_alias.resolved_type_info);
			FLASH_LOG_FORMAT(
				Templates,
				Debug,
				"Resolved alias-template placeholder '{}' -> '{}'",
				StringTable::getStringView(placeholder_info->name()),
				StringTable::getStringView(materialized_alias.resolved_type_info->name()));
			return true;
		}
		const TypeInfo* instantiated_type_info = resolveConcreteInstantiatedMemberChain(
			base_template_name,
			concrete_args,
			extractPlaceholderMemberChain(placeholder_name));
		if (!instantiated_type_info) {
			return false;
		}

		const std::string_view instantiated_name = StringTable::getStringView(instantiated_type_info->name());
		assignResolvedType(*instantiated_type_info);
		FLASH_LOG_FORMAT(Templates, Debug, "Resolved template placeholder '{}' -> '{}'",
						 StringTable::getStringView(placeholder_info->name()), instantiated_name);
		return true;
	};
	auto tryResolveDeferredDecltypePlaceholder = [&]() -> bool {
		const TypeInfo* placeholder_info = tryGetTypeInfo(current_type_index);
		if (placeholder_info == nullptr ||
			placeholder_info->deferredDecltypeExpression() == nullptr) {
			return false;
		}

		TemplateInstantiationContext substitution_context =
			buildTemplateInstantiationContext(
				template_params,
				template_args,
				nullptr,
				currentTemplateSubstitutionFailurePolicy());
		ExpressionSubstitutor substitutor(substitution_context, *this);
		ASTNode substituted_expr =
			substitutor.substitute(*placeholder_info->deferredDecltypeExpression());
		auto resolved_type_spec = get_expression_type(substituted_expr);
		if (!resolved_type_spec.has_value()) {
			return false;
		}

		if (const TypeInfo* resolved_type_info =
				tryGetTypeInfo(resolved_type_spec->type_index());
			resolved_type_info != nullptr) {
			assignResolvedType(*resolved_type_info);
			return true;
		}

		TypeIndex native_index = nativeTypeIndex(resolved_type_spec->type());
		if (native_index.is_valid()) {
			current_type = resolved_type_spec->type();
			current_type_index =
				native_index.withCategory(resolved_type_spec->type());
			return true;
		}
		return false;
	};

	bool token_names_template_parameter = false;
	if (!type_name.empty()) {
		for (const TemplateParameterNode& template_param : template_params) {
			if (template_param.kind() == TemplateParameterKind::Type &&
				template_param.name() == type_name) {
				token_names_template_parameter = true;
				break;
			}
		}
	}

	if (const TypeInfo* indexed_type_info = tryGetTypeInfo(current_type_index)) {
		if (!token_names_template_parameter) {
			type_name = StringTable::getStringView(indexed_type_info->name());
		}
		FLASH_LOG(Templates, Trace, "substitute_template_parameter: type_index=", current_type_index,
				  ", type_name='", type_name, "', underlying_type=", static_cast<int>(indexed_type_info->typeEnum()),
				  ", underlying_type_index=", indexed_type_info->type_index_);
	} else if (!type_name.empty()) {
		if (const TypeInfo* token_type_info = lookupTypeInfoByName(type_name)) {
			assignResolvedType(*token_type_info);
		}
		FLASH_LOG(Templates, Trace, "substitute_template_parameter: using token name '", type_name, "' (type_index=", current_type_index, " is placeholder)");
	}

	if (type_name.empty()) {
		return current_type_index.withCategory(current_type);
	}

	if (tryResolveDeferredDecltypePlaceholder()) {
		return current_type_index.withCategory(current_type);
	}

	if (const TypeInfo* indexed_type_info = tryGetTypeInfo(current_type_index);
		indexed_type_info != nullptr &&
		indexed_type_info->isDependentMemberType() &&
		indexed_type_info->hasDependentQualifiedName()) {
		const TypeInfo::DependentQualifiedNameRecord* dependent_name =
			indexed_type_info->dependentQualifiedName();
		auto materializeRecordArgs =
			[&](std::span<const TypeInfo::TemplateArgInfo> stored_args) {
			std::vector<TemplateTypeArg> materialized_args;
			materialized_args.reserve(stored_args.size());
			for (const TypeInfo::TemplateArgInfo& stored_arg : stored_args) {
				TemplateTypeArg arg = toTemplateTypeArg(stored_arg);
				if (arg.dependent_name.isValid()) {
					forEachNonPackTemplateParamArgBinding(
						template_params,
						template_args,
						[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
							if (template_param.nameHandle() == arg.dependent_name) {
								arg = rebindDependentTemplateTypeArg(template_arg, arg);
							}
						});
				}
				materialized_args.push_back(std::move(arg));
			}
			return materialized_args;
		};
		StringHandle resolved_owner_template_handle{};
		TemplateDeclId resolved_owner_template_primary{};
		auto resolveTemplateTemplateOwnerName =
			[&](std::string_view dependent_owner_name) -> std::string_view {
			std::string_view resolved_owner_name = dependent_owner_name;
			bool owner_name_resolved = false;
			forEachNonPackTemplateParamArgBinding(
				template_params,
				template_args,
				[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
					if (owner_name_resolved ||
						template_param.name() != dependent_owner_name ||
						!template_arg.is_template_template_arg ||
						!template_arg.template_name_handle.isValid()) {
						return;
					}
					resolved_owner_name =
						StringTable::getStringView(template_arg.template_name_handle);
					resolved_owner_template_handle = template_arg.template_name_handle;
					resolved_owner_template_primary = template_arg.template_decl_id;
					owner_name_resolved = true;
				});
			return resolved_owner_name;
		};
		std::string_view owner_name = StringTable::getStringView(dependent_name->owner_name);
		std::string_view materialized_owner_name;
		switch (dependent_name->owner_kind) {
		case TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation:
			if (dependent_name->owner_type.is_valid()) {
				if (const TypeInfo* owner_type_info = tryGetTypeInfo(dependent_name->owner_type)) {
					materialized_owner_name = StringTable::getStringView(owner_type_info->name());
				}
			}
			break;
		case TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter:
			if (dependent_name->owner_template_arguments.empty()) {
				forEachNonPackTemplateParamArgBinding(
					template_params,
					template_args,
					[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
						if (!materialized_owner_name.empty() || template_param.name() != owner_name) {
							return;
						}
						if (const TypeInfo* owner_type_info = tryGetTypeInfo(template_arg.type_index)) {
							materialized_owner_name = StringTable::getStringView(owner_type_info->name());
						}
					});
				break;
			}
			[[fallthrough]];
		case TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation:
		case TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization: {
			std::vector<TemplateTypeArg> owner_args =
				materializeRecordArgs(dependent_name->owner_template_arguments);
			if (areTemplateArgsConcrete(owner_args)) {
				const std::string_view resolved_owner_name =
					resolveTemplateTemplateOwnerName(owner_name);
				const auto resolve_owner = [&]() -> const TypeInfo* {
					return resolveConcreteInstantiatedMemberChain(resolved_owner_name, owner_args, {});
				};
				const TypeInfo* owner_type = nullptr;
				if (resolved_owner_template_primary && resolved_owner_template_handle.isValid()) {
					FlashCpp::ScopedStateCopy guard(published_template_lookup_override_);
					published_template_lookup_override_ = PublishedTemplateLookupOverride{
						resolved_owner_template_handle,
						resolved_owner_template_primary};
					owner_type = resolve_owner();
				} else {
					owner_type = resolve_owner();
				}
				if (owner_type != nullptr) {
					materialized_owner_name = StringTable::getStringView(owner_type->name());
				}
			}
			break;
		}
		}
		if (!materialized_owner_name.empty()) {
			std::vector<QualifiedTypeMemberAccess> member_type_chain;
			member_type_chain.reserve(dependent_name->member_chain.size());
			bool member_args_concrete = true;
			for (const auto& member_record : dependent_name->member_chain) {
				QualifiedTypeMemberAccess member_access;
				member_access.member_name = member_record.name;
				if (member_record.has_template_arguments) {
					std::vector<TemplateTypeArg> member_args =
						materializeRecordArgs(member_record.template_arguments);
					if (!areTemplateArgsConcrete(member_args)) {
						member_args_concrete = false;
						break;
					}
					member_access.has_template_arguments = true;
					member_access.template_arguments =
						&gChunkedAnyStorage.emplace_back<std::vector<TemplateTypeArg>>(std::move(member_args));
				}
				member_type_chain.push_back(std::move(member_access));
			}
			if (member_args_concrete) {
				if (const TypeInfo* resolved_member =
						resolveBaseClassMemberTypeChain(materialized_owner_name, member_type_chain)) {
					assignResolvedType(*resolved_member);
					return current_type_index.withCategory(current_type);
				}
			}
		}
	}

	if (isEncodedUnderlyingTypeIntrinsic(type_name)) {
		std::string_view underlying_arg_name = extractEncodedUnderlyingTypeArgument(type_name);
		bool resolved_underlying_type = false;
		forEachNonPackTemplateParamArgBinding(
			template_params,
			template_args,
			[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t binding_index) {
				(void)binding_index;
				if (resolved_underlying_type ||
					template_param.kind() != TemplateParameterKind::Type ||
					template_param.name() != underlying_arg_name ||
					!template_arg.isTypeArgument()) {
					return;
				}

				const TypeInfo* arg_type_info = tryGetTypeInfo(template_arg.type_index);
				const EnumTypeInfo* enum_info = arg_type_info ? arg_type_info->getEnumInfo() : nullptr;
				if (!enum_info) {
					return;
				}

				current_type = enum_info->underlying_type;
				current_type_index = nativeTypeIndex(current_type);
				if (!current_type_index.is_valid()) {
					current_type_index = TypeIndex{0, current_type};
				}
				resolved_underlying_type = true;
			});
		if (resolved_underlying_type) {
			return current_type_index.withCategory(current_type);
		}
	}

	bool substitution_applied = false;
	forEachNonPackTemplateParamArgBinding(
		template_params,
		template_args,
		[&](const TemplateParameterNode& template_param, const TemplateTypeArg& template_arg, size_t) {
			if (template_param.kind() == TemplateParameterKind::Template &&
				template_arg.is_template_template_arg &&
				template_arg.template_name_handle.isValid()) {
				if (const TypeInfo* placeholder_info = tryGetTypeInfo(current_type_index);
					placeholder_info && placeholder_info->isTemplateInstantiation()) {
					std::string_view placeholder_base_name =
						StringTable::getStringView(placeholder_info->baseTemplateName());
					if (placeholder_base_name == template_param.name()) {
						std::vector<TemplateTypeArg> concrete_args =
							materializeConcretePlaceholderArgs(*placeholder_info);
						const auto resolve_ttp_placeholder = [&]() -> const TypeInfo* {
							return resolveConcreteInstantiatedMemberChain(
								StringTable::getStringView(template_arg.template_name_handle),
								concrete_args,
								extractPlaceholderMemberChain(StringTable::getStringView(placeholder_info->name())));
						};
						const TypeInfo* instantiated_type_info = nullptr;
						if (template_arg.template_decl_id && template_arg.template_name_handle.isValid()) {
							FlashCpp::ScopedStateCopy guard(published_template_lookup_override_);
							published_template_lookup_override_ = PublishedTemplateLookupOverride{
								template_arg.template_name_handle,
								template_arg.template_decl_id};
							instantiated_type_info = resolve_ttp_placeholder();
						} else {
							instantiated_type_info = resolve_ttp_placeholder();
						}
						if (instantiated_type_info != nullptr) {
							assignResolvedType(*instantiated_type_info);
							substitution_applied = true;
						}
					}
				}
				return;
			}
			if (substitution_applied || template_param.name() != type_name) {
				return;
			}
			current_type = template_arg.typeEnum();
			current_type_index = template_arg.type_index;
			substitution_applied = true;
		});
	if (substitution_applied) {
		tryResolveConcreteTemplatePlaceholder();
	} else if (type_name.find("::") == std::string_view::npos) {
		substitution_applied = tryResolveConcreteTemplatePlaceholder();
	}

	if (!substitution_applied && type_name.find("::") != std::string_view::npos) {
		const size_t separator_pos = type_name.rfind("::");
		const std::string_view base_name = type_name.substr(0, separator_pos);
		const std::string_view member_name = type_name.substr(separator_pos + 2);
		const TypeInfo* current_placeholder_info = tryGetTypeInfo(current_type_index);
		auto lookupQualifiedMemberType = [&](std::string_view owner_name) -> const TypeInfo* {
			return lookupTypeInfoByName(StringBuilder().append(owner_name).append("::").append(member_name).commit());
		};

		const TypeInfo* direct_member_type = lookupQualifiedMemberType(base_name);
		const bool is_unresolved_self_placeholder =
			direct_member_type &&
			direct_member_type == current_placeholder_info &&
			direct_member_type->is_incomplete_instantiation_;
		if (direct_member_type && !is_unresolved_self_placeholder) {
			assignResolvedType(*direct_member_type);
			substitution_applied = true;
		} else if (is_unresolved_self_placeholder &&
				   current_placeholder_info &&
				   current_placeholder_info->isTemplateInstantiation() &&
				   // Dependent member-template placeholders are encoded as `Name<k args>`;
				   // checking for '<' is sufficient here because this branch only handles
				   // those synthesized placeholder names, not raw source tokens.
				   member_name.find('<') != std::string_view::npos) {
			substitution_applied = tryResolveConcreteTemplatePlaceholder();
		} else if (const TypeInfo* placeholder_info = tryGetTypeInfo(current_type_index);
				   placeholder_info && placeholder_info->isTemplateInstantiation()) {
			const std::string_view base_template_name = buildQualifiedNameFromHandle(
				placeholder_info->sourceNamespace(), StringTable::getStringView(placeholder_info->baseTemplateName()));
			std::vector<TemplateTypeArg> concrete_args = materializePlaceholderArgs(*placeholder_info);
			if (const TypeInfo* instantiated_member_type =
					resolveConcreteInstantiatedMemberChain(
						base_template_name,
						concrete_args,
						member_name);
				instantiated_member_type != nullptr) {
				assignResolvedType(*instantiated_member_type);
				substitution_applied = true;
			}
		}
	}

	if (!substitution_applied && type_name.find('_') != std::string_view::npos) {
		forEachNonPackTemplateParamArgBinding(
			template_params,
			template_args,
			[&](const TemplateParameterNode& template_param, const TemplateTypeArg&, size_t) {
				if (substitution_applied) {
					return;
				}

				const std::string_view param_name = template_param.name();
				const size_t param_pos = type_name.rfind(param_name);
				if (param_pos == std::string_view::npos || param_pos == 0 || type_name[param_pos - 1] != '_' ||
					param_pos + param_name.size() != type_name.size()) {
					return;
				}

				const std::string_view base_template_name = type_name.substr(0, param_pos - 1);
				FLASH_LOG(Templates, Trace, "substitute_template_parameter: '", type_name,
						  "' is a dependent placeholder for template '", base_template_name, "' - instantiating with concrete args");

				std::vector<TemplateTypeArg> concrete_args(template_args.begin(), template_args.end());
				if (!areTemplateArgsConcrete(concrete_args)) {
					return;
				}

				AliasTemplateMaterializationResult materialized_type =
					materializeTemplateInstantiationForLookup(base_template_name, concrete_args);
				if (const TypeInfo* resolved_type_info = materialized_type.resolved_type_info) {
					assignResolvedType(*resolved_type_info);
					substitution_applied = true;
					FLASH_LOG(Templates, Trace, "  Resolved to '", materialized_type.instantiated_name, "' (type_index=", current_type_index, ")");
				}
			});
	}

	if (!substitution_applied) {
		const TypeInfo* alias_info = tryGetTypeInfo(current_type_index);
		if (alias_info &&
			alias_info->resolvedType() == TypeCategory::UserDefined &&
			alias_info->type_index_ != current_type_index) {
			if (const TypeInfo* alias_target_info = tryGetTypeInfo(alias_info->type_index_)) {
				const std::string_view alias_target_name = StringTable::getStringView(alias_target_info->name());
				for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
					const TemplateParameterNode& template_param = template_params[i];
					if (template_param.name() == alias_target_name) {
						const TemplateTypeArg& template_arg = template_args[i];
						current_type = template_arg.typeEnum();
						current_type_index = template_arg.type_index;
						FLASH_LOG(Templates, Trace, "Substituted type alias '", type_name,
								  "' (which refers to template param '", alias_target_name, "') with type=", static_cast<int>(current_type));
						substitution_applied = true;
						break;
					}
				}
			}
		}
	}

	if (!substitution_applied) {
		const TypeInfo* placeholder_info = tryGetTypeInfo(current_type_index);
		if (placeholder_info && placeholder_info->isTemplateInstantiation()) {
			const std::string_view base_template_name = buildQualifiedNameFromHandle(
				placeholder_info->sourceNamespace(), StringTable::getStringView(placeholder_info->baseTemplateName()));
			for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
				const TemplateParameterNode& template_param = template_params[i];
				if (template_param.kind() != TemplateParameterKind::Template ||
					template_param.name() != base_template_name) {
					continue;
				}

				const TemplateTypeArg& concrete_template_arg = template_args[i];
				const TypeInfo* concrete_template_info = tryGetTypeInfo(concrete_template_arg.type_index);
				if (!concrete_template_info) {
					break;
				}

				const std::string_view concrete_template_name = StringTable::getStringView(concrete_template_info->name());
				std::vector<TemplateTypeArg> concrete_args = materializeConcretePlaceholderArgs(*placeholder_info);
				if (!areTemplateArgsConcrete(concrete_args)) {
					break;
				}
				const TypeInfo* instantiated_type_info = resolveConcreteInstantiatedMemberChain(
					concrete_template_name,
					concrete_args,
					extractPlaceholderMemberChain(type_name));
				if (instantiated_type_info != nullptr) {
					assignResolvedType(*instantiated_type_info);
					substitution_applied = true;
					FLASH_LOG_FORMAT(Templates, Trace, "Resolved template-template placeholder '{}' -> '{}' via concrete template '{}'",
									 base_template_name,
									 StringTable::getStringView(instantiated_type_info->name()),
									 concrete_template_name);
				}
				break;
			}
		}
	}

	return current_type_index.withCategory(current_type);
}



// Lookup symbol with template parameter checking
std::optional<ASTNode> Parser::lookup_symbol_with_template_check(StringHandle identifier) {
	// First check if it's a template parameter using the new method
	if (isTemplateBodyWithActiveParameters()) {
		return gSymbolTable.lookup(identifier, gSymbolTable.get_current_scope_handle(), &currentTemplateParamNames());
	}

	// Otherwise, do normal symbol lookup
	return gSymbolTable.lookup(identifier);
}

std::optional<TypeSpecifierNode> Parser::deduce_lambda_return_type(const LambdaExpressionNode& lambda) {
	if (lambda.return_type().has_value() && lambda.return_type()->is<TypeSpecifierNode>()) {
		return lambda.return_type()->as<TypeSpecifierNode>();
	}

	std::optional<TypeSpecifierNode> deduced_type;
	bool has_incompatible_return = false;
	std::optional<Token> first_incompatible_return_token;

	auto recordReturnType = [&](const ASTNode& expr, const Token& return_token) {
		auto type_opt = get_expression_type(expr);
		if (type_opt.has_value()) {
			if (!deduced_type.has_value()) {
				deduced_type = *type_opt;
			} else if (!are_types_compatible(*deduced_type, *type_opt)) {
				has_incompatible_return = true;
				if (!first_incompatible_return_token.has_value()) {
					first_incompatible_return_token = return_token;
				}
			}
		}
	};

	auto traverse_returns = [&](const ASTNode& node, const auto& recurse_fn) -> void {
		if (node.is<ReturnStatementNode>()) {
			const auto& ret = node.as<ReturnStatementNode>();
			if (ret.expression().has_value()) {
				recordReturnType(*ret.expression(), ret.return_token());
			}
		} else if (node.is<BlockNode>()) {
			const auto& block = node.as<BlockNode>();
			block.get_statements().visit([&](const ASTNode& stmt) {
				recurse_fn(stmt, recurse_fn);
			});
		} else if (node.is<IfStatementNode>()) {
			const auto& if_stmt = node.as<IfStatementNode>();
			recurse_fn(if_stmt.get_then_statement(), recurse_fn);
			if (if_stmt.get_else_statement().has_value()) {
				recurse_fn(*if_stmt.get_else_statement(), recurse_fn);
			}
		} else if (node.is<ForStatementNode>()) {
			const auto& for_stmt = node.as<ForStatementNode>();
			recurse_fn(for_stmt.get_body_statement(), recurse_fn);
		} else if (node.is<WhileStatementNode>()) {
			const auto& while_stmt = node.as<WhileStatementNode>();
			recurse_fn(while_stmt.get_body_statement(), recurse_fn);
		} else if (node.is<DoWhileStatementNode>()) {
			const auto& do_while = node.as<DoWhileStatementNode>();
			recurse_fn(do_while.get_body_statement(), recurse_fn);
		} else if (node.is<SwitchStatementNode>()) {
			const auto& switch_stmt = node.as<SwitchStatementNode>();
			recurse_fn(switch_stmt.get_body(), recurse_fn);
		} else if (node.is<TryStatementNode>()) {
			const auto& try_stmt = node.as<TryStatementNode>();
			recurse_fn(try_stmt.try_block(), recurse_fn);
			for (const auto& catch_clause : try_stmt.catch_clauses()) {
				if (catch_clause.is<CatchClauseNode>()) {
					recurse_fn(catch_clause.as<CatchClauseNode>().body(), recurse_fn);
				}
			}
		} else if (node.is<RangedForStatementNode>()) {
			const auto& ranged_for = node.as<RangedForStatementNode>();
			recurse_fn(ranged_for.get_body_statement(), recurse_fn);
		} else if (node.is<CaseLabelNode>()) {
			const auto& case_node = node.as<CaseLabelNode>();
			if (case_node.has_statement()) {
				recurse_fn(*case_node.get_statement(), recurse_fn);
			}
		} else if (node.is<DefaultLabelNode>()) {
			const auto& default_node = node.as<DefaultLabelNode>();
			if (default_node.has_statement()) {
				recurse_fn(*default_node.get_statement(), recurse_fn);
			}
		}
	};

	const ASTNode& body = lambda.body();
	if (body.is<BlockNode>()) {
		body.as<BlockNode>().get_statements().visit([&](const ASTNode& stmt) {
			traverse_returns(stmt, traverse_returns);
		});
	} else {
		recordReturnType(body, lambda.lambda_token());
	}

	if (has_incompatible_return && deduced_type.has_value()) {
		FLASH_LOG(Parser, Warning, "Lambda at ", lambda.lambda_token().line(), ":", lambda.lambda_token().column(),
				  " has inconsistent return types; using first deduced type ", type_to_string(*deduced_type),
				  first_incompatible_return_token.has_value() ? ", first conflicting return at " : "",
				  first_incompatible_return_token.has_value() ? std::to_string(first_incompatible_return_token->line()) : "",
				  first_incompatible_return_token.has_value() ? ":" : "",
				  first_incompatible_return_token.has_value() ? std::to_string(first_incompatible_return_token->column()) : "");
	}

	return deduced_type;
}

std::optional<TypeSpecifierNode> Parser::build_function_pointer_type_from_lambda(const LambdaExpressionNode& lambda) {
	if (!lambda.captures().empty() || lambda.has_capture_default()) {
		return std::nullopt;
	}

	FunctionSignature sig;
	if (auto deduced_return = deduce_lambda_return_type(lambda)) {
		sig.setReturnType(makeFunctionType(*deduced_return));
	} else {
		// No return statements found => void return type per C++20 §7.5.5.1
		TypeSpecifierNode void_type(
			TypeCategory::Void,
			TypeQualifier::None,
			0,
			lambda.lambda_token(),
			CVQualifier::None);
		sig.setReturnType(makeFunctionType(void_type));
	}

	std::vector<FunctionType> parameter_types;
	for (const auto& param : lambda.parameters()) {
		if (param.is<DeclarationNode>()) {
			const auto& param_decl = param.as<DeclarationNode>();
			const auto& param_type = param_decl.type_specifier_node();
			parameter_types.push_back(makeFunctionType(param_type));
		}
	}
	sig.setParameterTypes(std::move(parameter_types));
	sig.is_noexcept = lambda.is_noexcept();

	TypeSpecifierNode fp_type(TypeCategory::FunctionPointer, TypeQualifier::None, 64, lambda.lambda_token(), CVQualifier::None);
	fp_type.set_function_signature(sig);
	return fp_type;
}

std::optional<TypeSpecifierNode> Parser::build_function_pointer_type_from_struct(const StructTypeInfo& struct_info, const Token& source_token) {
	if (struct_info.lambda_expression != nullptr && !isCapturelessLambdaDeclaration(*struct_info.lambda_expression)) {
		return std::nullopt;
	}
	auto sig_opt = getFunctionSignatureFromLambdaStruct(struct_info);
	if (!sig_opt.has_value()) {
		return std::nullopt;
	}

	FunctionSignature sig;
	sig.setReturnType(makeFunctionType(sig_opt->return_type));
	std::vector<FunctionType> parameter_types;
	for (const auto& param_type : sig_opt->param_types) {
		parameter_types.push_back(makeFunctionType(param_type));
	}
	sig.setParameterTypes(std::move(parameter_types));

	TypeSpecifierNode fp_type(TypeCategory::FunctionPointer, TypeQualifier::None, 64, source_token, CVQualifier::None);
	fp_type.set_function_signature(sig);
	return fp_type;
}

std::optional<TypeSpecifierNode> Parser::tryBuildFunctionTemplateAddressType(
	const QualifiedIdentifierNode& function_id) {
	if (!function_id.has_template_arguments()) {
		return std::nullopt;
	}
	std::optional<TemplateArgumentVector> template_args =
		materializeConcreteCallTemplateArguments(
			function_id.template_arguments());
	if (!template_args.has_value()) {
		return std::nullopt;
	}
	const std::string qualified_name = function_id.full_name();
	std::optional<ASTNode> explicit_specialization =
		gTemplateRegistry.lookupSpecialization(
			qualified_name,
			*template_args, *this);
	if (!explicit_specialization.has_value() &&
		qualified_name != function_id.name()) {
		explicit_specialization = gTemplateRegistry.lookupSpecialization(
			function_id.name(),
			*template_args, *this);
	}
	if (const FunctionDeclarationNode* function =
			get_function_decl_node(explicit_specialization);
		function != nullptr) {
		return FlashCpp::ParserFunctionTypeHelpers::
			buildFunctionPointerTypeFromFunctionDeclaration(*function);
	}

	std::vector<TemplateNameLookupCandidate> function_templates =
		lookupFunctionTemplateCandidatesForInstantiation(
			qualified_name,
			0);
	if (function_templates.empty() && qualified_name != function_id.name()) {
		function_templates = lookupFunctionTemplateCandidatesForInstantiation(
			function_id.name(),
			0);
	}
	if (function_templates.size() != 1 ||
		!function_templates.front().declaration.is<TemplateFunctionDeclarationNode>()) {
		return std::nullopt;
	}

	const TemplateFunctionDeclarationNode& function_template =
		function_templates.front()
			.declaration.as<TemplateFunctionDeclarationNode>();
	const TemplateParameterVector& template_params =
		function_template.template_parameters();
	TypeSpecifierNode function_type =
		FlashCpp::ParserFunctionTypeHelpers::
			buildFunctionPointerTypeFromFunctionDeclaration(
				function_template.function_decl_node());
	FunctionSignature substituted_signature =
		substituteTemplateFunctionSignature(
			function_type.function_signature(),
			std::span<const TemplateParameterNode>(
				template_params.data(),
				template_params.size()),
			std::span<const TemplateTypeArg>(
				template_args->data(),
				template_args->size()));
	function_type.set_function_signature(std::move(substituted_signature));
	return function_type;
}

// [basic.lval], [expr.call], [expr.ref], [expr.comma]: the value category a
// decltype operand or forwarding argument has. A call's category is its return
// reference, an xvalue member stays an xvalue, and a reference member is an
// lvalue. The walk is iterative; a subexpression type query does not re-enter
// the expression already on the parser type stack.
ReferenceQualifier Parser::expressionValueCategoryQualifier(const ASTNode& expr) {
	const ASTNode* current = &expr;
	bool through_non_arrow_member = false;
	auto finish = [&](ReferenceQualifier category) {
		if (through_non_arrow_member && category != ReferenceQualifier::LValueReference) {
			return ReferenceQualifier::RValueReference;
		}
		return category;
	};
	auto names_reference_member = [&](const MemberAccessNode& member) {
		if (expression_type_resolution_stack_.count(&member.object()) > 0) {
			return false;
		}
		const std::optional<TypeSpecifierNode> object_type = get_expression_type(member.object());
		if (!object_type.has_value() || !is_struct_type(object_type->category())) {
			return false;
		}
		const auto resolved = FlashCpp::gLazyMemberResolver.resolve(TypeIndex{object_type->type_index().index()},
			StringTable::getOrInternStringHandle(std::string(member.member_name())));
		return resolved && resolved.member != nullptr && resolved.member->is_reference();
	};
	while (current->is<ExpressionNode>()) {
		const ExpressionNode& node = current->as<ExpressionNode>();
		if (const auto* member = std::get_if<MemberAccessNode>(&node)) {
			if (member->is_arrow() || names_reference_member(*member)) {
				return ReferenceQualifier::LValueReference;
			}
			through_non_arrow_member = true;
			current = &member->object();
			continue;
		}
		if (const auto* binary = std::get_if<BinaryOperatorNode>(&node)) {
			if (binary->op() == ",") {
				current = &binary->get_rhs();
				continue;
			}
			if (tok::isAssignmentOp(binary->op())) {
				return ReferenceQualifier::LValueReference;
			}
			break;
		}
		if (const auto* unary = std::get_if<UnaryOperatorNode>(&node)) {
			const std::string_view op = unary->op();
			if (op == "*" || ((op == "++" || op == "--") && unary->is_prefix())) {
				return ReferenceQualifier::LValueReference;
			}
			return finish(ReferenceQualifier::None);
		}
		if (std::holds_alternative<IdentifierNode>(node) || std::holds_alternative<QualifiedIdentifierNode>(node) ||
			std::holds_alternative<ArraySubscriptNode>(node) || std::holds_alternative<StringLiteralNode>(node)) {
			return ReferenceQualifier::LValueReference;
		}
		if (const auto* call = std::get_if<CallExprNode>(&node)) {
			ReferenceQualifier call_category = ReferenceQualifier::None;
			if (expression_type_resolution_stack_.count(current) == 0) {
				if (const std::optional<TypeSpecifierNode> call_type = get_expression_type(*current); call_type.has_value()) {
					call_category = call_type->reference_qualifier();
				}
			} else if (call->has_parser_return_type_hint()) {
				call_category = call->parser_return_type_hint()->reference_qualifier();
			}
			return finish(call_category);
		}
		if (const auto* static_cast_expr = std::get_if<StaticCastNode>(&node)) {
			return finish(static_cast_expr->target_type().reference_qualifier());
		}
		if (const auto* const_cast_expr = std::get_if<ConstCastNode>(&node)) {
			return finish(const_cast_expr->target_type().reference_qualifier());
		}
		if (const auto* reinterpret_cast_expr = std::get_if<ReinterpretCastNode>(&node)) {
			return finish(reinterpret_cast_expr->target_type().reference_qualifier());
		}
		if (const auto* dynamic_cast_expr = std::get_if<DynamicCastNode>(&node)) {
			return finish(dynamic_cast_expr->target_type().reference_qualifier());
		}
		break;
	}
	return finish(ReferenceQualifier::None);
}

// Helper to extract type from an expression for overload resolution
std::optional<TypeSpecifierNode> newExpressionResultType(const NewExpressionNode& new_expr);

std::optional<TypeSpecifierNode> Parser::probeExplicitMemberTemplateAddressType(
	std::string_view struct_name, std::string_view member_name, std::span<const TemplateTypeArg> template_args) {
	auto probe = [&]() -> std::optional<TypeSpecifierNode> {
		const std::optional<ASTNode> instantiated_function =
			try_instantiate_member_function_template_explicit_candidate(
				struct_name, member_name, template_args, FunctionTemplateInstantiation::SignatureOnly, nullptr, std::nullopt);
		const FunctionDeclarationNode* function = get_function_decl_node(instantiated_function);
		if (function == nullptr) {
			return std::nullopt;
		}
		return buildMemberFunctionAddressType(*function);
	};
	FrontendContext* context = frontendContext();
	if (context == nullptr) {
		return probe();
	}
	// A signature-only member-template probe commits its required type state on
	// success and rolls back partial candidate state when decomposition fails.
	ScopedParserCheckpointDeferral checkpoint_deferral(*this);
	FrontendScratchTransaction transaction = context->beginScratchTransaction();
	ScopedParserCheckpointSuppression checkpoint_suppression(*this);
	std::optional<TypeSpecifierNode> address_type = probe();
	checkpoint_suppression.suppress();
	if (address_type.has_value()) {
		transaction.commit();
	} else {
		transaction.rollback();
	}
	return address_type;
}

TypeSpecifierNode Parser::probeLazyMemberFunctionAddressType(const FunctionDeclarationNode& resolved_function, const LazyMemberFunctionInfo& lazy_info) {
	auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
	if (const std::optional<ASTNode> cached_signature = lazy_registry.getCachedMaterializedSignature(lazy_info.registry_key);
		cached_signature.has_value()) {
		if (const FunctionDeclarationNode* cached_decl = get_function_decl_node(*cached_signature); cached_decl != nullptr) {
			return buildMemberFunctionAddressType(*cached_decl);
		}
	}
	bool probe_succeeded = false;
	ASTNode materialized_signature;
	auto probe = [&]() -> TypeSpecifierNode {
		const FunctionDeclarationNode* target = &resolved_function;
		const std::optional<ASTNode> instantiated_function = instantiateLazyMemberFunction(lazy_info, false);
		if (const FunctionDeclarationNode* instantiated_decl = get_function_decl_node(instantiated_function);
			instantiated_decl != nullptr) {
			target = instantiated_decl;
			probe_succeeded = true;
			materialized_signature = instantiated_function.value();
		}
		return buildMemberFunctionAddressType(*target);
	};
	FrontendContext* context = frontendContext();
	if (context == nullptr) {
		TypeSpecifierNode address_type = probe();
		if (probe_succeeded) {
			lazy_registry.cacheMaterializedSignature(lazy_info.registry_key, materialized_signature);
		}
		return address_type;
	}
	// Successful lazy-member signature probes publish their required type state;
	// failed probes roll back partial state before returning the fallback type.
	const bool inside_outer_transaction = context->hasOpenPublicationTransaction();
	ScopedParserCheckpointDeferral checkpoint_deferral(*this);
	FrontendScratchTransaction transaction = context->beginScratchTransaction();
	ScopedParserCheckpointSuppression checkpoint_suppression(*this);
	TypeSpecifierNode address_type = probe();
	checkpoint_suppression.suppress();
	if (probe_succeeded) {
		transaction.commit();
		if (!inside_outer_transaction) {
			lazy_registry.cacheMaterializedSignature(lazy_info.registry_key, materialized_signature);
		}
	} else {
		transaction.rollback();
	}
	return address_type;
}

std::optional<TypeSpecifierNode> Parser::get_expression_type(const ASTNode& expr_node) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(ExpressionTypeResolution);
#endif
	if (semantic_analysis_.hasPostParseNormalizationStarted()) {
		recordPostParseParserTypingQuery();
	}
	// Guard against infinite recursion by tracking the call stack
	// Use the address of the expr_node as a unique identifier
	const void* expr_ptr = &expr_node;

	// Check if we're already resolving this expression's type
	if (expression_type_resolution_stack_.count(expr_ptr) > 0) {
		FLASH_LOG(Parser, Debug, "get_expression_type: Circular dependency detected, returning nullopt");
		return std::nullopt;	 // Prevent infinite recursion
	}

	// Add to stack and use RAII to ensure removal
	expression_type_resolution_stack_.insert(expr_ptr);
	auto guard = ScopeGuard([this, expr_ptr]() {
		expression_type_resolution_stack_.erase(expr_ptr);
	});

	// Handle lambda expressions directly (not wrapped in ExpressionNode)
	if (expr_node.is<LambdaExpressionNode>()) {
		const auto& lambda = expr_node.as<LambdaExpressionNode>();
		auto closure_name = lambda.generate_lambda_name();

		// Look up the closure type in the type system
		auto type_it = getTypesByNameMap().find(closure_name);
		if (type_it != getTypesByNameMap().end()) {
			const TypeInfo* closure_type = type_it->second;
			// Get closure size in bits from struct info
			SizeInBits closure_size_bits{64}; // Default to pointer size
			if (closure_type->getStructInfo()) {
				closure_size_bits = closure_type->getStructInfo()->sizeInBits();
			}
			return TypeSpecifierNode(closure_type->type_index_.withCategory(TypeCategory::Struct), closure_size_bits, lambda.lambda_token(), CVQualifier::None, ReferenceQualifier::None);
		}

		throw InternalError("Lambda expression type lookup reached an unregistered closure type");
	}

	if (!expr_node.is<ExpressionNode>()) {
		return std::nullopt;
	}

	const ExpressionNode& expr = expr_node.as<ExpressionNode>();
	auto apply_member_access_value_category = [](TypeSpecifierNode& member_type, const TypeSpecifierNode& object_type, bool is_arrow,
		CVQualifier declared_cv, bool adjust_value_category, ReferenceQualifier object_value_category) {
			CVQualifier cv = declared_cv;
			CVQualifier receiver_cv = CVQualifier::None;
			if (adjust_value_category && member_type.reference_qualifier() == ReferenceQualifier::None) {
				receiver_cv = object_type.cv_qualifier();
				cv |= receiver_cv;
			}
			// The declared member type retains its pointee qualification.
			// [expr.ref] qualifies the pointer object, not its pointee.
			if (member_type.runtime_pointer_depth() == 0) {
				member_type.add_cv_qualifier(cv);
			} else if (member_type.has_ordered_declarator()) {
				// The pointer object is the outermost ordered wrapper. A
				// non-projectable spine such as int* (*)[3] has no flat pointer
				// levels, so the wrapper must be replaced in place. The spine
				// already carries the declared member qualifiers on its own
				// wrappers, so only the receiver's cv is added: declared_cv is
				// the member's flat base cv here and must not move to the top.
				const DeclaratorComponent outer_wrapper = member_type.declarator_components().front();
				member_type.remove_outermost_ordered_declarator_component();
				member_type.prepend_ordered_declarator_component(DeclaratorComponent::pointer(outer_wrapper.cv_qualifier | receiver_cv));
			} else {
				cv |= member_type.top_level_cv_qualifier();
				member_type.remove_pointer_level();
				member_type.add_pointer_level(cv);
			}
			if (!adjust_value_category) {
				return;
			}
			// [expr.ref]: a reference member is always an lvalue. A non-reference
			// member follows the object, and a non-lvalue object yields an xvalue.
			if (member_type.reference_qualifier() != ReferenceQualifier::None || is_arrow ||
				object_value_category == ReferenceQualifier::LValueReference) {
				member_type.set_reference_qualifier(ReferenceQualifier::LValueReference);
				return;
			}
			member_type.set_reference_qualifier(ReferenceQualifier::RValueReference);
		};

	// Handle different expression types
	if (std::holds_alternative<BoolLiteralNode>(expr)) {
		return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
	} else if (std::holds_alternative<NumericLiteralNode>(expr)) {
		const auto& literal = std::get<NumericLiteralNode>(expr);
		return TypeSpecifierNode(literal.type(), literal.qualifier(), literal.sizeInBits(), Token{}, CVQualifier::None);
	} else if (std::holds_alternative<StringLiteralNode>(expr)) {
		const auto& literal = std::get<StringLiteralNode>(expr);
		const TypeCategory element_type = FlashCpp::getLiteralElementType(literal.value());
		TypeSpecifierNode literal_type(
			element_type,
			TypeQualifier::None,
			static_cast<int>(get_type_size_bits(element_type)),
			{},
			CVQualifier::Const);
		literal_type.add_pointer_level();
		return literal_type;
	} else if (std::holds_alternative<IdentifierNode>(expr)) {
		const auto& ident = std::get<IdentifierNode>(expr);
		if (auto substituted_local =
				lookupSubstitutedLocalBindingType(ident.nameHandle())) {
			return *substituted_local;
		}
		auto symbol = this->lookup_symbol(ident.nameHandle());
		if (symbol.has_value()) {
			if (const DeclarationNode* decl = get_decl_from_symbol(*symbol)) {
				if (const FunctionDeclarationNode* func_decl = FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(*symbol)) {
					return FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(*func_decl);
				}

				TypeSpecifierNode type = decl->type_specifier_node();

				// Preserve an array id-expression's unadjusted type here. Whether
				// C++20 [conv.array]/1 applies is context-dependent: a by-value
				// function argument decays, while a reference parameter such as
				// T (&)[N] binds to the array and uses its bound for deduction.
				if (decl->has_outer_array_extents()) {
					applyDeclarationArrayBoundsToTypeSpec(*decl, type, *this);
				}

				return type;
			}
			if (symbol->is<FunctionDeclarationNode>()) {
				const auto& func = symbol->as<FunctionDeclarationNode>();
				return FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(func);
			}
		}
		// Body substitution pushes member context without injecting `this` into the
		// symbol table. Synthesize the implied object parameter type from the
		// enclosing member function's cv so overload rebinding retains constness.
		if (ident.name() == "this"sv &&
			!member_function_context_stack_.empty() &&
			member_function_context_stack_.back().has_implicit_this) {
			const MemberFunctionContext& member_ctx = member_function_context_stack_.back();
			if (const TypeInfo* type_info = tryGetTypeInfo(member_ctx.struct_type_index)) {
				TypeSpecifierNode this_type(
					type_info->type_index_.withCategory(TypeCategory::Struct),
					64,
					Token{},
					currentMemberFunctionThisCv(),
					ReferenceQualifier::None);
				this_type.add_pointer_level(CVQualifier::None);
				return this_type;
			}
		}
	} else if (std::holds_alternative<ArraySubscriptNode>(expr)) {
		const ArraySubscriptNode& subscript =
			std::get<ArraySubscriptNode>(expr);
		auto is_builtin_subscript_index = [&](const TypeSpecifierNode& type) {
			CanonicalTypeTable& canonical_types =
				requireFrontendContext().canonicalTypes();
			TypeSpecifierNode canonical_syntax = type;
			tryBindPublishedTypeEntity(canonical_syntax);
			const std::optional<TypeId> imported = tryImportSupportedCanonical(canonical_types, canonical_syntax);
			if (!imported.has_value()) {
				return false;
			}

			TypeId index_type_id = *imported;
			CanonicalTypeNode index_node = canonical_types.node(index_type_id);
			if (index_node.kind == CanonicalTypeKind::LValueReference ||
				index_node.kind == CanonicalTypeKind::RValueReference) {
				index_type_id = index_node.child;
			}
			index_type_id = canonical_types.withoutTopLevelQualifiers(index_type_id);
			index_node = canonical_types.node(index_type_id);
			if (index_node.kind == CanonicalTypeKind::Builtin) {
				switch (index_node.builtin) {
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
			if (index_node.kind == CanonicalTypeKind::Enum) {
				const EntityId enum_entity = canonical_types.enumEntity(index_type_id);
				if (!canonical_types.hasEnumLayout(enum_entity)) {
					return false;
				}
				return !hasCanonicalEnumLayoutFlag(
					canonical_types.enumLayout(enum_entity).flags,
					CanonicalEnumLayoutFlags::Scoped);
			}
			return false;
		};
		auto get_builtin_subscript_result = [](
			const TypeSpecifierNode& operand_type)
			-> std::optional<TypeSpecifierNode> {
			TypeSpecifierNode result = operand_type;
			promoteDeclaratorShapeToOrdered(result);
			if (!result.has_ordered_declarator() ||
				result.declarator_components().empty()) {
				return std::nullopt;
			}

			DeclaratorComponentKind outer_kind =
				result.declarator_components().front().kind;
			if (outer_kind == DeclaratorComponentKind::LValueReference ||
				outer_kind == DeclaratorComponentKind::RValueReference) {
				result.remove_outermost_ordered_declarator_component();
				if (result.declarator_components().empty()) {
					return std::nullopt;
				}
				outer_kind = result.declarator_components().front().kind;
			}

			if (outer_kind == DeclaratorComponentKind::Pointer) {
				if (result.category() == TypeCategory::Void ||
					result.category() == TypeCategory::Function ||
					result.category() == TypeCategory::FunctionPointer ||
					result.category() == TypeCategory::MemberFunctionPointer ||
					result.category() == TypeCategory::MemberObjectPointer) {
					return std::nullopt;
				}
			} else if (outer_kind != DeclaratorComponentKind::Array &&
				outer_kind != DeclaratorComponentKind::UnknownBoundArray) {
				return std::nullopt;
			}

			result.remove_outermost_ordered_declarator_component();
			result.prepend_ordered_declarator_component(
				DeclaratorComponent::lvalueReference());
			if (const int size_bits = getTypeSpecSizeBits(result);
				size_bits > 0) {
				result.set_size_in_bits(size_bits);
			}
			return result;
		};

		const std::optional<TypeSpecifierNode> left_type =
			get_expression_type(subscript.array_expr());
		const std::optional<TypeSpecifierNode> index_type =
			get_expression_type(subscript.index_expr());
		if (!left_type.has_value() || !index_type.has_value()) {
			return std::nullopt;
		}
		if (is_builtin_subscript_index(*index_type)) {
			if (auto result = get_builtin_subscript_result(*left_type)) {
				return result;
			}
		}

		// C++20 [expr.sub] permits the pointer or array operand on either side
		// of the brackets. Restrict the reversed form to a known built-in
		// integral or unscoped-enum index so this type query does not guess at
		// overloaded operator[] conversions.
		if (is_builtin_subscript_index(*left_type)) {
			return get_builtin_subscript_result(*index_type);
		}
	} else if (std::holds_alternative<BinaryOperatorNode>(expr)) {
		const auto& binary = std::get<BinaryOperatorNode>(expr);
		TokenKind op_kind = binary.get_token().kind();
		auto lhs_type_opt = get_expression_type(binary.get_lhs());
		auto rhs_type_opt = get_expression_type(binary.get_rhs());

		if (binary.has_ambiguous_operator_overload()) {
			return std::nullopt;
		}

		// Boundary 4: semantic analysis owns the resolved overload's result type.
		if (auto overload_return_type = semantic_analysis_.resolveBinaryOperatorOverloadResultType(
				expr,
				binary,
				lhs_type_opt.has_value() ? &*lhs_type_opt : nullptr,
				rhs_type_opt.has_value() ? &*rhs_type_opt : nullptr);
			overload_return_type.has_value()) {
			return *overload_return_type;
		}

		// Boundary 4: sema owns the built-in assignment/comma result type.
		if (auto builtin_result = semantic_analysis_.resolveBuiltinAssignmentOrCommaResultType(
				binary,
				lhs_type_opt.has_value() ? &*lhs_type_opt : nullptr,
				rhs_type_opt.has_value() ? &*rhs_type_opt : nullptr);
			builtin_result.has_value()) {
			return *builtin_result;
		}

		// [expr.comma]: the result is the right operand, including its type.
		if (binary.op() == ",") {
			return rhs_type_opt;
		}

		// Comparison and logical operators always return bool
		if (op_kind == tok::Equal || op_kind == tok::NotEqual ||
			op_kind == tok::Less || op_kind == tok::Greater ||
			op_kind == tok::LessEq || op_kind == tok::GreaterEq ||
			op_kind == tok::LogicalAnd || op_kind == tok::LogicalOr) {
			return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		}

		// The spaceship operator <=> returns a std::*_ordering type per C++20 [expr.spaceship].
		// For built-in types: floating-point → std::partial_ordering, otherwise → std::strong_ordering.
		if (op_kind == tok::Spaceship) {
			const bool is_float =
				(lhs_type_opt.has_value() &&
				 (lhs_type_opt->category() == TypeCategory::Float ||
				  lhs_type_opt->category() == TypeCategory::Double ||
				  lhs_type_opt->category() == TypeCategory::LongDouble)) ||
				(rhs_type_opt.has_value() &&
				 (rhs_type_opt->category() == TypeCategory::Float ||
				  rhs_type_opt->category() == TypeCategory::Double ||
				  rhs_type_opt->category() == TypeCategory::LongDouble));
			const char* qualified_name = is_float ? "std::partial_ordering" : "std::strong_ordering";
			const char* unqualified_name = is_float ? "partial_ordering" : "strong_ordering";
			const TypeInfo* ordering_type = findTypeByName(StringTable::getOrInternStringHandle(qualified_name));
			if (!ordering_type) {
				ordering_type = findTypeByName(StringTable::getOrInternStringHandle(unqualified_name));
			}
			if (ordering_type) {
				return TypeSpecifierNode(ordering_type->type_index_.withCategory(TypeCategory::Struct),
					ordering_type->sizeInBits(), Token{}, CVQualifier::None, ReferenceQualifier::None);
			}
			FLASH_LOG_FORMAT(Parser, Error,
				"operator<=> requires std::*_ordering from <compare>; missing '{}' type",
				is_float ? "partial_ordering" : "strong_ordering");
			return std::nullopt;
		}

		// For bitwise/arithmetic operators, check the LHS type
		// If LHS is an enum, check for free function operator overloads
		if (lhs_type_opt.has_value() && lhs_type_opt->category() == TypeCategory::Enum) {
			// Look for a free function operator overload (e.g., operator&(EnumA, EnumB) -> EnumA)
			StringBuilder op_name_builder;
			op_name_builder.append("operator"sv);
			op_name_builder.append(binary.op());
			auto op_name = op_name_builder.commit();
			auto overloads = gSymbolTable.lookup_all(op_name);
			for (const auto& overload : overloads) {
				if (overload.is<FunctionDeclarationNode>()) {
					const auto& func = overload.as<FunctionDeclarationNode>();
					const ASTNode& type_node = func.decl_node().type_node();
					if (type_node.is<TypeSpecifierNode>()) {
						return type_node.as<TypeSpecifierNode>();
					}
				}
			}
		}

		if (lhs_type_opt.has_value() && rhs_type_opt.has_value()) {
			// C++20 [expr.add]/[conv.array]: array operands decay to a pointer to
			// their first element before pointer arithmetic. Preserve the ordered
			// element shape, which may itself be a pointer-to-array.
			auto as_pointer_operand = [](const TypeSpecifierNode& type) -> std::optional<TypeSpecifierNode> {
				if (type.runtime_pointer_depth() > 0) {
					return type;
				}
				if (type.has_ordered_declarator()) {
					if (!orderedDeclaratorIsArrayObject(type)) {
						return std::nullopt;
					}
					TypeSpecifierNode decayed = type;
					applyArrayToPointerDecay(decayed);
					return decayed;
				}
				if (type.is_array() && !type.has_pointee_array_declarator() && !type.is_reference()) {
					TypeSpecifierNode decayed = type;
					applyArrayToPointerDecay(decayed);
					return decayed;
				}
				return std::nullopt;
			};
			const std::optional<TypeSpecifierNode> lhs_pointer = as_pointer_operand(*lhs_type_opt);
			const std::optional<TypeSpecifierNode> rhs_pointer = as_pointer_operand(*rhs_type_opt);
			const bool lhs_is_ptr = lhs_pointer.has_value();
			const bool rhs_is_ptr = rhs_pointer.has_value();
			if (lhs_is_ptr || rhs_is_ptr) {
				if (op_kind == tok::Plus) {
					if (lhs_is_ptr && !rhs_is_ptr) {
						return *lhs_pointer;
					}
					if (rhs_is_ptr && !lhs_is_ptr) {
						return *rhs_pointer;
					}
					// ptr + ptr is invalid
					if (lhs_is_ptr && rhs_is_ptr) {
						return std::nullopt;
					}
				}
				if (op_kind == tok::Minus) {
					if (lhs_is_ptr && !rhs_is_ptr) {
						return *lhs_pointer;
					}
					if (lhs_is_ptr && rhs_is_ptr) {
						// ptr - ptr requires compatible pointed-to types
						if (lhs_type_opt->type() == rhs_type_opt->type() &&
							lhs_type_opt->cv_qualifier() == rhs_type_opt->cv_qualifier() &&
							lhs_type_opt->type_index() == rhs_type_opt->type_index()) {
							const TypeCategory diff_cat =
								(g_target_data_model == TargetDataModel::LLP64)
									? TypeCategory::LongLong
									: TypeCategory::Long;
							return TypeSpecifierNode(
								diff_cat,
								TypeQualifier::None,
								get_type_size_bits(diff_cat),
								Token{},
								CVQualifier::None);
						}
						// Incompatible pointer types
						return std::nullopt;
					}
				}
				// Any other pointer operation not explicitly handled is invalid
				return std::nullopt;
			}
		}

		const std::string_view builtin_op = binary.op();
		const bool is_shift = tok::isShiftOp(builtin_op);
		const bool is_arithmetic = tok::isArithmeticBinaryOp(builtin_op);
		const bool is_bitwise = tok::isBitwiseBinaryOp(builtin_op);
		if ((is_shift || is_arithmetic || is_bitwise) && lhs_type_opt.has_value() && rhs_type_opt.has_value()) {
			auto resolved_integral_category = [](const TypeSpecifierNode& type) -> TypeCategory {
				if (type.category() != TypeCategory::Enum) {
					return type.category();
				}
				const TypeInfo* type_info = tryGetTypeInfo(type.type_index());
				const EnumTypeInfo* enum_info = type_info != nullptr ? type_info->getEnumInfo() : nullptr;
				return enum_info != nullptr ? enum_info->underlying_type : TypeCategory::Invalid;
			};
			const TypeCategory lhs_category = resolved_integral_category(*lhs_type_opt);
			const TypeCategory rhs_category = resolved_integral_category(*rhs_type_opt);
			const bool lhs_integral = isIntegralType(lhs_category) || lhs_category == TypeCategory::Bool;
			const bool rhs_integral = isIntegralType(rhs_category) || rhs_category == TypeCategory::Bool;
			if (is_shift) {
				if (lhs_integral && rhs_integral) {
					const TypeCategory promoted_category = promote_integer_type(lhs_category);
					return TypeSpecifierNode(
						nativeTypeIndex(promoted_category),
						SizeInBits{get_type_size_bits(promoted_category)},
						Token{},
						CVQualifier::None,
						ReferenceQualifier::None);
				}
			} else {
				const bool lhs_arithmetic = lhs_integral || isFloatingPointType(lhs_category);
				const bool rhs_arithmetic = rhs_integral || isFloatingPointType(rhs_category);
				const bool valid_operands = is_bitwise
												? lhs_integral && rhs_integral
												: lhs_arithmetic && rhs_arithmetic;
				if (valid_operands) {
					const TypeCategory common_category = get_common_type(lhs_category, rhs_category);
					if (common_category != TypeCategory::Invalid) {
						return TypeSpecifierNode(
							nativeTypeIndex(common_category),
							SizeInBits{get_type_size_bits(common_category)},
							Token{},
							CVQualifier::None,
							ReferenceQualifier::None);
					}
				}
			}
		}

		// For same-type operands, return the LHS type
		if (lhs_type_opt.has_value()) {
			if (rhs_type_opt.has_value() && lhs_type_opt->type() == rhs_type_opt->type()) {
				return *lhs_type_opt;
			}
		}

		// Default: return int for arithmetic/bitwise operations
		return TypeSpecifierNode(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
	} else if (std::holds_alternative<UnaryOperatorNode>(expr)) {
		// For unary operators, handle type transformations
		const auto& unary = std::get<UnaryOperatorNode>(expr);
		std::string_view op = unary.op();
		const ASTNode& operand_node = unary.get_operand();
		if (op == "+" || op == "-" || op == "~") {
			semantic_analysis_.ensureUnaryArithmeticOperatorResolved(unary);
			if (const FunctionDeclarationNode* function = unary.resolved_arithmetic_operator()) {
				return resolveTypeSpecifierForSelfReference(function->decl_node().type_specifier_node(), function->access_owner_type_index());
			}
		}

		if (op == "&") {
			if (const FunctionDeclarationNode* addressed_function =
					unary.resolved_addressed_function()) {
				return addressed_function->is_member_function()
					? FlashCpp::ParserFunctionTypeHelpers::
						  buildMemberFunctionPointerTypeFromFunctionDeclaration(
							  *addressed_function)
					: FlashCpp::ParserFunctionTypeHelpers::
						  buildFunctionPointerTypeFromFunctionDeclaration(
							  *addressed_function);
			}
			if (auto free_function_type =
					FlashCpp::ParserFunctionTypeHelpers::tryGetBareFunctionIdentifierType(
						operand_node);
				free_function_type.has_value()) {
				return *free_function_type;
			}
			if (operand_node.is<ExpressionNode>()) {
				const ExpressionNode& operand_expr = operand_node.as<ExpressionNode>();
				if (const auto* qualified_identifier =
						std::get_if<QualifiedIdentifierNode>(&operand_expr)) {
					// An id-expression naming a free function is a function
					// designator, so taking its address yields the
					// function-pointer type rather than a pointer to that
					// pointer. A substituted function template-id arrives here
					// as a qualified identifier, while the unqualified
					// designator path above already handles the bare spelling.
					// Returning the designator type keeps the flat callable
					// projection identical for both spellings, matching the one
					// canonical TypeId the importer already assigns them.
					if (qualified_identifier->namespace_handle().isGlobal()) {
						if (auto function_template_type =
								tryBuildFunctionTemplateAddressType(
									*qualified_identifier);
							function_template_type.has_value()) {
							return *function_template_type;
						}
					}
					NamespaceHandle ns_handle =
						qualified_identifier->namespace_handle();
					if (!ns_handle.isGlobal()) {
						std::string_view struct_name =
							gNamespaceRegistry.getName(ns_handle);
						auto struct_type_it = getTypesByNameMap().find(
							StringTable::getOrInternStringHandle(struct_name));
						if (struct_type_it == getTypesByNameMap().end() &&
							gNamespaceRegistry.getDepth(ns_handle) > 1) {
							std::string_view full_qualified_name =
								gNamespaceRegistry.getQualifiedName(ns_handle);
							struct_type_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(
									full_qualified_name));
						}
						if (struct_type_it != getTypesByNameMap().end() &&
							struct_type_it->second->isStruct()) {
							const StructTypeInfo* struct_info =
								struct_type_it->second->getStructInfo();
							if (struct_info != nullptr) {
								if (qualified_identifier->has_template_arguments()) {
									auto explicit_template_args =
										materializeConcreteCallTemplateArguments(
											qualified_identifier->template_arguments());
									if (!explicit_template_args.has_value()) {
										return std::nullopt;
									}
									return probeExplicitMemberTemplateAddressType(struct_name, qualified_identifier->name(), *explicit_template_args);
								}
								StringHandle member_name_handle =
									StringTable::getOrInternStringHandle(
										qualified_identifier->name());
								const FunctionDeclarationNode* resolved_function =
									nullptr;
								bool ambiguous = false;
								for (const auto& member_func :
									 struct_info->member_functions) {
									if (member_func.is_constructor ||
										member_func.is_destructor ||
										!member_func.function_decl
											 .is<FunctionDeclarationNode>() ||
										member_func.getName() !=
											member_name_handle) {
										continue;
									}
									if (resolved_function != nullptr) {
										ambiguous = true;
										break;
									}
									resolved_function =
										&member_func.function_decl
											 .as<FunctionDeclarationNode>();
								}
								if (!ambiguous &&
									resolved_function != nullptr) {
									if (!resolved_function->is_materialized() &&
										struct_type_it->second->isTemplateInstantiation()) {
										const StringHandle owner_name =
											StringTable::getOrInternStringHandle(struct_name);
										const LazyMemberKey member_key =
											LazyMemberKey::exact(owner_name, *resolved_function);
										if (LazyMemberInstantiationRegistry::getInstance()
												.needsInstantiation(member_key)) {
											if (std::optional<LazyMemberFunctionInfo> lazy_info =
													LazyMemberInstantiationRegistry::getInstance()
													.getLazyMemberInfo(member_key);
											lazy_info.has_value()) {
												return probeLazyMemberFunctionAddressType(*resolved_function, *lazy_info);
											}
										}
									}
									return buildMemberFunctionAddressType(*resolved_function);
								}
								// Non-static data member: &C::m has type “pointer to
								// member of B of type T”, where B is the declaring
								// class. Do not fall through to ordinary &T* typing.
								if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(
										struct_type_it->second->registeredTypeIndex(),
										member_name_handle)) {
									TypeIndex declaring_owner_index =
										member_result.owner_type_index;
									if (!declaring_owner_index.is_valid() &&
										member_result.owner_struct != nullptr) {
										declaring_owner_index =
											member_result.owner_struct->own_type_index_
												.value_or(TypeIndex{});
									}
									const TypeInfo* declaring_owner =
										declaring_owner_index.is_valid()
											? tryGetTypeInfo(declaring_owner_index)
											: nullptr;
									if (declaring_owner == nullptr ||
										member_result.member == nullptr) {
										return std::nullopt;
									}
									// The member pointer's pointee is the member's complete declared type,
									// including array bounds. Rebuilding it from the flat member
									// fields would reduce an array member to its element type.
									ASTNode pointee_node = emplace_node<TypeSpecifierNode>(typeSpecifierFromStructMemberProjection(*member_result.member));
									TypeSpecifierNode member_pointer(nativeTypeIndex(TypeCategory::MemberObjectPointer), SizeInBits{POINTER_SIZE_BITS},
										qualified_identifier->identifier_token(), CVQualifier::None, ReferenceQualifier::None);
									member_pointer.set_member_class_name(declaring_owner->name());
									tryBindPublishedMemberClassEntity(member_pointer, declaring_owner_index);
									member_pointer.set_member_object_pointee(&pointee_node.as<TypeSpecifierNode>());
									return member_pointer;
								}
							}
						}
					}
				}
			}
		}

		// Get the operand type
		auto operand_type_opt = get_expression_type(operand_node);
		if (!operand_type_opt.has_value()) {
			return std::nullopt;
		}

		// Unary plus on a captureless lambda decays to function pointer type
		if (op == "+") {
			if (operand_node.is<LambdaExpressionNode>()) {
				const auto& lambda = operand_node.as<LambdaExpressionNode>();
				if (auto fp_type = build_function_pointer_type_from_lambda(lambda)) {
					FLASH_LOG(Parser, Debug, "Unary + lambda decay (direct node) to function pointer");
					return *fp_type;
				}
			} else if (operand_node.is<ExpressionNode>() && std::holds_alternative<LambdaExpressionNode>(operand_node.as<ExpressionNode>())) {
				const auto& lambda = std::get<LambdaExpressionNode>(operand_node.as<ExpressionNode>());
				if (auto fp_type = build_function_pointer_type_from_lambda(lambda)) {
					FLASH_LOG(Parser, Debug, "Unary + lambda decay (expr variant) to function pointer");
					return *fp_type;
				}
			} else if (const IdentifierNode* ident_ptr = tryGetIdentifier(operand_node)) {
				const IdentifierNode& ident = *ident_ptr;
				auto symbol = lookup_symbol(ident.nameHandle());
				if (symbol.has_value() && symbol->is<DeclarationNode>()) {
					const auto& decl = symbol->as<DeclarationNode>();
					const LambdaExpressionNode* lambda_ptr = nullptr;
					if (decl.has_default_value()) {
						const ASTNode& init = decl.default_value();
						if (init.is<LambdaExpressionNode>()) {
							lambda_ptr = &init.as<LambdaExpressionNode>();
						} else if (init.is<ExpressionNode>() && std::holds_alternative<LambdaExpressionNode>(init.as<ExpressionNode>())) {
							lambda_ptr = &std::get<LambdaExpressionNode>(init.as<ExpressionNode>());
						}
					}
					if (!lambda_ptr) {
						const auto& type_node = decl.type_specifier_node();
						if (type_node.category() == TypeCategory::Struct) {
							const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
							const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
							if (struct_info && isLambdaClosureStruct(*struct_info)) {
								if (auto fp_type = build_function_pointer_type_from_struct(*struct_info, decl.identifier_token())) {
									return *fp_type;
								}
							}
						}
					}
					if (lambda_ptr) {
						if (auto fp_type = build_function_pointer_type_from_lambda(*lambda_ptr)) {
							return *fp_type;
						}
					}
				}
			}
		}

		TypeSpecifierNode operand_type = *operand_type_opt;

		// Handle dereference operator: *ptr -> removes one level of pointer/reference
		if (op == "*") {
			// C++20 [conv.array]/[expr.unary.op]/1: an array operand decays to a
			// pointer to its first element and the indirection selects that
			// element. The net result is the array element type, which for an
			// interleaved array can itself be a pointer to an array.
			if (orderedDeclaratorIsArrayObject(operand_type)) {
				TypeSpecifierNode result = operand_type;
				result.remove_outermost_ordered_declarator_component();
				result.set_reference_qualifier(ReferenceQualifier::LValueReference);
				return result;
			}
			if (!operand_type.has_ordered_declarator() && operand_type.is_array() &&
				!operand_type.has_pointee_array_declarator()) {
				TypeSpecifierNode result = operand_type;
				// An unordered array carries its extents only in the flat
				// projection; there is no declarator spine to read.
				if (result.array_dimensions().size() > 1) {
					result.remove_outermost_array_dimension();
					result.set_pointee_array_declarator(true);
				} else {
					result.set_array_dimensions({});
				}
				result.set_reference_qualifier(ReferenceQualifier::LValueReference);
				return result;
			}
			if (operand_type.has_ordered_declarator() &&
				!operand_type.ordered_declarator_has_legacy_projection() &&
				!operand_type.declarator_components().empty()) {
				// [expr.unary.op]: indirection yields an lvalue of the pointee.
				// Peel one pointer and keep the remaining ordered spine. A flat
				// pointee would drop an array that sits on both sides of a pointer.
				TypeSpecifierNode result = operand_type;
				size_t component_index = 0;
				const DeclaratorComponentKind front = result.declarator_components().front().kind;
				if (front == DeclaratorComponentKind::LValueReference || front == DeclaratorComponentKind::RValueReference) {
					component_index = 1;
				}
				if (component_index < result.declarator_components().size() &&
					result.declarator_components()[component_index].kind == DeclaratorComponentKind::Pointer) {
					if (component_index == 1) {
						result.remove_outermost_ordered_declarator_component();
					}
					result.remove_outermost_ordered_declarator_component();
					result.prepend_ordered_declarator_component(DeclaratorComponent::lvalueReference());
					if (const int size_bits = getTypeSpecSizeBits(result); size_bits > 0) {
						result.set_size_in_bits(size_bits);
					}
					return result;
				}
			}
			if (operand_type.category() == TypeCategory::FunctionPointer &&
				operand_type.runtime_pointer_depth() == 0 &&
				operand_type.has_function_signature()) {
				// FunctionPointer is a legacy category that carries its outer
				// pointer implicitly. Dereferencing it produces a function lvalue,
				// so expose the callable signature without that pointer wrapper.
				TypeSpecifierNode result(
					TypeCategory::Function,
					TypeQualifier::None,
					get_type_size_bits(TypeCategory::Function),
					operand_type.token(),
					CVQualifier::None);
				result.set_function_signature(operand_type.function_signature());
				return result;
			}
			if (operand_type.is_reference()) {
				// Dereferencing a reference gives the underlying type
				TypeSpecifierNode result = operand_type;
				result.set_reference_qualifier(ReferenceQualifier::LValueReference);
				return result;
			} else if (operand_type.runtime_pointer_depth() > 0) {
				// Dereferencing a pointer removes one level of pointer and yields
				// an lvalue of the pointee type, so the reference rule and
				// overload ranking see the same value category.
				TypeSpecifierNode result = operand_type;
				result.remove_pointer_level();
				result.set_reference_qualifier(ReferenceQualifier::LValueReference);
				// The array bounds now describe the dereferenced array object,
				// rather than the pointee of a still-present pointer. The peel
				// above only rewrites the flat projection, so an interleaved
				// spine such as int* (*)[3] still holds its pointer wrapper.
				if (result.pointer_levels().empty() &&
					result.has_pointee_array_declarator()) {
					result.markPointeeArrayAsArrayObject();
				}
				if (const int pointee_size_bits = getTypeSpecSizeBits(result);
					pointee_size_bits > 0) {
					result.set_size_in_bits(pointee_size_bits);
				}
				return result;
			}
		}
		// Handle address-of operator: &var -> adds one level of pointer
		else if (op == "&") {
				// C++20 [expr.unary.op]/3: & applies to the undecayed operand
				// lvalue. For an array object the result is a pointer-to-array
				// ([dcl.ptr]/1), not a second pointer level over the decayed
				// first-element pointer.
			TypeSpecifierNode result = operand_type;
			if (operand_node.is<ExpressionNode>() &&
				std::holds_alternative<IdentifierNode>(operand_node.as<ExpressionNode>())) {
				if (auto addr_symbol = lookup_symbol(
						std::get<IdentifierNode>(operand_node.as<ExpressionNode>())
							.nameHandle());
					addr_symbol.has_value()) {
					if (const DeclarationNode* addr_decl =
							get_decl_from_symbol(*addr_symbol);
						addr_decl != nullptr) {
						result = addr_decl->type_specifier_node();
						applyDeclarationArrayBoundsToTypeSpec(*addr_decl, result, *this);
					}
				}
			}
			if (orderedDeclaratorIsArrayObject(result)) {
				// C++20 [expr.unary.op]/3: &array keeps the array object and adds a
				// pointer wrapper outside it. Only the ordered spine can describe
				// an interleaved element such as int (*[N])[M].
				result.prepend_ordered_declarator_component(DeclaratorComponent::pointer(CVQualifier::None));
				result.set_reference_qualifier(ReferenceQualifier::None);
				return result;
			}
			const bool operand_is_object_array =
				result.is_array() &&
				!result.has_pointee_array_declarator() &&
				!result.is_reference();
			if (operand_is_object_array) {
				result.set_pointee_array_declarator(true);
			}
			result.set_reference_qualifier(ReferenceQualifier::None);
			result.add_pointer_level();
			return result;
		}

		// Fallback: treat unary + on captureless lambda objects as decay to function pointer using struct info
		if (op == "+" && operand_type.category() == TypeCategory::Struct) {
			const TypeInfo* type_info = tryGetTypeInfo(operand_type.type_index());
			const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
			if (struct_info && isLambdaClosureStruct(*struct_info)) {
				if (auto fp_type = build_function_pointer_type_from_struct(*struct_info, operand_type.token())) {
					return *fp_type;
				}
			}
		}

		if (op == "!") {
			return TypeSpecifierNode(
				nativeTypeIndex(TypeCategory::Bool),
				SizeInBits{get_type_size_bits(TypeCategory::Bool)},
				Token{},
				CVQualifier::None,
				ReferenceQualifier::None);
		}

		// C++20 [expr.unary.op]: unary +, -, and ~ promote small integral
		// operands to int before the result type is observed by auto/decltype.
		if ((op == "+" || op == "-" || op == "~") &&
			operand_type.runtime_pointer_depth() == 0 &&
			!operand_type.is_array() &&
			!operand_type.is_reference() &&
			(isIntegralType(operand_type.category()) || operand_type.category() == TypeCategory::Bool)) {
			const TypeCategory promoted_category = promote_integer_type(operand_type.category());
			if (promoted_category != operand_type.category()) {
				return TypeSpecifierNode(
					nativeTypeIndex(promoted_category),
					SizeInBits{get_type_size_bits(promoted_category)},
					operand_type.token(),
					CVQualifier::None,
					ReferenceQualifier::None);
			}
		}

		// For other unary operators (+, -, !, ~, ++, --), return the operand type
		return operand_type;
	} else if (auto call_info_opt = CallInfo::tryFrom(expr)) {
		if (const auto* call_expr = std::get_if<CallExprNode>(&expr);
			call_expr != nullptr) {
			auto has_concrete_return_hint = [&]() {
				return call_expr->has_parser_return_type_hint() &&
					!typeSpecStillUsesDependentPlaceholder(
						call_expr->parser_return_type_hint().value()) &&
					!isPlaceholderAutoType(
						call_expr->parser_return_type_hint().value().category()) &&
					call_expr->parser_return_type_hint().value().category() !=
						TypeCategory::Invalid;
			};
			if (call_expr->has_dependent_qualified_lookup_record() &&
				!has_concrete_return_hint()) {
				// A dependent qualified call's return type is not fixed until
				// instantiation. A concrete parser hint is the same signal used
				// for dependent-unqualified calls after POI completion.
				return std::nullopt;
			}
			if (call_expr->has_dependent_unqualified_lookup_record()) {
				const DependentUnqualifiedCallLookupRecord& dependent_record =
					*call_expr->dependent_unqualified_lookup_record();
				const bool has_completed_poi =
					dependent_record.point_of_instantiation_function != nullptr;
				if (!has_completed_poi && !has_concrete_return_hint()) {
					// Still definition-bound only; return type is not fixed yet.
					return std::nullopt;
				}
			}
		}
		const CallInfo& call_info = *call_info_opt;
		const DeclarationNode& callee_decl = *call_info.declaration;
		auto normalize_alias_return_type = [&](TypeSpecifierNode& type) {
			const ResolvedAliasTypeInfo return_alias_info = resolveAliasTypeInfo(type.type_index());
			if (return_alias_info.type_index.is_valid()) {
				type.set_type_index(return_alias_info.type_index.withCategory(return_alias_info.typeEnum()));
			}
			type.add_pointer_levels(static_cast<int>(return_alias_info.pointer_depth));
			if (type.reference_qualifier() == ReferenceQualifier::None &&
				return_alias_info.reference_qualifier != ReferenceQualifier::None) {
				type.set_reference_qualifier(return_alias_info.reference_qualifier);
			}
			if (!type.has_function_signature() && return_alias_info.function_signature.has_value()) {
				type.set_function_signature(*return_alias_info.function_signature);
			}
			if (return_alias_info.has_member_class_owner()) {
				applyResolvedAliasMemberOwner(type, return_alias_info);
			} else if (return_alias_info.member_class_name.has_value()) {
				type.set_member_class_name(*return_alias_info.member_class_name);
			}
			if (!return_alias_info.array_dimensions.empty()) {
				type.set_array_dimensions(return_alias_info.array_dimensions);
			}
			if (const int resolved_size_bits = getTypeSpecSizeBits(type); resolved_size_bits > 0) {
				type.set_size_in_bits(resolved_size_bits);
			}
		};
		auto should_prefer_struct_member_return_type =
			[](const TypeSpecifierNode& current,
			   const TypeSpecifierNode& candidate) {
				if (typeSpecStillUsesDependentPlaceholder(current) &&
					!typeSpecStillUsesDependentPlaceholder(candidate)) {
					return true;
				}
				if (!current.type_index().is_valid() && candidate.type_index().is_valid()) {
					return true;
				}
				if (current.reference_qualifier() == ReferenceQualifier::None &&
					candidate.reference_qualifier() != ReferenceQualifier::None) {
					return true;
				}
				if (current.runtime_pointer_depth() == 0 && candidate.runtime_pointer_depth() > 0) {
					return true;
				}
				if (!current.has_function_signature() && candidate.has_function_signature()) {
					return true;
				}
				if (!current.has_member_class() && candidate.has_member_class()) {
					return true;
				}
				// Array alias targets are not promoted to an ordered declarator, so
				// the caller's preference still compares the flat extent list.
				if (current.array_dimensions().empty() &&
					!candidate.array_dimensions().empty()) {
					return true;
				}
				return false;
			};
		TypeSpecifierNode return_type;
		if (call_info.function_declaration) {
			return_type =
				call_info.function_declaration->decl_node().type_specifier_node();
		} else if (call_info.parser_return_type_hint != nullptr &&
				   call_info.parser_return_type_hint->has_value()) {
			return_type = call_info.parser_return_type_hint->value();
		} else if (auto indirect_return_type =
					   FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
						   callee_decl.type_specifier_node(),
						   call_info.called_from);
				   indirect_return_type.has_value()) {
			return_type = *indirect_return_type;
		} else {
			return_type = callee_decl.type_specifier_node();
		}
		if (call_info.parser_return_type_hint != nullptr &&
			call_info.parser_return_type_hint->has_value()) {
			const TypeSpecifierNode& parser_return_type_hint =
				call_info.parser_return_type_hint->value();
			if (should_prefer_struct_member_return_type(
					return_type,
					parser_return_type_hint)) {
				return_type = parser_return_type_hint;
			}
		}
		if (std::optional<TypeSpecifierNode> resolved_alias_return_type =
				FlashCpp::ParserFunctionTypeHelpers::tryResolveTypeFromRegisteredAlias(
					return_type);
			resolved_alias_return_type.has_value() &&
			should_prefer_struct_member_return_type(
				return_type,
				*resolved_alias_return_type)) {
			return_type = *resolved_alias_return_type;
		}

		auto update_return_type_from_struct = [&](const StructTypeInfo* struct_info) {
			if (!struct_info || !call_info.function_declaration) {
				return;
			}
			std::string_view func_name = call_info.function_declaration->decl_node().identifier_token().value();
			for (const auto& member_func : struct_info->member_functions) {
				if (member_func.getName() == StringTable::getOrInternStringHandle(func_name) &&
					member_func.function_decl.is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& real_func =
						member_func.function_decl.as<FunctionDeclarationNode>();
					const TypeSpecifierNode& candidate_return_type =
						real_func.decl_node().type_specifier_node();
					if (should_prefer_struct_member_return_type(
							return_type,
							candidate_return_type)) {
						return_type = candidate_return_type;
					}
					return;
				}
			}
		};

		if (call_info.has_receiver && call_info.receiver.is<ExpressionNode>()) {
			auto object_type_opt = get_expression_type(call_info.receiver);
			if (object_type_opt.has_value()) {
				update_return_type_from_struct(tryGetStructTypeInfo(object_type_opt->type_index()));
			}
		}
		if (call_info.function_declaration) {
			if (const std::string_view parent_struct_name = call_info.function_declaration->parent_struct_name();
				!parent_struct_name.empty()) {
				auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(parent_struct_name));
				if (type_it != getTypesByNameMap().end()) {
					update_return_type_from_struct(type_it->second->getStructInfo());
				}
			}
		}

		normalize_alias_return_type(return_type);
		return return_type;
	} else if (std::holds_alternative<LambdaExpressionNode>(expr)) {
		// For lambda expressions, return the closure struct type
		const auto& lambda = std::get<LambdaExpressionNode>(expr);
		auto closure_name = lambda.generate_lambda_name();

		// Look up the closure type in the type system
		auto type_it = getTypesByNameMap().find(closure_name);
		if (type_it != getTypesByNameMap().end()) {
			const TypeInfo* closure_type = type_it->second;
			// Get closure size in bits from struct info
			SizeInBits closure_size_bits{64}; // Default to pointer size
			if (closure_type->getStructInfo()) {
				closure_size_bits = closure_type->getStructInfo()->sizeInBits();
			}
			return TypeSpecifierNode(closure_type->type_index_.withCategory(TypeCategory::Struct), closure_size_bits, lambda.lambda_token(), CVQualifier::None, ReferenceQualifier::None);
		}

		throw InternalError("Lambda expression type lookup reached an unregistered closure type");
	} else if (std::holds_alternative<ConstructorCallNode>(expr)) {
		// For constructor calls like Widget(42), return the type being constructed
		const auto& ctor_call = std::get<ConstructorCallNode>(expr);
		return ctor_call.type_node();
	} else if (std::holds_alternative<InitializerListConstructionNode>(expr)) {
		const auto& init_list = std::get<InitializerListConstructionNode>(expr);
		if (init_list.target_type().is<TypeSpecifierNode>()) {
			return init_list.target_type().as<TypeSpecifierNode>();
		}
		return std::nullopt;
	} else if (std::holds_alternative<StaticCastNode>(expr)) {
		// For cast expressions like (Type)expr or static_cast<Type>(expr), return the target type
		const auto& cast = std::get<StaticCastNode>(expr);
		return cast.target_type();
	} else if (std::holds_alternative<DynamicCastNode>(expr)) {
		// For dynamic_cast<Type>(expr), return the target type
		const auto& cast = std::get<DynamicCastNode>(expr);
		return cast.target_type();
	} else if (std::holds_alternative<ConstCastNode>(expr)) {
		// For const_cast<Type>(expr), return the target type
		const auto& cast = std::get<ConstCastNode>(expr);
		return cast.target_type();
	} else if (std::holds_alternative<ReinterpretCastNode>(expr)) {
		// For reinterpret_cast<Type>(expr), return the target type
		const auto& cast = std::get<ReinterpretCastNode>(expr);
		return cast.target_type();
	} else if (std::holds_alternative<MemberAccessNode>(expr)) {
		// For member access expressions like obj.member or (*ptr).member
		const auto& member_access = std::get<MemberAccessNode>(expr);
		const ASTNode& object_node = member_access.object();
		std::string_view member_name = member_access.member_name();

		// Get the type of the object. Implicit member accesses are represented as
		// this->member, but `this` itself is not inserted into the symbol table.
		// Handle that case directly from the active member-function context.
		std::optional<TypeSpecifierNode> object_type_opt;
		if (object_node.is<ExpressionNode>()) {
			const ExpressionNode& object_expr = object_node.as<ExpressionNode>();
			if (std::holds_alternative<IdentifierNode>(object_expr)) {
				const IdentifierNode& object_ident = std::get<IdentifierNode>(object_expr);
				if (object_ident.name() == "this" &&
					!member_function_context_stack_.empty() &&
					member_function_context_stack_.back().has_implicit_this) {
					const auto& member_ctx = member_function_context_stack_.back();
				if (const TypeInfo* type_info = tryGetTypeInfo(member_ctx.struct_type_index)) {
						object_type_opt = TypeSpecifierNode(type_info->type_index_.withCategory(TypeCategory::Struct), type_info->sizeInBits(), Token{}, currentMemberFunctionThisCv(), ReferenceQualifier::None);
					}
				}
			}
		}
		if (!object_type_opt.has_value()) {
			object_type_opt = get_expression_type(object_node);
		}
		if (!object_type_opt.has_value()) {
			return std::nullopt;
		}

		const TypeSpecifierNode& object_type = *object_type_opt;

		// Handle struct/class member access
		if (is_struct_type(object_type.category())) {
			size_t struct_type_index = object_type.type_index().index();
			if (tryGetTypeInfo(TypeIndex{struct_type_index})) {
				// Look up the member
				auto member_result = FlashCpp::gLazyMemberResolver.resolve(TypeIndex{struct_type_index}, StringTable::getOrInternStringHandle(std::string(member_name)));
				if (member_result) {
					// Return the member's type
					// member->size is in bytes, TypeSpecifierNode expects bits
					TypeSpecifierNode member_type = typeSpecifierFromStructMemberProjection(*member_result.member);
					const ReferenceQualifier object_value_category = member_access.is_arrow() ? ReferenceQualifier::LValueReference :
						expressionValueCategoryQualifier(object_node);
					apply_member_access_value_category(member_type, object_type, member_access.is_arrow(),
						member_result.member->member_cv_qualifier, !suppress_member_access_value_category_, object_value_category);
					return member_type;
				}

				// Static data members may be named through an object expression.
				// Preserve their published canonical declarator when parser-side
				// overload resolution asks for the member expression's type.
				const StringHandle static_member_name =
					StringTable::getOrInternStringHandle(member_name);
				if (const TypeInfo* type_info = tryGetTypeInfo(TypeIndex{struct_type_index})) {
					if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
						instantiateLazyStaticMember(struct_info->name, static_member_name);
						const StructStaticMember* static_member =
							struct_info->findStaticMemberRecursive(static_member_name).first;
						if (static_member != nullptr) {
							return materializeStaticMemberTypeSpecifier(
								requireFrontendContext().canonicalTypes(),
								*static_member,
								Token{});
						}
					}
				}
			}
		}
	} else if (std::holds_alternative<PointerToMemberAccessNode>(expr)) {
		const auto& pointer_to_member_access = std::get<PointerToMemberAccessNode>(expr);
		auto object_type_opt = get_expression_type(pointer_to_member_access.object());
		if (!object_type_opt.has_value()) {
			return std::nullopt;
		}
		auto member_pointer_type_opt = get_expression_type(pointer_to_member_access.member_pointer());
		if (!member_pointer_type_opt.has_value()) {
			return std::nullopt;
		}

		const TypeSpecifierNode& member_pointer_type = *member_pointer_type_opt;
		if (FrontendContext* active = FrontendContext::active()) {
			noteCanonicalShapeImport(active->canonicalTypes(), member_pointer_type,
				CanonicalShapeSite::Parser_Expr_QualLookup_PointerDepth);
		}
		if (member_pointer_type.has_member_object_pointee()) {
			// The published pointee is the designated member's complete type. It
			// keeps array bounds that the flat member-pointer projection lacks.
			TypeSpecifierNode result = member_pointer_type.member_object_pointee();
			const ReferenceQualifier object_value_category = pointer_to_member_access.is_arrow() ? ReferenceQualifier::LValueReference :
				expressionValueCategoryQualifier(pointer_to_member_access.object());
			apply_member_access_value_category(result, *object_type_opt, pointer_to_member_access.is_arrow(), CVQualifier::None, true, object_value_category);
			return result;
		}
		if (!member_pointer_type.has_member_class() || member_pointer_type.pointer_depth() == 0 || member_pointer_type.is_member_function_pointer() ||
			member_pointer_type.has_function_signature()) {
			return std::nullopt;
		}

		// [expr.mptr.oper]: the result is the designated member. A member pointer
		// is not a canonical Pointer, so read the published member-pointer shape
		// rather than peeling the flat pointer levels.
		CanonicalTypeTable& canonical_table = requireFrontendContext().canonicalTypes();
		CanonicalTypeTransaction canonical_transaction(canonical_table);
		const CanonicalTypeImport imported = importCanonicalType(canonical_table, member_pointer_type);
		if (imported.status != CanonicalTypeImportStatus::Supported &&
			imported.status != CanonicalTypeImportStatus::UnmigratedNominal &&
			imported.status != CanonicalTypeImportStatus::UnmigratedCallable) {
			throw InternalError(std::string(StringBuilder()
				.append("canonical member-pointer import status: ")
				.append(canonicalTypeImportStatusName(imported.status))
				.commit()));
		}
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			const std::optional<TypeId> pointee = canonicalMemberPointerPointee(canonical_table, imported.type);
			if (!pointee.has_value()) {
				throw InternalError("canonical member-pointer pointee is missing");
			}
			TypeSpecifierNode result(
				member_pointer_type.type_index(),
				member_pointer_type.qualifier(),
				member_pointer_type.sizeBits(),
				member_pointer_type.token(),
				member_pointer_type.cv_qualifier());
			projectCanonicalDerivedShape(result, canonical_table, *pointee, DerivedArrayRankZero::ClearArray);
			canonical_transaction.commit();
			const ReferenceQualifier object_value_category = pointer_to_member_access.is_arrow() ? ReferenceQualifier::LValueReference :
				expressionValueCategoryQualifier(pointer_to_member_access.object());
			apply_member_access_value_category(result, *object_type_opt, pointer_to_member_access.is_arrow(), CVQualifier::None, true,
				object_value_category);
			return result;
		}
		canonical_transaction.rollback();
		// Missing canonical shape: UnmigratedCallable or UnmigratedNominal member
		// pointer. The flat peel remains until flat-projection-field-deletion.
		TypeSpecifierNode result(
			member_pointer_type.type_index(),
			member_pointer_type.qualifier(),
			member_pointer_type.sizeBits(),
			member_pointer_type.token(),
			member_pointer_type.cv_qualifier());
		for (size_t level = 1; level < member_pointer_type.pointer_depth(); ++level) {
			result.add_pointer_level(member_pointer_type.pointer_levels()[level].cv_qualifier);
		}
		if (member_pointer_type.has_pointee_array_declarator()) {
			result.set_pointee_array_declarator(true);
			result.set_pointee_array_dimensions(member_pointer_type.array_dimensions());
		} else if (member_pointer_type.is_array()) {
			result.set_array_dimensions(member_pointer_type.array_dimensions());
		}
		const ReferenceQualifier object_value_category = pointer_to_member_access.is_arrow() ? ReferenceQualifier::LValueReference :
			expressionValueCategoryQualifier(pointer_to_member_access.object());
		apply_member_access_value_category(result, *object_type_opt, pointer_to_member_access.is_arrow(), CVQualifier::None, true,
			object_value_category);
		return result;
	} else if (std::holds_alternative<NoexceptExprNode>(expr)) {
		return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
	} else if (std::holds_alternative<ThrowExpressionNode>(expr)) {
		return std::nullopt;
	} else if (std::holds_alternative<PseudoDestructorCallNode>(expr)) {
		// Pseudo-destructor call (obj.~Type()) always returns void
		const auto& dtor_call = std::get<PseudoDestructorCallNode>(expr);
		return TypeSpecifierNode(TypeCategory::Void, TypeQualifier::None, 0, dtor_call.type_name_token(), CVQualifier::None);
	} else if (std::holds_alternative<SizeofExprNode>(expr) ||
			   std::holds_alternative<SizeofPackNode>(expr) ||
			   std::holds_alternative<AlignofExprNode>(expr) ||
			   std::holds_alternative<OffsetofExprNode>(expr)) {
		// size_t is unsigned long long on LLP64 (Windows) and unsigned long on LP64 (Linux/macOS).
		const TypeCategory size_t_cat = (g_target_data_model == TargetDataModel::LLP64)
			? TypeCategory::UnsignedLongLong
			: TypeCategory::UnsignedLong;
		return TypeSpecifierNode(
			size_t_cat,
			TypeQualifier::None,
			get_type_size_bits(size_t_cat),
			Token{},
			CVQualifier::None);
	} else if (std::holds_alternative<TernaryOperatorNode>(expr)) {
		// For ternary expressions (cond ? true_expr : false_expr), determine the common type
		// This is important for decltype(true ? expr1 : expr2) patterns used in <type_traits>
		const auto& ternary = std::get<TernaryOperatorNode>(expr);

		// Get types of both branches
		auto true_type_opt = get_expression_type(ternary.true_expr());
		auto false_type_opt = get_expression_type(ternary.false_expr());

		// If both types are available, determine the common type
		if (true_type_opt.has_value() && false_type_opt.has_value()) {
			const TypeSpecifierNode& true_type = *true_type_opt;
			const TypeSpecifierNode& false_type = *false_type_opt;

			// C++20 [expr.cond]: a null pointer constant combines with a
			// pointer-to-member branch to yield that member-pointer type.
			const bool true_is_null = true_type.category() == TypeCategory::Nullptr;
			const bool false_is_null = false_type.category() == TypeCategory::Nullptr;
			if (true_is_null != false_is_null) {
				const TypeSpecifierNode& non_null_type = true_is_null ? false_type : true_type;
				if (non_null_type.has_member_class() || non_null_type.category() == TypeCategory::MemberObjectPointer ||
					non_null_type.category() == TypeCategory::MemberFunctionPointer) {
					return non_null_type;
				}
			}

			// If both types are the same, return that type
			if (true_type.type() == false_type.type() &&
				true_type.type_index() == false_type.type_index() &&
				true_type.has_same_pointer_shape(false_type)) {
				// Return the common type (prefer the true branch for reference/const qualifiers)
				return true_type;
			}

			// Handle common type conversions for arithmetic types
			if (!is_struct_type(true_type.category()) &&
				!is_struct_type(false_type.category())) {
				// For arithmetic types, use usual arithmetic conversions
				// Return the larger type (in terms of bit width)
				if (true_type.size_in_bits() >= false_type.size_in_bits()) {
					return true_type;
				} else {
					return false_type;
				}
			}

			// For mixed struct types, we can't easily determine the common type
			// In template context, this might be a dependent type
			// Return the true branch type as fallback
			return true_type;
		}

		// If only one type is available, return that
		if (true_type_opt.has_value()) {
			return true_type_opt;
		}
		if (false_type_opt.has_value()) {
			return false_type_opt;
		}

		// Both types unavailable - return nullopt
		return std::nullopt;
	} else if (std::holds_alternative<QualifiedIdentifierNode>(expr)) {
		// For qualified identifiers like MakeUnsigned::List<int, char>::size
		// We need to look up the type of the static member
		const auto& qual_id = std::get<QualifiedIdentifierNode>(expr);
		NamespaceHandle ns_handle = qual_id.namespace_handle();
		std::string_view member_name = qual_id.name();

		if (!ns_handle.isGlobal()) {
			// Get the struct name (the namespace handle's name is the last component)
			std::string_view struct_name = gNamespaceRegistry.getName(ns_handle);

			// Try to find the struct in getTypesByNameMap()
			auto struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name));

			// If not found directly, try building full qualified name
			if (struct_type_it == getTypesByNameMap().end() && gNamespaceRegistry.getDepth(ns_handle) > 1) {
				std::string_view full_qualified_name = gNamespaceRegistry.getQualifiedName(ns_handle);
				struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(full_qualified_name));
			}
			auto resolveTemplateParameterQualifiedOwner = [&]() -> const TypeInfo* {
				if (!is_template_parameter(struct_name) ||
					member_function_context_stack_.empty()) {
					return nullptr;
				}
				const auto& member_ctx = member_function_context_stack_.back();
				const TypeInfo* current_type_info = tryGetTypeInfo(member_ctx.struct_type_index);
				if (!current_type_info) {
					return nullptr;
				}
				const TypeInfo::TemplateArgInfo* bound_arg =
					current_type_info->findLegacyInstantiationArgByName(struct_name);
				return bound_arg ? tryGetTypeInfo(bound_arg->type_index) : nullptr;
			};
			if (struct_type_it == getTypesByNameMap().end()) {
				if (const TypeInfo* bound_type_info =
						resolveTemplateParameterQualifiedOwner()) {
					struct_type_it = getTypesByNameMap().find(bound_type_info->name());
				}
			}

			if (struct_type_it != getTypesByNameMap().end() && struct_type_it->second != nullptr &&
				(struct_type_it->second->isStruct() || struct_type_it->second->isTemplateInstantiation())) {
				const StructTypeInfo* struct_info = struct_type_it->second->getStructInfo();
				if (struct_info == nullptr) {
					struct_info = tryGetStructTypeInfo(
						struct_type_it->second->registeredTypeIndex());
				}
				if (struct_info) {
					// Trigger lazy static member instantiation if needed
					StringHandle member_name_handle = StringTable::getOrInternStringHandle(std::string(member_name));
					instantiateLazyStaticMember(struct_info->name, member_name_handle);

					// Look for static member
					auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(member_name_handle);
					if (static_member && owner_struct) {
						return materializeStaticMemberTypeSpecifier(
							requireFrontendContext().canonicalTypes(),
							*static_member,
							Token{});
					}

					// In unevaluated operands such as sizeof(Struct::member), accept qualified
					// non-static data members and report their declared type without requiring
					// an object expression.
					auto member_result = FlashCpp::gLazyMemberResolver.resolve(
						struct_type_it->second->type_index_,
						member_name_handle);
					if (member_result) {
						TypeSpecifierNode member_type = typeSpecifierFromStructMemberProjection(*member_result.member);
						if (member_result.member->function_signature.has_value()) {
							const FunctionSignature& signature =
								*member_result.member->function_signature;
							if (member_type.is_member_function_pointer()) {
								if (!signature.class_name.isValid()) {
									throw InternalError(
										"Canonical member function pointer is missing owner metadata");
								}
								member_type.set_member_class_name(signature.class_name);
							}
							member_type.set_function_signature(signature);
						}
						return member_type;
					}
				}
			} else if (struct_type_it != getTypesByNameMap().end() && struct_type_it->second->getEnumInfo()) {
				// C++20 [basic.lookup.argdep]/2: for enum-typed arguments (e.g. Ns::Color::Red),
				// return a TypeSpecifierNode with TypeCategory::Enum and the enum's type_index so ADL
				// can find functions in the enum's associated namespace.
				const TypeInfo* enum_type_info = struct_type_it->second;
				TypeSpecifierNode enum_type(TypeCategory::Enum, TypeQualifier::None,
											enum_type_info->getEnumInfo()->sizeInBits().value, Token{}, CVQualifier::None);
				enum_type.set_type_index(enum_type_info->type_index_);
				return enum_type;
			}
		}

		// Namespace-scope variables and free functions resolve through qualified
		// symbol lookup. Return the declared type so a non-projectable ordered
		// declarator survives into overload resolution and lowering instead of
		// falling back to an untyped placeholder.
		if (std::optional<TypeSpecifierNode> function_template_type =
				tryBuildFunctionTemplateAddressType(qual_id);
			function_template_type.has_value()) {
			return function_template_type;
		}

		if (std::optional<ASTNode> qualified_symbol =
				gSymbolTable.lookup_qualified(qual_id.qualifiedIdentifier());
			qualified_symbol.has_value()) {
			if (const FunctionDeclarationNode* func_decl =
					FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(*qualified_symbol)) {
				return FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(*func_decl);
			}
			if (const DeclarationNode* decl = get_decl_from_symbol(*qualified_symbol)) {
				TypeSpecifierNode type = decl->type_specifier_node();
				if (decl->has_outer_array_extents()) {
					applyDeclarationArrayBoundsToTypeSpec(*decl, type, *this);
				}
				return type;
			}
		}
	}
	if (std::holds_alternative<NewExpressionNode>(expr)) {
		return newExpressionResultType(std::get<NewExpressionNode>(expr));
	}
	// Add more cases as needed

	return std::nullopt;
}

// [expr.new]: new T is T*. The runtime bound of new T[n] is outside the type
// specifier, so that result points at T. A typedef of an array allocates the
// array, and the result points at its initial element: one outermost bound is
// removed. Cv on the allocated object stays on that object.
std::optional<TypeSpecifierNode> newExpressionResultType(const NewExpressionNode& new_expr) {
	if (!new_expr.type_node().is<TypeSpecifierNode>()) {
		return std::nullopt;
	}
	TypeSpecifierNode result = new_expr.type_node().as<TypeSpecifierNode>();
	if (result.is_reference() || !result.ordered_declarator_has_legacy_projection()) {
		return std::nullopt;
	}
	result.clear_ordered_declarator();
	result.set_reference_qualifier(ReferenceQualifier::None);
	// [expr.new]: the result points at the initial element of an allocated
	// array, so the outermost bound becomes the result pointer and any remaining
	// bounds stay on that element. The ordered spine expresses that interleaving;
	// flattening it would have to guess which bound belongs to the pointer.
	if (result.is_array() && !result.has_pointee_array_declarator()) {
		promoteDeclaratorShapeToOrdered(result);
		decayOrderedArrayToPointer(result);
		return result;
	}
	result.add_pointer_level(CVQualifier::None);
	return result;
}

// Helper function to deduce the type of an expression for auto type deduction
Parser::ExpressionTypeDeductionResult Parser::deduce_type_from_expression(const ASTNode& expr) {
	auto type_spec_opt = get_expression_type(expr);
	if (type_spec_opt.has_value()) {
		return {ExpressionTypeDeductionStatus::Deduced, type_spec_opt->type()};
	}

	if (isDependentTemplateContext() &&
		expressionTypeDeductionIsStillDependent(expr)) {
		return {ExpressionTypeDeductionStatus::StillDependent, TypeCategory::Auto};
	}

	return {ExpressionTypeDeductionStatus::Failed, TypeCategory::Invalid};
}

// Helper function to deduce and update auto return type from function body
void Parser::deduce_and_update_auto_return_type(FunctionDeclarationNode& func_decl) {
	// Check if the return type is auto
	DeclarationNode& decl_node = func_decl.decl_node();
	const TypeSpecifierNode& return_type = decl_node.type_specifier_node();

	FLASH_LOG(Parser, Debug, "deduce_and_update_auto_return_type called for function: ",
			  decl_node.identifier_token().value(), " return_type=", (int)return_type.type());

	if (!isPlaceholderAutoType(return_type.type())) {
		return;	// Not an auto return type, nothing to do
	}
	func_decl.set_deduced_placeholder_return_type(return_type.type());

	// Prevent infinite recursion: check if we're already deducing this function's type
	if (functions_being_deduced_.count(&func_decl) > 0) {
		FLASH_LOG(Parser, Debug, "  Already deducing this function, skipping to prevent recursion");
		return;
	}

	// Add this function to the set of functions being deduced
	functions_being_deduced_.insert(&func_decl);

	// RAII guard to remove the function from the set when we exit
	auto guard = ScopeGuard([this, &func_decl]() {
		functions_being_deduced_.erase(&func_decl);
	});

	// Get the function body
	const std::optional<ASTNode>& body_opt = func_decl.get_definition();
	if (!body_opt.has_value()) {
		FLASH_LOG(Parser, Debug, "  No body or invalid body");
		return;	// No body
	}

	// Walk through the function body to find return statements
	const ASTNode& body = *body_opt;
	std::optional<TypeSpecifierNode> deduced_type;
	std::vector<std::pair<TypeSpecifierNode, Token>> all_return_types;  // Track all return types for validation
	bool has_still_dependent_return = false;
	bool has_unresolved_return_expression = false;
	std::unordered_map<std::string_view, ConstExpr::EvalResult> constexpr_locals;

	auto make_void_return_type = [&]() {
		TypeSpecifierNode void_type(TypeCategory::Void, TypeQualifier::None, 0, decl_node.identifier_token(), CVQualifier::None);
		void_type.set_type_index(nativeTypeIndex(TypeCategory::Void));
		return void_type;
	};
	auto normalize_return_type_identity = [](const TypeSpecifierNode& type) {
		if (std::optional<TypeSpecifierNode> canonical_builtin =
				makeCanonicalBuiltinTypeSpecifier(type)) {
			return *canonical_builtin;
		}
		const TypeInfo* type_info = tryGetTypeInfo(type.type_index());
		if (type_info == nullptr) {
			return type;
		}
		ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
			type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
		if (resolved_alias.terminal_type_info == nullptr ||
			typeIndexContainsDependentPlaceholder(resolved_alias.type_index)) {
			return type;
		}
		return resolveTypeInfoToTypeSpec(*resolved_alias.terminal_type_info, type);
	};

	FlashCpp::SymbolTableScope deduction_function_scope(ScopeType::Function);
	for (const ASTNode& parameter : func_decl.parameter_nodes()) {
		if (const DeclarationNode* parameter_decl = get_decl_from_symbol(parameter)) {
			gSymbolTable.insert(
				parameter_decl->identifier_token().handle(),
				parameter);
		}
	}

	// Recursive lambda to search for return statements
	auto find_return_statements = [&](const auto& self, const ASTNode& node) -> void {
		if (node.is<ReturnStatementNode>()) {
			const ReturnStatementNode& ret = node.as<ReturnStatementNode>();
			if (ret.expression().has_value()) {
				auto expr_type_opt = get_expression_type(*ret.expression());
				const bool expression_is_dependent =
					expressionTypeDeductionIsStillDependent(*ret.expression());
				if (expr_type_opt.has_value()) {
					// Store this return type for validation
					TypeSpecifierNode normalized_type =
						finalizePlaceholderTypeDeduction(return_type.type(), *expr_type_opt);
					if (return_type.type() == TypeCategory::DeclTypeAuto) {
						normalized_type = semantic_analysis_
							.parserSemanticServices()
							.applyDecltypeAutoReturnValueCategory(
								*ret.expression(),
								std::move(normalized_type));
					}
					if (isPlaceholderAutoType(normalized_type.type()) ||
						typeSpecStillUsesDependentPlaceholder(normalized_type) ||
						(isDependentTemplateContext() &&
							 expression_is_dependent)) {
						// Expression type could be formed but remains dependent at this
						// stage; defer hard deduction/consistency checks for now.
						has_still_dependent_return = true;
					} else {
						all_return_types.emplace_back(
							normalize_return_type_identity(normalized_type),
							decl_node.identifier_token());

						// Set deduced type from first return
						if (!deduced_type.has_value()) {
							deduced_type = normalized_type;
							FLASH_LOG(Parser, Debug, "  Found return statement, deduced type: ",
									  (int)deduced_type->type(), " size: ", (int)deduced_type->size_in_bits());
						}
					}
				} else if (isDependentTemplateContext() && expression_is_dependent) {
					has_still_dependent_return = true;
				} else {
					has_unresolved_return_expression = true;
				}
			} else {
				TypeSpecifierNode void_type = make_void_return_type();
				all_return_types.emplace_back(void_type, ret.return_token());
				if (!deduced_type.has_value()) {
					deduced_type = void_type;
				}
			}
		} else if (node.is<BlockNode>()) {
			FlashCpp::SymbolTableScope block_scope(ScopeType::Block);
			auto saved_constexpr_locals = constexpr_locals;
			const BlockNode& block = node.as<BlockNode>();
			block.get_statements().visit([&](const ASTNode& stmt) {
				if (stmt.is<VariableDeclarationNode>()) {
					const auto& var = stmt.as<VariableDeclarationNode>();
					gSymbolTable.insert(
						var.declaration().identifier_token().handle(),
						stmt);
					if (var.is_constexpr() && var.initializer().has_value()) {
						ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
						eval_ctx.local_bindings = &constexpr_locals;
						ConstExpr::EvalResult init_result =
							ConstExpr::Evaluator::evaluate(*var.initializer(), eval_ctx);
						if (init_result.success()) {
							constexpr_locals[var.declaration().identifier_token().value()] =
								std::move(init_result);
						}
					}
				}
				self(self, stmt);
			});
			constexpr_locals = std::move(saved_constexpr_locals);
		} else if (node.is<IfStatementNode>()) {
			const IfStatementNode& if_stmt = node.as<IfStatementNode>();
			if (if_stmt.is_constexpr()) {
				ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
				eval_ctx.local_bindings = &constexpr_locals;
				ConstExpr::EvalResult eval_result =
					ConstExpr::Evaluator::evaluate(if_stmt.get_condition(), eval_ctx);
				const bool condition_is_dependent =
					eval_result.error_type == ConstExpr::EvalErrorType::TemplateDependentExpression ||
					expressionTypeDeductionIsStillDependent(if_stmt.get_condition());
				if (eval_result.success()) {
					if_stmt.set_constexpr_condition_value(eval_result.as_bool());
					if (eval_result.as_bool()) {
						if (if_stmt.get_then_statement().has_value()) {
							self(self, if_stmt.get_then_statement());
						}
					} else if (if_stmt.get_else_statement().has_value()) {
						self(self, *if_stmt.get_else_statement());
					}
					return;
				}
				if (condition_is_dependent) {
					has_still_dependent_return = true;
					return;
				}
			}
			if (if_stmt.get_then_statement().has_value()) {
				self(self, if_stmt.get_then_statement());
			}
			if (if_stmt.get_else_statement().has_value()) {
				self(self, *if_stmt.get_else_statement());
			}
		} else if (node.is<ForStatementNode>()) {
			const ForStatementNode& for_stmt = node.as<ForStatementNode>();
			if (for_stmt.get_body_statement().has_value()) {
				self(self, for_stmt.get_body_statement());
			}
		} else if (node.is<WhileStatementNode>()) {
			const WhileStatementNode& while_stmt = node.as<WhileStatementNode>();
			if (while_stmt.get_body_statement().has_value()) {
				self(self, while_stmt.get_body_statement());
			}
		} else if (node.is<DoWhileStatementNode>()) {
			const DoWhileStatementNode& do_while = node.as<DoWhileStatementNode>();
			if (do_while.get_body_statement().has_value()) {
				self(self, do_while.get_body_statement());
			}
		} else if (node.is<SwitchStatementNode>()) {
			const SwitchStatementNode& switch_stmt = node.as<SwitchStatementNode>();
			if (switch_stmt.get_body().has_value()) {
				self(self, switch_stmt.get_body());
			}
		} else if (node.is<CaseLabelNode>()) {
			const CaseLabelNode& case_node = node.as<CaseLabelNode>();
			if (case_node.has_statement()) {
				self(self, *case_node.get_statement());
			}
		} else if (node.is<DefaultLabelNode>()) {
			const DefaultLabelNode& default_node = node.as<DefaultLabelNode>();
			if (default_node.has_statement()) {
				self(self, *default_node.get_statement());
			}
		} else if (node.is<TryStatementNode>()) {
			const auto& try_stmt = node.as<TryStatementNode>();
			self(self, try_stmt.try_block());
			for (const auto& handler : try_stmt.catch_clauses()) {
				if (handler.is<CatchClauseNode>()) {
					self(self, handler.as<CatchClauseNode>().body());
				}
			}
		} else if (node.is<RangedForStatementNode>()) {
			const auto& ranged_for = node.as<RangedForStatementNode>();
			self(self, ranged_for.get_body_statement());
		}
		// Add more statement types as needed
	};

	// Search the function body
	find_return_statements(find_return_statements, body);

	if (has_still_dependent_return &&
		(func_decl.is_template_pattern() || isDependentTemplateContext() || !currentTemplateParamNames().empty())) {
		// A dependent return may become the same type as the concrete returns
		// after substitution. Validate the complete set when the specialization
		// is instantiated instead of comparing a partially materialized set.
		FLASH_LOG(Parser, Debug, "  Keeping auto return type unresolved in dependent template context");
		return;
	}
	if (has_unresolved_return_expression && !deduced_type.has_value()) {
		// Parser-time template-body replay can run before semantic parameter
		// bindings are available. Preserve the placeholder so sema can deduce the
		// return from the materialized body when no return type was available at
		// all; absence of parser type information is not equivalent to a function
		// with no value-return statements.
		return;
	}

	// Validate that all return statements have compatible types
	if (all_return_types.size() > 1) {
		const TypeSpecifierNode& first_type = all_return_types[0].first;
		for (size_t i = 1; i < all_return_types.size(); ++i) {
			const TypeSpecifierNode& current_type = all_return_types[i].first;
			if (first_type.category() != current_type.category() ||
				first_type.type_index() != current_type.type_index() ||
				first_type.runtime_pointer_depth() != current_type.runtime_pointer_depth() ||
				first_type.reference_qualifier() != current_type.reference_qualifier() ||
				first_type.cv_qualifier() != current_type.cv_qualifier()) {
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::AutoReturnTypeMismatch,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(decl_node.identifier_token()),
					std::string(StringBuilder()
						.append("function '")
						.append(decl_node.identifier_token().value())
						.append("' has inconsistent deduced auto return types: first return has type '")
						.append(type_to_string(first_type))
						.append("', but another return has type '")
						.append(type_to_string(current_type))
						.append("'")
						.commit()),
					{});
			}
		}
	}

	if (!deduced_type.has_value()) {
		deduced_type = make_void_return_type();
	}

	// If we found a deduced type, update the function declaration's return type
	if (deduced_type.has_value()) {
		decl_node.set_type_node(*deduced_type);

		FLASH_LOG(Parser, Debug, "  Updated return type to: ", (int)deduced_type->type(),
				  " size: ", (int)deduced_type->size_in_bits());

		// Log deduction for debugging
		FLASH_LOG(Parser, Debug, "Deduced auto return type for function '", decl_node.identifier_token().value(),
				  "': type=", (int)deduced_type->type(), " size=", (int)deduced_type->size_in_bits());
	}
}

// Helper function to count pack elements in template parameter packs
// Counts by looking up pack_name_0, pack_name_1, etc. in the symbol table
size_t Parser::count_pack_elements(std::string_view pack_name) const {
	size_t num_pack_elements = 0;
	StringBuilder param_name_builder;

	while (true) {
		// Build the parameter name: pack_name + "_" + index
		param_name_builder.append(pack_name);
		param_name_builder.append('_');
		param_name_builder.append(num_pack_elements);
		std::string_view param_name = param_name_builder.preview();

		// Check if this parameter exists in the symbol table
		auto lookup_result = gSymbolTable.lookup(param_name);
		param_name_builder.reset();	// Reset for next iteration

		if (!lookup_result.has_value()) {
			break;  // No more pack elements
		}
		num_pack_elements++;

		// Safety limit to prevent infinite loops
		if (num_pack_elements > MAX_PACK_ELEMENTS) {
			FLASH_LOG(Templates, Error, "Pack '", pack_name, "' expansion exceeded MAX_PACK_ELEMENTS (", MAX_PACK_ELEMENTS, ")");
			break;
		}
	}

	return num_pack_elements;
}

// Parse extern "C" { ... } block
ParseResult Parser::parse_extern_block(Linkage linkage) {
	// Expect '{'
	if (!consume("{"_tok)) {
		return ParseResult::error("Expected '{' after extern linkage specification", current_token_);
	}

	// Save the current linkage and set the new one
	Linkage saved_linkage = current_linkage_;
	const bool saved_direct_linkage_specification = direct_linkage_specification_declaration_;
	current_linkage_ = linkage;
	direct_linkage_specification_declaration_ = false;

	// Save the current AST size to know which nodes were added by this block
	size_t ast_size_before = ast_nodes_.size();

	// Parse declarations until '}' by calling parse_top_level_node() repeatedly
	// This ensures extern "C" blocks support exactly the same constructs as file scope
	while (!peek().is_eof() && peek() != "}"_tok) {

		ParseResult result = parse_top_level_node();

		if (result.is_error()) {
			current_linkage_ = saved_linkage;  // Restore linkage before returning error
			direct_linkage_specification_declaration_ = saved_direct_linkage_specification;
			return result;
		}

		// parse_top_level_node() already adds nodes to ast_nodes_, so we don't need to do it here
	}

	// Restore the previous linkage
	current_linkage_ = saved_linkage;
	direct_linkage_specification_declaration_ = saved_direct_linkage_specification;

	if (!consume("}"_tok)) {
		return ParseResult::error("Expected '}' after extern block", current_token_);
	}

	// Create a block node containing all declarations parsed in this extern block
	auto [block_node, block_ref] = create_node_ref(BlockNode());

	// Move user-written nodes added during this block into the BlockNode. Late
	// materialization may be triggered while parsing a declaration in the block;
	// those roots belong to the parser's top-level lifecycle and must remain in
	// ast_nodes_ (and in the pending semantic-root queue).
	for (size_t i = ast_size_before; i < ast_nodes_.size(); ++i) {
		if (!isInstantiatedNode(i)) {
			block_ref.add_statement_node(ast_nodes_[i]);
		}
	}

	// Remove only user nodes from the tail, keeping the tracking vector and
	// instantiated-node identity set consistent.
	for (size_t i = ast_nodes_.size(); i > ast_size_before;) {
		--i;
		if (!isInstantiatedNode(i)) {
			eraseTopLevelNodeAt(i);
		}
	}

	return ParseResult::success(block_node);
}

// Helper function to get the size of a type in bits
// Helper function to check if two types are compatible (same type, ignoring qualifiers)
bool Parser::are_types_compatible(const TypeSpecifierNode& type1, const TypeSpecifierNode& type2) const {
	// Canonical-first: two operands that both publish an identity compare by that
	// identity. Top-level cv and references stay outside the value-type compare;
	// per-level pointer cv is part of the identity, so `int* const*` and `int**`
	// are not compatible. The flat fields below still decide the shapes that have
	// no publishable identity (unresolved template parameters, pre-deduction auto,
	// opaque nominal indexes).
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const FlashCpp::CanonicalIdentityVerdict verdict = FlashCpp::canonicalTypeIdentityVerdict(
		table, type1, type2, FlashCpp::CanonicalIdentityMode::IgnoringTopCvAndReference);
	if (verdict != FlashCpp::CanonicalIdentityVerdict::Unpublished) {
		return verdict == FlashCpp::CanonicalIdentityVerdict::Identical;
	}
	noteCanonicalShapeImport(table, type1, CanonicalShapeSite::Parser_Expr_QualLookup_PointerLevelsIdentity);

	// Check basic type
	if (type1.type() != type2.type()) {
		return false;
	}

	// For user-defined types (Struct, Enum), check type index
	if (type1.category() == TypeCategory::Struct || type1.category() == TypeCategory::Enum) {
		if (type1.type_index() != type2.type_index()) {
			return false;
		}
	}

	// Check pointer levels. Array-of-pointer declarators carry their pointer
	// wrappers inside the array spine, and runtime_pointer_depth() reports zero
	// for them, so this verdict keeps counting the flat projection to stay at
	// the current lambda return-type agreement.
	if (type1.pointer_levels().size() != type2.pointer_levels().size()) {
		return false;
	}

	// Check if reference
	if (type1.is_reference() != type2.is_reference()) {
		return false;
	}

	// Types are compatible (we ignore const/volatile qualifiers for this check)
	return true;
}

// Helper function to convert a type to a string for error messages
std::string Parser::type_to_string(const TypeSpecifierNode& type) const {
	std::string result;

	// Add const/volatile qualifiers
	if (static_cast<uint8_t>(type.cv_qualifier()) & static_cast<uint8_t>(CVQualifier::Const)) {
		result += "const ";
	}
	if (static_cast<uint8_t>(type.cv_qualifier()) & static_cast<uint8_t>(CVQualifier::Volatile)) {
		result += "volatile ";
	}

	// Add base type name
	switch (type.category()) {
	case TypeCategory::Void:
		result += "void";
		break;
	case TypeCategory::Bool:
		result += "bool";
		break;
	case TypeCategory::Char:
		result += "char";
		break;
	case TypeCategory::UnsignedChar:
		result += "unsigned char";
		break;
	case TypeCategory::Short:
		result += "short";
		break;
	case TypeCategory::UnsignedShort:
		result += "unsigned short";
		break;
	case TypeCategory::Int:
		result += "int";
		break;
	case TypeCategory::UnsignedInt:
		result += "unsigned int";
		break;
	case TypeCategory::Long:
		result += "long";
		break;
	case TypeCategory::UnsignedLong:
		result += "unsigned long";
		break;
	case TypeCategory::LongLong:
		result += "long long";
		break;
	case TypeCategory::UnsignedLongLong:
		result += "unsigned long long";
		break;
	case TypeCategory::Float:
		result += "float";
		break;
	case TypeCategory::Double:
		result += "double";
		break;
	case TypeCategory::LongDouble:
		result += "long double";
		break;
	case TypeCategory::Auto:
		result += "auto";
		break;
	case TypeCategory::DeclTypeAuto:
		result += "decltype(auto)";
		break;
	case TypeCategory::Struct:
	case TypeCategory::UserDefined:
	case TypeCategory::TypeAlias:
	case TypeCategory::Enum:
		if (const TypeInfo* type_info = tryGetTypeInfo(type.type_index())) {
			result += std::string(StringTable::getStringView(type_info->name()));
		} else {
			result += (type.category() == TypeCategory::Enum) ? "enum" : "struct";
		}
		break;
	case TypeCategory::Function:
		result += "function";
		break;
	case TypeCategory::FunctionPointer:
		result += "function pointer";
		break;
	case TypeCategory::MemberFunctionPointer:
		result += "member function pointer";
		break;
	case TypeCategory::MemberObjectPointer:
		result += "member object pointer";
		break;
	case TypeCategory::Nullptr:
		result += "nullptr_t";
		break;
	default:
		result += "unknown";
		break;
	}

	// Add pointer levels. This is diagnostic spelling: an interleaved
	// declarator such as int* (*)[3] has no rendering here, and replacing the
	// flat text would change existing messages.
	for (size_t i = 0; i < type.pointer_levels().size(); ++i) {
		result += "*";
		const PointerLevel& ptr_level = type.pointer_levels()[i];
		CVQualifier cv = ptr_level.cv_qualifier;
		if (static_cast<uint8_t>(cv) & static_cast<uint8_t>(CVQualifier::Const)) {
			result += " const";
		}
		if (static_cast<uint8_t>(cv) & static_cast<uint8_t>(CVQualifier::Volatile)) {
			result += " volatile";
		}
	}

	// Add reference
	if (type.is_reference()) {
		result += type.is_rvalue_reference() ? "&&" : "&";
	}

	return result;
}

std::string Parser::describeUnsupportedStaticMemberType(
	const TypeSpecifierNode& type,
	std::string_view member_name) const {
	TypeSpecifierNode base_type = type;
	base_type.clear_declarator_shape();
	StringBuilder message;
	if (member_name.empty()) {
		message.append("The compiler does not yet support this static member type: '");
	} else {
		message.append("The compiler does not yet support the type of static member '")
			.append(member_name)
			.append("': '");
	}
	if (type.has_ordered_declarator()) {
		for (const DeclaratorComponent& component : type.declarator_components()) {
			switch (component.kind) {
			case DeclaratorComponentKind::Pointer:
				if (static_cast<uint8_t>(component.cv_qualifier) &
					static_cast<uint8_t>(CVQualifier::Const)) {
					message.append("const ");
				}
				if (static_cast<uint8_t>(component.cv_qualifier) &
					static_cast<uint8_t>(CVQualifier::Volatile)) {
					message.append("volatile ");
				}
				message.append("pointer to ");
				break;
			case DeclaratorComponentKind::LValueReference:
				message.append("lvalue reference to ");
				break;
			case DeclaratorComponentKind::RValueReference:
				message.append("rvalue reference to ");
				break;
			case DeclaratorComponentKind::Array:
				message.append("array[").append(component.payload).append("] of ");
				break;
			case DeclaratorComponentKind::UnknownBoundArray:
				message.append("array of unknown size of ");
				break;
			case DeclaratorComponentKind::Function:
				message.append("function returning ");
				break;
			case DeclaratorComponentKind::MemberObjectPointer:
				message.append("pointer to a member object of ");
				break;
			case DeclaratorComponentKind::MemberFunctionPointer:
				message.append("pointer to a member function of ");
				break;
			}
		}
		message.append(type_to_string(base_type));
	} else {
		message.append(type_to_string(type));
	}
	message.append("'.");
	return std::string(message.commit());
}

bool Parser::hasPublishedQualifiedMemberTemplate(std::string_view qualified_name) {
	const size_t separator = qualified_name.rfind("::");
	if (separator == std::string_view::npos || separator + 2 >= qualified_name.size()) {
		return false;
	}
	const std::string_view owner_chain = qualified_name.substr(0, separator);
	const std::string_view member_name = qualified_name.substr(separator + 2);
	if (owner_chain.empty() || member_name.empty()) {
		return false;
	}
	const StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	const auto publishedUnder = [&](const std::optional<OwnerId>& owner) {
		if (!owner.has_value()) {
			return false;
		}
		return declarations.findPrimaryClassTemplate(*owner, member_handle).has_value() ||
			declarations.findPrimaryVariableTemplate(*owner, member_handle).has_value() ||
			declarations.findPrimaryAliasTemplate(*owner, member_handle).has_value();
	};
	// A mid-instantiation owner may not have its injected class pattern attached
	// yet, so the ordinary owner-chain resolver can miss it. The specialization's
	// registered primary pattern still carries its published TemplateDeclId, which
	// is the identity the member declaration was published under.
	const auto ownerFromPrimary = [&](StringHandle primary_name) -> std::optional<OwnerId> {
		if (!primary_name.isValid()) {
			return std::nullopt;
		}
		auto primary = gTemplateRegistry.lookupTemplate(StringTable::getStringView(primary_name));
		if (!primary.has_value() || !primary->is<TemplateClassDeclarationNode>()) {
			return std::nullopt;
		}
		const TemplateDeclId primary_decl = primary->as<TemplateClassDeclarationNode>().template_decl_id();
		if (!primary_decl) {
			return std::nullopt;
		}
		return ownerIdFromTemplateDecl(primary_decl);
	};
	const auto ownerFromSpecializationName = [&](StringHandle name) -> std::optional<OwnerId> {
		if (!name.isValid()) {
			return std::nullopt;
		}
		const std::optional<StringHandle> pattern_name = gTemplateRegistry.get_instantiation_pattern(name);
		return pattern_name.has_value() ? ownerFromPrimary(*pattern_name) : std::nullopt;
	};
	const auto publishedOwnerOf = [&](const TypeInfo& type_info) -> std::optional<OwnerId> {
		if (type_info.name().isValid()) {
			if (auto owner = resolveOwnerChainClassOwner(StringTable::getStringView(type_info.name()));
				owner.has_value()) {
				return owner;
			}
			if (auto owner = ownerFromSpecializationName(type_info.name()); owner.has_value()) {
				return owner;
			}
		}
		return ownerFromPrimary(gNamespaceRegistry.buildQualifiedIdentifier(
			type_info.sourceNamespace(), type_info.baseTemplateName()));
	};
	if (publishedUnder(resolveOwnerChainClassOwner(owner_chain))) {
		return true;
	}
	const StringHandle owner_handle = StringTable::getOrInternStringHandle(owner_chain);
	if (publishedUnder(ownerFromSpecializationName(owner_handle))) {
		return true;
	}
	const TypeInfo* owner_type_info = findTypeByName(owner_handle);
	if (owner_type_info == nullptr || owner_type_info->getStructInfo() == nullptr) {
		return false;
	}
	std::optional<OwnerId> declaring_owner;
	bool ambiguous_owner = false;
	const StructWalkOptions options{StructWalkFlags::ManualChildEdges | StructWalkFlags::SkipInvalidChildren,
		StructWalkOrder::MembersFirst};
	walkStructSubobjects(owner_type_info->getStructInfo(), options, [&](const StructTypeInfo& current, StructWalkQueue& queue) {
		if (current.own_type_index_.has_value()) {
			const TypeInfo* type_info = tryGetTypeInfo(*current.own_type_index_);
			if (type_info != nullptr && type_info->name().isValid()) {
				const std::optional<OwnerId> owner = publishedOwnerOf(*type_info);
				if (publishedUnder(owner)) {
					if (declaring_owner.has_value() && *declaring_owner != *owner) {
						ambiguous_owner = true;
						return StructWalkAction::Stop;
					}
					declaring_owner = owner;
				}
			}
		}
		for (auto base_it = current.base_classes.rbegin(); base_it != current.base_classes.rend(); ++base_it) {
			queue.enqueue(base_it->type_index, StructWalkEdge::Base);
		}
		for (auto base_it = current.virtual_bases.rbegin(); base_it != current.virtual_bases.rend(); ++base_it) {
			queue.enqueue(base_it->type_index, StructWalkEdge::Base);
		}
		return StructWalkAction::Continue;
	});
	return !ambiguous_owner && declaring_owner.has_value();
}

std::optional<TypeId> Parser::tryImportCanonicalStaticMemberType(
	TypeSpecifierNode& type) {
	tryBindPublishedTypeEntity(type);
	tryBindPublishedMemberClassEntity(type);
	const std::optional<TypeId> imported = tryImportSupportedCanonical(requireFrontendContext().canonicalTypes(), type);
	if (!imported.has_value()) {
		return std::nullopt;
	}
	return *imported;
}

// Note: Type size lookup is now unified in ::get_type_size_bits() from AstNodeTypes.h
// This ensures consistent handling of target-dependent types like 'long' (LLP64 vs LP64)
