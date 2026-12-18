#include "Parser.h"
#include "CanonicalTypeAdapter.h"
#include "ConstExprEvaluator.h"
#include "FrontendContext.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "TypeTraitEvaluator.h"

namespace {

// Publish TemplateDeclId for a primary member alias template when its
// immediate enclosing class has either a published EntityId (namespace/global
// non-template classes and nested classes) or a published primary
// TemplateDeclId (direct members of namespace/global class templates).
// Qualified member alias type-ids resolve through this identity; the registry
// spelling keys remain the fail-closed fallback. Spelling is a lookup key
// only and is never TypeId identity.
std::optional<TemplateDeclId> tryPublishMemberPrimaryAliasTemplate(
	StructDeclarationNode& enclosing,
	ASTNode alias_node,
	StringHandle simple_name,
	TemplateDeclId enclosing_template_decl,
	bool is_direct_member_of_top_level_class_template) {
	if (!simple_name.isValid()) {
		return std::nullopt;
	}
	OwnerId owner{};
	if (enclosing.has_entity_id()) {
		owner = ownerIdFromClassEntity(enclosing.entity_id());
	} else if (is_direct_member_of_top_level_class_template &&
		enclosing.has_template_decl_id() &&
		enclosing.template_decl_id() == enclosing_template_decl) {
		owner = ownerIdFromTemplateDecl(enclosing_template_decl);
	}
	if (!owner) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const TemplateDeclId template_decl =
		front_end.templateDecls().publishPrimaryAliasTemplate(owner, simple_name);
	front_end.templateDecls().attachPrimaryAliasPattern(template_decl, alias_node);
	return template_decl;
}

// Publish TemplateDeclId for a primary member variable template when its
// immediate enclosing class has either a published EntityId (namespace/global
// non-template classes and nested classes) or a published primary
// TemplateDeclId (direct members of namespace/global class templates).
// Qualified member variable-template spellings resolve through this identity;
// the registry spelling keys remain the fail-closed fallback. Spelling is a
// lookup key only and is never semantic identity.
std::optional<TemplateDeclId> tryPublishMemberPrimaryVariableTemplate(
	StructDeclarationNode& enclosing,
	ASTNode variable_node,
	StringHandle simple_name,
	TemplateDeclId enclosing_template_decl,
	bool is_direct_member_of_top_level_class_template) {
	if (!simple_name.isValid()) {
		return std::nullopt;
	}
	OwnerId owner{};
	if (enclosing.has_entity_id()) {
		owner = ownerIdFromClassEntity(enclosing.entity_id());
	} else if (is_direct_member_of_top_level_class_template &&
		enclosing.has_template_decl_id() &&
		enclosing.template_decl_id() == enclosing_template_decl) {
		owner = ownerIdFromTemplateDecl(enclosing_template_decl);
	}
	if (!owner) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const TemplateDeclId template_decl =
		front_end.templateDecls().publishPrimaryVariableTemplate(owner, simple_name);
	front_end.templateDecls().attachPrimaryVariablePattern(template_decl, variable_node);
	return template_decl;
}

} // namespace

TemplateDefinitionLookupContext Parser::buildDefinitionLookupContextFromToken(
	const Token& definition_token,
	StringHandle current_instantiation_name) const {
	if (current_template_definition_lookup_context_ &&
		current_template_definition_lookup_context_->is_valid()) {
		TemplateDefinitionLookupContext definition_lookup_context =
			*current_template_definition_lookup_context_;
		if (current_instantiation_name.isValid() &&
			!definition_lookup_context.current_instantiation_name.isValid()) {
			definition_lookup_context.current_instantiation_name =
				current_instantiation_name;
		}
		return definition_lookup_context;
	}

	TemplateDefinitionLookupContext definition_lookup_context;
	definition_lookup_context.setDefinitionToken(definition_token);
	definition_lookup_context.definition_namespace =
		gSymbolTable.get_current_namespace_handle();
	if (current_instantiation_name.isValid()) {
		definition_lookup_context.current_instantiation_name =
			current_instantiation_name;
	}
	return definition_lookup_context;
}

TemplateDefinitionLookupContext Parser::buildVariableTemplateInitializerDefinitionLookupContext(
	const Token& variable_name_token,
	StringHandle current_instantiation_name) const {
	return buildDefinitionLookupContextFromToken(
		variable_name_token,
		current_instantiation_name);
}

std::pair<TemplateDefinitionLookupContext, TemplateReplayParameterState>
Parser::buildDeferredBaseReplayMetadata(
	const Token& definition_token,
	StringHandle current_instantiation_name) const {
	TemplateDefinitionLookupContext definition_lookup_context;
	if ((current_template_definition_lookup_context_ != nullptr &&
		 current_template_definition_lookup_context_->is_valid()) ||
		parsing_template_depth_ > 0 ||
		hasActiveTemplateParameters()) {
		definition_lookup_context = buildDefinitionLookupContextFromToken(
			definition_token,
			current_instantiation_name);
	}

	TemplateReplayParameterState replay_template_parameters;
	const auto& active_template_params = currentTemplateParamState();
	replay_template_parameters.names = active_template_params.names;
	replay_template_parameters.kinds = active_template_params.kinds;
	replay_template_parameters.non_type_categories =
		active_template_params.non_type_categories;
	return {
		std::move(definition_lookup_context),
		std::move(replay_template_parameters)};
}

TemplateDefinitionLookupContext Parser::ensureReplayDefinitionLookupContext(
	TemplateDefinitionLookupContext definition_lookup_context,
	const Token& fallback_definition_token,
	NamespaceHandle fallback_definition_namespace,
	StringHandle fallback_current_instantiation_name) const {
	if (!definition_lookup_context.is_valid()) {
		definition_lookup_context.setDefinitionToken(fallback_definition_token);
		definition_lookup_context.definition_namespace =
			fallback_definition_namespace;
		if (fallback_current_instantiation_name.isValid()) {
			definition_lookup_context.current_instantiation_name =
				fallback_current_instantiation_name;
		}
	} else if (!definition_lookup_context.current_instantiation_name.isValid() &&
			   fallback_current_instantiation_name.isValid()) {
		definition_lookup_context.current_instantiation_name =
			fallback_current_instantiation_name;
	}
	return definition_lookup_context;
}

// Shared alias-target capture helper implementation.
// Parses the template-id on the right-hand side of an alias declaration from
// the current token position.  The caller is responsible for rewinding before
// calling and, if necessary, for restoring the position afterwards.
StringHandle Parser::parseRawAliasTargetTemplateId(
	std::vector<ASTNode>& out_args,
	std::vector<TemplateTypeArg>& out_concrete_args,
	bool& out_has_template_args) {
	out_has_template_args = false;
	out_concrete_args.clear();

	parse_cv_qualifiers();
	skip_noop_gnu_qualifiers();
	if (peek() == "typename"_tok) {
		advance();
		parse_cv_qualifiers();
		skip_noop_gnu_qualifiers();
	}

	StringBuilder name_builder;
	if (peek() == "::"_tok) {
		advance(); // skip global-scope :: (registry stores names without :: prefix)
	}

	if (!peek().is_identifier()) {
		name_builder.reset();
		return StringHandle{};
	}

	name_builder.append(peek_info().value());
	advance();

	while (peek() == "::"_tok) {
		advance();
		if (peek() == "template"_tok) {
			advance();
		}
		if (!peek().is_identifier()) {
			break;
		}
		name_builder.append("::"sv).append(peek_info().value());
		advance();
	}

	std::string_view full_name = name_builder.commit();

	if (peek() == "<"_tok) {
		std::optional<TemplateArgumentVector> parsed_args;
		if (auto alias_template_opt = gTemplateRegistry.lookup_alias_template(full_name);
			alias_template_opt.has_value() && alias_template_opt->is<TemplateAliasNode>()) {
			parsed_args = parse_explicit_template_arguments(
				alias_template_opt->as<TemplateAliasNode>().template_parameters(),
				&out_args);
		} else if (auto class_template_opt = gTemplateRegistry.lookupTemplate(full_name);
				   class_template_opt.has_value() && class_template_opt->is<TemplateClassDeclarationNode>()) {
			parsed_args = parse_explicit_template_arguments(
				class_template_opt->as<TemplateClassDeclarationNode>().template_parameters(),
				&out_args);
		} else if (auto variable_template_opt = gTemplateRegistry.lookupVariableTemplate(full_name);
				   variable_template_opt.has_value() && variable_template_opt->is<TemplateVariableDeclarationNode>()) {
			parsed_args = parse_explicit_template_arguments(
				variable_template_opt->as<TemplateVariableDeclarationNode>().template_parameters(),
				&out_args);
		} else {
			parsed_args = parse_explicit_template_arguments(&out_args);
		}
		out_has_template_args = parsed_args.has_value();
		if (parsed_args.has_value()) {
			out_concrete_args = std::move(*parsed_args).toVector();
		}
	}

	return StringTable::getOrInternStringHandle(full_name);
}

StringHandle Parser::parseRawAliasTargetTemplateId(std::vector<ASTNode>& out_args, bool& out_has_template_args) {
	std::vector<TemplateTypeArg> unused_concrete_args;
	return parseRawAliasTargetTemplateId(out_args, unused_concrete_args, out_has_template_args);
}

ParseResult Parser::parse_member_template_alias(StructDeclarationNode& struct_node, [[maybe_unused]] AccessSpecifier access) {
	ScopedTokenPosition saved_position(*this);
	std::vector<std::pair<StringHandle, uint32_t>> enclosing_type_params;
	for (uint32_t index = 0; index < current_template_params_.names.size() &&
		index < current_template_params_.kinds.size(); ++index) {
		if (current_template_params_.kinds[index] == TemplateParameterKind::Type) {
			enclosing_type_params.emplace_back(current_template_params_.names[index], index);
		}
	}

	// Consume 'template' keyword
	if (!consume("template"_tok)) {
		return ParseResult::error("Expected 'template' keyword", peek_info());
	}

	// Expect '<' to start template parameter list
	if (peek() != "<"_tok) {
		return ParseResult::error("Expected '<' after 'template' keyword", current_token_);
	}
	advance(); // consume '<'

	// Parse template parameter list
	TemplateParameterVector template_params;

	auto param_list_result = parse_template_parameter_list(template_params);
	if (param_list_result.is_error()) {
		return param_list_result;
	}

	// Expect '>' to close template parameter list
	if (peek() != ">"_tok) {
		return ParseResult::error("Expected '>' after template parameter list", current_token_);
	}
	advance(); // consume '>'

	// Extract parameter names and register type parameters in one pass
	FlashCpp::TemplateParameterScope template_scope;
	TemplateParameterMetadata template_param_metadata = registerTemplateParametersInScope(template_params, template_scope);
	const TemplateParamNameVector& template_param_names = template_param_metadata.names;

	// Set template parameter context for parsing the requires clause
	FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
	setCurrentTemplateParameters(
		template_param_metadata.names,
		template_param_metadata.kinds,
		template_param_metadata.non_type_categories);
	FlashCpp::TemplateDepthGuard guard_parsing_body(parsing_template_depth_);

	// Handle optional requires clause
	// Pattern: template<typename T> requires Constraint using Alias = T;
	std::optional<ASTNode> requires_clause;
	if (peek() == "requires"_tok) {
		Token requires_token = peek_info();
		advance(); // consume 'requires'

		// Parse the constraint expression
		auto constraint_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (constraint_result.is_error()) {
			return constraint_result;
		}

		// Create RequiresClauseNode
		requires_clause = emplace_node<RequiresClauseNode>(
			*constraint_result.node(),
			requires_token);

		FLASH_LOG(Parser, Debug, "Parsed requires clause for member template alias");
	}

	// Expect 'using' keyword
	if (!consume("using"_tok)) {
		return ParseResult::error("Expected 'using' keyword in member template alias", peek_info());
	}

	// Parse alias name
	if (!peek().is_identifier()) {
		return ParseResult::error("Expected alias name after 'using' in member template alias", current_token_);
	}
	Token alias_name_token = peek_info();
	std::string_view alias_name = alias_name_token.value();
	advance();

	// Expect '='
	if (peek() != "="_tok) {
		return ParseResult::error("Expected '=' after alias name in member template alias", current_token_);
	}
	advance(); // consume '='

	SaveHandle target_type_start_pos = save_token_position();

	// Parse the target type
	FlashCpp::ScopedState alias_type_id_guard(parsing_alias_type_id_);
	parsing_alias_type_id_ = true;
	ParseResult type_result = parse_type_specifier();
	if (type_result.is_error()) {
		return type_result;
	}

	// Get the TypeSpecifierNode and check for pointer/reference modifiers
	TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
	consume_pointer_ref_modifiers(type_spec);

	// Function, function-pointer, and function-reference targets:
	// template<class R> using F = R(T); / R (*)(T); / R (&)(T);
	if (peek() == "("_tok &&
		!parse_type_alias_function_type(type_spec, " member alias template")) {
		return error(
			DiagnosticId::UnsupportedAliasTemplateTargetDeclarator,
			peek_info(),
			"Parenthesized member alias template target declarator is not supported");
	}

	bool has_deferred_target = false;
	StringHandle target_template_name;
	TemplateAstNodeVector target_template_arg_nodes;
	TemplateVector<DeferredAliasMemberTemplateSegment, 4> target_member_template_segments;
	{
		SaveHandle after_target_pos = save_token_position();
		restore_token_position(target_type_start_pos);
		if (parseDeferredAliasTargetTemplateId(
				target_template_name,
				target_template_arg_nodes,
				target_member_template_segments,
				true) &&
			[&]() {
				TemplateNameLookupRequest request = buildTemplateNameLookupRequest(
					target_template_name,
					TemplateNameLookupKind::Qualified,
					false);
				TemplateNameLookupResult lookup_result = gTemplateRegistry.lookupTemplateName(request);
				return lookup_result.hasAliasTemplate() ||
					   // A member alias template may be reached through a class-template
					   // base plus suffix, e.g. Provider<T>::Node::template Apply<U>.
					   (lookup_result.hasClassTemplate() && !target_member_template_segments.empty());
			}()) {
			has_deferred_target = true;
			FLASH_LOG_FORMAT(
				Parser,
				Debug,
				"Member template alias '{}' uses deferred alias target '{}'",
				alias_name,
				StringTable::getStringView(target_template_name));
		}

		restore_token_position(after_target_pos);
	}

	// Expect semicolon
	if (!consume(";"_tok)) {
		return error(
			DiagnosticId::MissingSemicolon,
			peek_info(),
			"Expected ';' after member template alias declaration");
	}

	// Create TemplateAliasNode
	auto alias_name_handle = StringTable::getOrInternStringHandle(alias_name);
	ASTNode alias_node;
	if (has_deferred_target && target_template_name.isValid()) {
		alias_node = emplace_node<TemplateAliasNode>(
			template_params,
			std::move(template_param_names),
			alias_name_handle,
			type_result.node().value(),
			target_template_name,
			std::move(target_template_arg_nodes),
			std::move(target_member_template_segments));
	} else {
		alias_node = emplace_node<TemplateAliasNode>(
			template_params,
			std::move(template_param_names),
			alias_name_handle,
			type_result.node().value());
	}
	promoteAliasTargetDeclaratorShape(alias_node.as<TemplateAliasNode>().target_type_node());

	// Register the alias template with qualified name (ClassName::AliasName)
	StringHandle owner_qualified_name = getStructQualifiedNameForRegistration(struct_node);
	StringHandle qualified_name = StringTable::getOrInternStringHandle(
		StringBuilder().append(owner_qualified_name).append("::").append(alias_name));
	gTemplateRegistry.register_alias_template(qualified_name, alias_node);
	gTemplateRegistry.register_alias_template(alias_name_token.handle(), alias_node);

	// Publish the member alias primary's identity so qualified type-ids
	// resolve through the owner chain instead of registry spelling keys.
	const std::optional<TemplateDeclId> template_decl = tryPublishMemberPrimaryAliasTemplate(
		struct_node,
		alias_node,
		alias_name_handle,
		active_template_decl_id_,
		struct_parsing_context_stack_.size() == 1u);
	if (template_decl.has_value()) {
		const TemplateDeclId owner_template_decl =
			struct_parsing_context_stack_.size() == 1u &&
			struct_node.has_template_decl_id() &&
			struct_node.template_decl_id() == active_template_decl_id_
				? active_template_decl_id_ : TemplateDeclId{};
		TemplateAliasNode& published_alias = alias_node.as<TemplateAliasNode>();
		published_alias.set_template_decl_id(*template_decl);
		TypeSpecifierNode& target = published_alias.target_type_node();
		if (target.has_template_parameter_identity()) {
			for (uint32_t index = 0; index < published_alias.template_parameters().size(); ++index) {
				const TemplateParameterNode& parameter = published_alias.template_parameters()[index];
				if (parameter.kind() == TemplateParameterKind::Type &&
					parameter.nameHandle() == target.template_parameter_name()) {
					target.set_template_parameter_decl(*template_decl, index);
					break;
				}
			}
		}
		if (owner_template_decl && !target.has_template_parameter_decl() &&
			target.type() == TypeCategory::UserDefined) {
			const StringHandle target_name = getAliasTargetNameHandle(target);
			for (const auto& [name, index] : enclosing_type_params) {
				if (name == target_name) {
					target.set_template_parameter_decl(owner_template_decl, index);
					break;
				}
			}
		}
		// A nested target such as Both<Owner, Value> names its own parameters in
		// argument position. The member alias TemplateDeclId is published only
		// after the body is parsed, so those arguments could not be stamped while
		// the target parsed (an enclosing owner parameter of the same spelling was
		// stamped instead). Walk the target specialization's type-argument
		// specifiers with an explicit worklist and stamp each argument that
		// matches a scoped parameter name. Alias parameters are checked first
		// because an inner alias parameter shadows an enclosing owner parameter of
		// the same spelling. The scoped names are only the lookup key; the
		// canonical identity is TemplateDeclId plus index. Arguments that match
		// neither keep the target unpublished rather than partially stamped.
		if (target.has_template_specialization()) {
			const auto parameterNameOf = [&](const TypeSpecifierNode& argument) -> StringHandle {
				if (argument.has_template_parameter_identity()) {
					return argument.template_parameter_name();
				}
				return getAliasTargetNameHandle(argument);
			};
			const auto stampArgument = [&](TypeSpecifierNode& argument) {
				const StringHandle argument_name = parameterNameOf(argument);
				if (!argument_name.isValid()) {
					return;
				}
				for (uint32_t index = 0; index < published_alias.template_parameters().size(); ++index) {
					const TemplateParameterNode& parameter = published_alias.template_parameters()[index];
					if (parameter.kind() == TemplateParameterKind::Type &&
						parameter.nameHandle() == argument_name) {
						argument.set_template_parameter_decl(*template_decl, index);
						return;
					}
				}
				if (!owner_template_decl) {
					return;
				}
				for (const auto& [name, index] : enclosing_type_params) {
					if (name == argument_name) {
						argument.set_template_parameter_decl(owner_template_decl, index);
						return;
					}
				}
			};
			std::vector<TypeSpecifierNode*> pending_arguments;
			for (size_t index = 0; index < target.specialization_arg_count(); ++index) {
				if (target.specialization_arg_is_type(index)) {
					pending_arguments.push_back(&target.specialization_arg_type(index));
				}
			}
			while (!pending_arguments.empty()) {
				TypeSpecifierNode& argument = *pending_arguments.back();
				pending_arguments.pop_back();
				stampArgument(argument);
				if (!argument.has_template_specialization()) {
					continue;
				}
				for (size_t index = 0; index < argument.specialization_arg_count(); ++index) {
					if (argument.specialization_arg_is_type(index)) {
						pending_arguments.push_back(&argument.specialization_arg_type(index));
					}
				}
			}
		}
		const CanonicalTypeImport imported_target =
			importCanonicalType(requireFrontendContext().canonicalTypes(), target);
		if (imported_target.status == CanonicalTypeImportStatus::Supported &&
			requireFrontendContext().canonicalTypes().dependsOnlyOnTemplateParameters(
				imported_target.type, *template_decl, owner_template_decl)) {
			TemplateVector<CanonicalTemplateArgKind, 4> parameter_kinds;
			for (const TemplateParameterNode& parameter : published_alias.template_parameters()) {
				parameter_kinds.push_back(parameter.kind() == TemplateParameterKind::Type
					? CanonicalTemplateArgKind::Type
					: parameter.kind() == TemplateParameterKind::NonType
						? CanonicalTemplateArgKind::NonType
						: CanonicalTemplateArgKind::Template);
			}
			requireFrontendContext().canonicalTypes().publishAliasTemplateTarget(
				*template_decl, owner_template_decl, imported_target.type, parameter_kinds);
		}
	}

	FLASH_LOG_FORMAT(Parser, Info, "Registered member template alias: {}", StringTable::getStringView(qualified_name));

	// template_scope automatically cleans up template parameters when it goes out of scope

	return saved_position.success();
}

// Parse member struct/class template: template<typename T> struct Name { ... };
ParseResult Parser::parse_member_variable_template(StructDeclarationNode& struct_node, [[maybe_unused]] AccessSpecifier access) {
	ScopedTokenPosition saved_position(*this);

	// Consume 'template' keyword
	if (!consume("template"_tok)) {
		return ParseResult::error("Expected 'template' keyword", peek_info());
	}

	// Parse template parameter list
	if (peek() != "<"_tok) {
		return ParseResult::error("Expected '<' after 'template' keyword", current_token_);
	}
	advance(); // consume '<'

	TemplateParameterVector template_params;

	auto param_list_result = parse_template_parameter_list(template_params);
	if (param_list_result.is_error()) {
		return param_list_result;
	}

	// Extract parameter names and register type parameters in one pass
	FlashCpp::TemplateParameterScope template_scope;
	TemplateParameterMetadata template_param_metadata = registerTemplateParametersInScope(template_params, template_scope);
	TemplateParamNameViewVector template_param_names;
	template_param_names.reserve(template_param_metadata.names.size());
	for (StringHandle param_name : template_param_metadata.names) {
		template_param_names.push_back(StringTable::getStringView(param_name));
	}

	// Expect '>'
	if (peek() != ">"_tok) {
		return ParseResult::error("Expected '>' after template parameter list", current_token_);
	}
	advance(); // consume '>'

	// Make the member's own template parameters visible while parsing its type
	// and initializer, preserving any enclosing template parameters. Without
	// this, a template-template parameter such as TT in `sizeof(TT<long long>)`
	// is looked up as a class template instead of staying a dependent placeholder.
	FlashCpp::ScopedStateCopy guard_param_names(currentTemplateParamState());
	for (size_t i = 0; i < template_param_metadata.names.size(); ++i) {
		pushCurrentTemplateParameter(
			template_param_metadata.names[i],
			i < template_param_metadata.kinds.size()
				? template_param_metadata.kinds[i]
				: TemplateParameterKind::Type,
			i < template_param_metadata.non_type_categories.size()
				? template_param_metadata.non_type_categories[i]
				: TypeCategory::Invalid);
	}
	FlashCpp::TemplateDepthGuard guard_template_depth(parsing_template_depth_);

	// Parse storage class specifiers (static, constexpr, inline, etc.)
	bool is_constexpr = false;
	bool is_thread_local = false;
	StorageClass storage_class = StorageClass::None;

	while (peek().is_keyword()) {
		auto kw = peek();
		if (kw == "constexpr"_tok) {
			is_constexpr = true;
			advance();
		} else if (kw == "inline"_tok) {
			advance(); // consume but don't store for now
		} else if (kw == "static"_tok) {
			storage_class = StorageClass::Static;
			advance();
		} else if (kw == "thread_local"_tok || kw == "__thread"_tok) {
			is_thread_local = true;
			advance();
		} else {
			break; // Not a storage class specifier
		}
	}

	// Parse the type
	auto type_result = parse_type_specifier();
	if (type_result.is_error()) {
		return type_result;
	}

	// Parse variable name
	if (!peek().is_identifier()) {
		return ParseResult::error("Expected variable name in member variable template", current_token_);
	}
	Token var_name_token = peek_info();
	std::string_view var_name = var_name_token.value();
	advance();

	// Handle variable template partial specialization: name<args> = expr;
	[[maybe_unused]] bool is_partial_specialization = false;
	if (peek() == "<"_tok) {
		is_partial_specialization = true;
		// Skip the template specialization arguments
		skip_template_arguments();
	}

	// Create DeclarationNode
	auto decl_node = emplace_node<DeclarationNode>(
		type_result.node().value(),
		var_name_token);

	// Parse initializer (required for member variable templates)
	std::optional<ASTNode> init_expr;
	std::optional<SaveHandle> initializer_position;
	TemplateDefinitionLookupContext initializer_definition_lookup_context =
		buildVariableTemplateInitializerDefinitionLookupContext(
			var_name_token,
			struct_node.name());
	if (peek() == "="_tok) {
		initializer_position = save_token_position();
		advance(); // consume '='

		// Parse the initializer expression
		auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (init_result.is_error()) {
			return init_result;
		}
		init_expr = init_result.node();
	} else if (peek() == "{"_tok) {
		initializer_position = save_token_position();
		const TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
		auto init_result = parse_brace_initializer(type_spec);
		if (init_result.is_error()) {
			return init_result;
		}
		init_expr = init_result.node();
	}

	// Expect semicolon
	if (!consume(";"_tok)) {
		return ParseResult::error("Expected ';' after member variable template declaration", current_token_);
	}

	// Create VariableDeclarationNode
	auto var_decl_node = emplace_node<VariableDeclarationNode>(
		decl_node,
		init_expr,
		storage_class);

	// Set constexpr flag if present
	var_decl_node.as<VariableDeclarationNode>().set_is_thread_local(is_thread_local);
	var_decl_node.as<VariableDeclarationNode>().set_is_constexpr(is_constexpr);
	var_decl_node.as<VariableDeclarationNode>().set_access(access);

	// Create TemplateVariableDeclarationNode
	auto template_var_node = emplace_node<TemplateVariableDeclarationNode>(
		template_params,
		var_decl_node);
	if (initializer_position.has_value()) {
		template_var_node.as<TemplateVariableDeclarationNode>().set_initializer_replay_metadata(
			*initializer_position,
			initializer_definition_lookup_context);
	}

	// Build qualified name for registration
	StringHandle qualified_name = StringTable::getOrInternStringHandle(
		StringBuilder().append(StringTable::getStringView(struct_node.name())).append("::"sv).append(var_name));

	// Register in template registry
	gTemplateRegistry.registerVariableTemplate(var_name_token.handle(), template_var_node);
	gTemplateRegistry.registerVariableTemplate(qualified_name, template_var_node);

	// Publish the member variable template primary's identity so qualified
	// spellings resolve through the owner chain instead of registry
	// spelling keys, whose bare and enclosing-name keys conflate same-named
	// members under different owners.
	if (!is_partial_specialization) {
		if (const std::optional<TemplateDeclId> template_decl = tryPublishMemberPrimaryVariableTemplate(
				struct_node, template_var_node, var_name_token.handle(), active_template_decl_id_, struct_parsing_context_stack_.size() == 1u);
			template_decl.has_value()) {
			template_var_node.as<TemplateVariableDeclarationNode>().set_template_decl_id(*template_decl);
		}
	}

	FLASH_LOG_FORMAT(Parser, Info, "Registered member variable template: {}", StringTable::getStringView(qualified_name));

	return saved_position.success();
}

// Helper: Parse member template keyword - performs lookahead to detect whether 'template' introduces
// a member template alias or member function template, then dispatches to the appropriate parser.
// This eliminates code duplication across regular struct, full specialization, and partial specialization parsing.
