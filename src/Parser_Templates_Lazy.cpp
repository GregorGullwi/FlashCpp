#include "Parser.h"
#include "AstTraversal.h"
#include "ConstExprEvaluator.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "TypeTraitEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "ParserTemplateClassShared.h"
#include "RebindStaticMemberAst.h"

namespace {

[[noreturn]] void throwLazyMemberDefinitionCompileError(
	const LazyMemberFunctionInfo& lazy_info,
	std::string_view member_kind,
	std::string_view detail) {
	throw CompileError(std::string(StringBuilder()
		.append("Lazy ")
		.append(member_kind)
		.append(" '")
		.append(StringTable::getStringView(effectiveLookupName(lazy_info.identity)))
		.append("' for '")
		.append(StringTable::getStringView(lazy_info.identity.instantiated_owner_name))
		.append("' ")
		.append(detail)
		.commit()));
}

TemplateEnvironment buildLazySubstitutionEnvironment(
	const TemplateEnvironmentSnapshot& outer_snapshot,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args,
	std::optional<TemplateEnvironment>& outer_environment_storage) {
	const TemplateEnvironment* parent_environment = nullptr;
	if (hasTemplateEnvironmentSnapshotBindings(outer_snapshot)) {
		outer_environment_storage = buildTemplateEnvironment(outer_snapshot);
		parent_environment = &*outer_environment_storage;
	}
	return buildTemplateEnvironment(template_params, template_args, parent_environment);
}

} // namespace

ASTNode Parser::substituteLazyMemberBody(
	const ASTNode& body,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args,
	const TemplateEnvironmentSnapshot& outer_snapshot,
	TypeIndex instantiated_owner_type_index,
	bool has_implicit_this,
	const StructDeclarationNode* owner_declaration) {
	std::optional<TemplateEnvironment> outer_environment;
	TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
		outer_snapshot,
		template_params,
		template_args,
		outer_environment);
	FlashCpp::TemplateParameterScope template_scope;
	registerTypeParamsInScope(substitution_environment, template_scope);
	FlashCpp::ScopedState guard_subs(template_param_substitutions_);
	populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);
	return substituteTemplateParameters(
		body,
		template_params,
		template_args,
		instantiated_owner_type_index,
		has_implicit_this,
		owner_declaration);
}

std::optional<ASTNode> Parser::instantiateLazyMemberIfNeeded(const LazyMemberKey& member_key) {
	if (!member_key.hasExactConstness()) {
		std::optional<ASTNode> first_instantiated;
		if (std::optional<ASTNode> non_const_instantiated =
				instantiateLazyMemberIfNeeded(
					LazyMemberKey::exact(
						member_key.instantiated_class_name,
						member_key.member_function_name,
						false))) {
			first_instantiated = non_const_instantiated;
		}
		if (std::optional<ASTNode> const_instantiated =
				instantiateLazyMemberIfNeeded(
					LazyMemberKey::exact(
						member_key.instantiated_class_name,
						member_key.member_function_name,
						true));
			const_instantiated.has_value() && !first_instantiated.has_value()) {
			first_instantiated = const_instantiated;
		}
		return first_instantiated;
	}

	auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
	auto lazy_info_opt = lazy_registry.getLazyMemberInfo(member_key);
	if (!lazy_info_opt.has_value()) {
		return std::nullopt;
	}

	auto instantiated = instantiateLazyMemberFunction(*lazy_info_opt, true);
	if (!instantiated.has_value()) {
		return std::nullopt;
	}
	lazy_registry.markInstantiated(
		LazyMemberKey::exact(
			lazy_info_opt->identity.instantiated_owner_name,
			effectiveLookupName(lazy_info_opt->identity),
			lazy_info_opt->identity.is_const_method,
			lazy_info_opt->registry_key));
	return instantiated;
}

ASTNode Parser::instantiateClassTemplateDestructor(const StructMemberFunctionDecl& member, const StructDeclarationNode& pattern_owner,
	const TypeInfo& owner, std::span<const TemplateParameterNode> params, std::span<const TemplateTypeArg> args) {
	const auto& pattern = member.function_declaration.as<DestructorDeclarationNode>();
	const auto name = StringTable::getOrInternStringHandle(StringBuilder().append('~').append(owner.name()).commit());
	auto [node, destructor] = emplace_node_ref<DestructorDeclarationNode>(owner.name(), name);
	setOuterTemplateBindingsFromParams(destructor, params, args);
	materializeInstantiatedDestructorNoexcept(destructor, pattern, params, args);
	destructor.set_is_inline(pattern.is_inline());
	destructor.set_is_constexpr(pattern.is_constexpr());
	destructor.set_was_defaulted_on_first_declaration(pattern.was_defaulted_on_first_declaration());
	if (pattern.is_materialized()) {
		destructor.set_definition(substituteTemplateParameters(*pattern.get_definition(), params, args,
			owner.registeredTypeIndex().withCategory(TypeCategory::Struct), true));
	} else if (pattern.has_template_body_position()) {
		destructor.set_template_body_position(pattern.template_body_position());
		if (shouldCommitTemplateInstantiationArtifacts()) {
			auto lazy_info = buildLazyNestedMemberFunctionInfo(member, pattern_owner.name(), owner.name(), name,
				member.is_constructor, member.is_destructor, params, args, nullptr);
			lazy_info.identity.original_member_node = node;
			lazy_info.identity.pattern_owner_struct_node = &pattern_owner;
			auto& registry = LazyMemberInstantiationRegistry::getInstance();
			destructor.set_lazy_member_registry_key(registry.registerLazyMember(std::move(lazy_info)));
			if (member.is_virtual) {
				registry.markOdrUsed(LazyMemberKey::exact(owner.name(), destructor));
			}
		}
	}
	return node;
}

ASTNode Parser::materializeDeferredDestructor(const LazyMemberFunctionInfo& lazy_info, TypeIndex owner_type_index) {
	ASTNode node = lazy_info.identity.original_member_node;
	auto& destructor = node.as<DestructorDeclarationNode>();
	const TypeInfo* owner_type = tryGetTypeInfo(owner_type_index);
	const StructTypeInfo* owner = owner_type != nullptr ? owner_type->getStructInfo() : nullptr;
	if (owner == nullptr || owner->declaration_node == nullptr) {
		throw InternalError("Deferred destructor has no instantiated class declaration");
	}
	std::optional<TemplateEnvironment> outer_environment;
	const TemplateEnvironment environment = buildLazySubstitutionEnvironment(lazy_info.outer_template_environment_snapshot,
		lazy_info.template_params, lazy_info.template_args, outer_environment);
	FlashCpp::TemplateParameterScope template_scope;
	registerTypeParamsInScope(environment, template_scope);
	FlashCpp::ScopedState depth_guard(parsing_template_depth_);
	FlashCpp::ScopedState substitutions_guard(template_param_substitutions_);
	parsing_template_depth_ = 0;
	populateTemplateParamSubstitutions(template_param_substitutions_, environment);
	ScopedLexerPositionRestore lexer_guard(*this, save_token_position());
	restore_lexer_position_only(destructor.template_body_position());
	const auto definition_context = ensureReplayDefinitionLookupContext(lazy_info.definition_lookup_context, peek_info(),
		owner_type->sourceNamespace(), destructor.struct_name());
	ScopedDefinitionLookupContext definition_guard(current_template_definition_lookup_context_, &definition_context);
	DelayedFunctionBody delayed{};
	delayed.body_start = destructor.template_body_position();
	delayed.struct_name = destructor.struct_name();
	delayed.struct_type_index = owner_type_index;
	delayed.struct_node = const_cast<StructDeclarationNode*>(owner->declaration_node);
	delayed.is_destructor = true;
	delayed.dtor_node = &destructor;
	delayed.is_late_replay = true;
	std::optional<ASTNode> body;
	const auto result = parse_delayed_function_body(delayed, body);
	if (result.is_error()) {
		throwLazyMemberDefinitionCompileError(lazy_info, "destructor", result.error_message());
	}
	registerLateMaterializedOwningStructRoot(destructor.struct_name());
	return node;
}

std::optional<ASTNode> Parser::instantiateLazyMemberFunction(
	const LazyMemberFunctionInfo& lazy_info,
	bool materialize_body) {
	FLASH_LOG(Templates, Debug, "instantiateLazyMemberFunction: ",
			  lazy_info.identity.instantiated_owner_name, "::", effectiveLookupName(lazy_info.identity));

	// Push a parser-level instantiation context so backtraces can identify this lazy-member step.
	// Use the instantiated owner name as the origin since that is the most descriptive identifier.
	ScopedParserInstantiationContext inst_ctx_guard(*this, template_instantiation_mode_, lazy_info.identity.instantiated_owner_name);
	TypeIndex instantiated_owner_type_index{};
	if (auto owner_it = getTypesByNameMap().find(lazy_info.identity.instantiated_owner_name);
		owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) {
		instantiated_owner_type_index =
			owner_it->second->registeredTypeIndex().withCategory(TypeCategory::Struct);
	}

	// Constructors/destructors for nested template types are also materialized lazily.
	if (lazy_info.identity.kind == DeferredMemberIdentity::Kind::Constructor && lazy_info.identity.original_member_node.is<ConstructorDeclarationNode>()) {
		const ConstructorDeclarationNode& ctor_decl = lazy_info.identity.original_member_node.as<ConstructorDeclarationNode>();
		if (!ctor_decl.has_any_body_source()) {
			throwLazyMemberDefinitionCompileError(
				lazy_info,
				"constructor",
				"has no definition or deferred body position");
		}

		StringHandle ctor_name_handle = effectiveLookupName(lazy_info.identity);
		std::string_view ctor_name_view = StringTable::getStringView(ctor_name_handle);
		if (ctor_name_view.empty() || ctor_name_view.find("::") != std::string_view::npos) {
			std::string_view struct_name = StringTable::getStringView(lazy_info.identity.instantiated_owner_name);
			if (size_t pos = struct_name.rfind("::"); pos != std::string_view::npos) {
				ctor_name_handle = StringTable::getOrInternStringHandle(struct_name.substr(pos + 2));
			} else {
				ctor_name_handle = lazy_info.identity.instantiated_owner_name;
			}
		}
		auto [new_ctor_node, new_ctor_ref] = emplace_node_ref<ConstructorDeclarationNode>(
			lazy_info.identity.instantiated_owner_name, ctor_name_handle);
		new_ctor_ref.set_access(lazy_info.access);
		new_ctor_ref.set_lazy_member_registry_key(lazy_info.registry_key);
		if (hasTemplateEnvironmentSnapshotBindings(lazy_info.outer_template_environment_snapshot)) {
			new_ctor_ref.set_outer_template_bindings(lazy_info.outer_template_environment_snapshot.node);
		} else {
			setOuterTemplateBindingsFromParams(new_ctor_ref, lazy_info.template_params, lazy_info.template_args);
		}
		if (instantiated_owner_type_index.is_valid()) {
			new_ctor_ref.set_owning_type_index(instantiated_owner_type_index);
		}

		const StructDeclarationNode* owner_struct_decl =
			lazy_info.identity.pattern_owner_struct_node;
		if (owner_struct_decl == nullptr) {
			if (auto owner_symbol = lookup_symbol(lazy_info.identity.template_owner_name);
				owner_symbol.has_value() && owner_symbol->is<StructDeclarationNode>()) {
				owner_struct_decl = &owner_symbol->as<StructDeclarationNode>();
			}
		}

		auto resolve_self_type = [&](
			TypeIndex& type_index,
			const TypeSpecifierNode& type_spec) {
			if (instantiated_owner_type_index.is_valid()) {
				type_index = resolveSelfRefParamIndex(
					type_index,
					instantiated_owner_type_index,
					type_spec.injected_class_declaration());
			}
		};

		// Build parameter list, expanding variadic pack parameters into N individual
		// parameters (args_0, args_1, ...) and populating pack_param_info_ so that
		// pack expansions in initializers and the body resolve correctly.
		size_t saved_ctor_pack_info = pack_param_info_.size();
		auto pack_size_for_parameter = [&](size_t param_index, size_t arg_index) {
			if (const auto* snapshot = lazy_info.outer_template_environment_snapshot.node) {
				const auto binding = std::ranges::find(snapshot->bindings, lazy_info.template_params[param_index].nameHandle(), &TemplateBindingSnapshot::name);
				if (binding != snapshot->bindings.end() && binding->is_pack) {
					return binding->args.size();
				}
			}
			return countTemplatePackArguments(lazy_info.template_params, lazy_info.template_args, param_index, arg_index);
		};
		auto template_arg_index_for_parameter = [&](size_t target_param_index) {
			size_t arg_index = 0;
			for (size_t param_index = 0; param_index < target_param_index; ++param_index) {
				const TemplateParameterNode& template_param = lazy_info.template_params[param_index];
				if (template_param.is_variadic()) {
					arg_index += pack_size_for_parameter(param_index, arg_index);
				} else if (arg_index < lazy_info.template_args.size()) {
					++arg_index;
				}
			}
			return arg_index;
		};

		for (const auto& param : ctor_decl.parameter_nodes()) {
			if (param.is<DeclarationNode>()) {
				const DeclarationNode& param_decl = param.as<DeclarationNode>();
				const TypeSpecifierNode& param_type_spec = param_decl.type_specifier_node();

				bool handled_as_pack = false;
				if (param_decl.is_parameter_pack() && (param_type_spec.category() == TypeCategory::UserDefined || param_type_spec.category() == TypeCategory::TypeAlias || param_type_spec.category() == TypeCategory::Template)) {
					std::string_view type_name = param_type_spec.token().value();
					size_t pack_param_index = lazy_info.template_params.size();
					for (size_t param_index = 0; param_index < lazy_info.template_params.size(); ++param_index) {
						const TemplateParameterNode& template_param = lazy_info.template_params[param_index];
						if (template_param.is_variadic() && template_param.name() == type_name) {
							pack_param_index = param_index;
							break;
						}
					}
					if (pack_param_index < lazy_info.template_params.size()) {
						size_t pack_arg_index = template_arg_index_for_parameter(pack_param_index);
						size_t pack_size = pack_size_for_parameter(pack_param_index, pack_arg_index);
						std::string_view orig_name = param_decl.identifier_token().value();
						if (pack_size == 0) {
							handled_as_pack = true;
						} else {
							for (size_t pi = 0; pi < pack_size; ++pi) {
								const TemplateTypeArg& elem = lazy_info.template_args[pack_arg_index + pi];
								TypeCategory elem_type = elem.typeEnum();
								TypeIndex elem_type_index = elem.type_index;
								const CVQualifier element_cv = static_cast<CVQualifier>(
									static_cast<uint8_t>(param_type_spec.cv_qualifier()) |
									static_cast<uint8_t>(elem.cv_qualifier));
								TypeSpecifierNode sub_type(
									elem_type, param_type_spec.qualifier(),
									get_type_size_bits(elem_type),
									param_decl.identifier_token(), element_cv);
								sub_type.set_type_index(elem_type_index);
								if (!elem.pointer_cv_qualifiers.empty()) {
									for (CVQualifier ptr_cv : elem.pointer_cv_qualifiers) {
										sub_type.add_pointer_level(ptr_cv);
									}
								} else {
									for (const auto& pl : param_type_spec.pointer_levels())
										sub_type.add_pointer_level(pl.cv_qualifier);
								}
								sub_type.set_reference_qualifier(
									collapseReferenceQualifiers(
										elem.ref_qualifier,
										param_type_spec.reference_qualifier()));
								if (elem.hasFunctionSignature()) {
									sub_type.set_function_signature(elem.functionSignature());
								}
								StringBuilder name_builder;
								name_builder.append(orig_name).append('_').append(pi);
								Token elem_token(Token::Type::Identifier, name_builder.commit(),
												 param_decl.identifier_token().line(),
												 param_decl.identifier_token().column(),
												 param_decl.identifier_token().file_index());
								new_ctor_ref.add_parameter_node(emplace_node<DeclarationNode>(
									emplace_node<TypeSpecifierNode>(sub_type), elem_token));
							}
							handled_as_pack = true;
						}
						// Empty packs still own expansion patterns in the initializer.
						pack_param_info_.push_back({orig_name, 0, pack_size});
					}
				}
				if (handled_as_pack)
					continue;

				TypeIndex param_type_index = substitute_template_parameter(
					param_type_spec, lazy_info.template_params, lazy_info.template_args);
				if (owner_struct_decl) {
					param_type_index = resolveOwnerAliasTypeIndex(
						[this](const TypeSpecifierNode& type_spec, const auto& params, const auto& args) {
							return substitute_template_parameter(type_spec, params, args);
						},
						*owner_struct_decl,
						param_type_spec,
						lazy_info.template_params,
						lazy_info.template_args,
						param_type_index,
						instantiated_owner_type_index);
				}
				resolve_self_type(param_type_index, param_type_spec);
				param_type_index = resolveDependentMemberPlaceholderFromOwnerArtifact(
					param_decl.type_node(),
					param_type_spec,
					param_type_index);

				const TemplateTypeArg* direct_template_arg =
					findTemplateArgByName(
						param_type_spec.token().value(),
						lazy_info.template_params,
						lazy_info.template_args);
				TypeSpecifierNode substituted_param_type(
					param_type_index.category(),
					param_type_spec.qualifier(),
					get_type_size_bits(param_type_index.category()),
					param_decl.identifier_token(),
					direct_template_arg != nullptr
						? (param_type_spec.cv_qualifier() | direct_template_arg->cv_qualifier)
						: param_type_spec.cv_qualifier());
				substituted_param_type.set_type_index(param_type_index);
				if (direct_template_arg != nullptr) {
					for (CVQualifier ptr_cv : direct_template_arg->pointer_cv_qualifiers) {
						substituted_param_type.add_pointer_level(ptr_cv);
					}
				} else {
					for (const auto& ptr_level : param_type_spec.pointer_levels()) {
						substituted_param_type.add_pointer_level(ptr_level.cv_qualifier);
					}
				}
				substituted_param_type.set_reference_qualifier(
					direct_template_arg != nullptr
						? collapseReferenceQualifiers(
							direct_template_arg->ref_qualifier,
							param_type_spec.reference_qualifier())
						: param_type_spec.reference_qualifier());
				if (param_type_spec.has_function_signature()) {
					substituted_param_type.set_function_signature(param_type_spec.function_signature());
				} else if (param_type_index.category() == TypeCategory::FunctionPointer ||
						   param_type_index.category() == TypeCategory::MemberFunctionPointer) {
					// The original param_type_spec is a dependent placeholder (e.g. "F")
					// that has no function_signature.  Look up the concrete TemplateTypeArg.
					if (direct_template_arg != nullptr) {
						if (direct_template_arg->hasFunctionSignature())
							substituted_param_type.set_function_signature(direct_template_arg->functionSignature());
					}
				}
				normalizeSubstitutedTypeSpec(substituted_param_type);

				auto substituted_param_type_node = emplace_node<TypeSpecifierNode>(substituted_param_type);
				auto substituted_param_decl = emplace_node<DeclarationNode>(substituted_param_type_node, param_decl.identifier_token());
				substituted_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
				if (param_decl.has_default_value()) {
					ASTNode substituted_default = substituteTemplateParameters(
						param_decl.default_value(),
						lazy_info.template_params,
						lazy_info.template_args,
						instantiated_owner_type_index,
						true,
						owner_struct_decl);
					substituted_param_decl.as<DeclarationNode>().set_default_value(substituted_default);
				}
				applySubstitutedFunctionParameterArrayBounds(
					substituted_param_decl.as<DeclarationNode>(),
					lazy_info.template_params,
					lazy_info.template_args);
				new_ctor_ref.add_parameter_node(substituted_param_decl);
			} else {
				new_ctor_ref.add_parameter_node(param);
			}
		}
		if (!materialize_body) {
			pack_param_info_.resize(saved_ctor_pack_info);
			return new_ctor_node;
		}

		// Build converted_template_args early so member/base initializer expressions
		// can be substituted (they may contain PackExpansionExprNode from patterns like
		// _M_value(std::forward<_Args>(__args)...) that must be expanded now).
		std::vector<TemplateTypeArg> converted_template_args;
		converted_template_args.reserve(lazy_info.template_args.size());
		for (const auto& ttype_arg : lazy_info.template_args) {

			converted_template_args.push_back(ttype_arg);
		}

		auto substituteInitExpr = [&](const ASTNode& expr) -> ASTNode {
			return substituteTemplateParameters(
				expr,
				lazy_info.template_params,
				converted_template_args,
				instantiated_owner_type_index,
				true,
				owner_struct_decl);
		};

		auto substituteInitArg = [&](const ASTNode& arg, std::vector<ASTNode>& out) {
			if (arg.is<ExpressionNode>()) {
				const ExpressionNode& arg_expr = arg.as<ExpressionNode>();
				if (const auto* pack_exp = std::get_if<PackExpansionExprNode>(&arg_expr)) {
					ChunkedVector<ASTNode> expanded;
					if (!expandPackExpansionArgs(
							*pack_exp,
							lazy_info.template_params,
							converted_template_args,
							expanded)) {
						throw InternalError(
							"Concrete constructor initializer pack expansion could not be materialized.");
					}
					for (size_t expansion_index = 0;
						 expansion_index < expanded.size();
						 ++expansion_index) {
						out.push_back(expanded[expansion_index]);
					}
					return;
				}
			}
			out.push_back(substituteInitExpr(arg));
		};

		auto substituteConstructorInitializers =
			[&](const ConstructorDeclarationNode& source, ConstructorDeclarationNode& target) {
			FlashCpp::SymbolTableScope ctor_initializer_scope(ScopeType::Function);
			register_parameters_in_scope(new_ctor_ref.parameter_nodes());

			std::vector<MemberInitializer> substituted_member_initializers;
			substituted_member_initializers.reserve(source.member_initializers().size());
			for (const MemberInitializer& init : source.member_initializers()) {
				ASTNode substituted_initializer = substituteInitExpr(init.initializer_expr);
				substituted_member_initializers.emplace_back(
					init.member_name,
					std::move(substituted_initializer));
			}

			std::vector<BaseInitializer> substituted_base_initializers;
			substituted_base_initializers.reserve(source.base_initializers().size());
			for (const BaseInitializer& init : source.base_initializers()) {
				std::vector<ASTNode> substituted_args;
				substituted_args.reserve(init.arguments.size());
				for (const ASTNode& arg : init.arguments) {
					substituteInitArg(arg, substituted_args);
				}
				substituted_base_initializers.emplace_back(
					resolveBaseInitializerNameForTemplateArgs(
						init.getBaseClassName(),
						lazy_info.template_params,
						converted_template_args),
					std::move(substituted_args));
			}

			std::optional<DelegatingInitializer> substituted_delegating_initializer;
			if (source.delegating_initializer().has_value()) {
				std::vector<ASTNode> substituted_del_args;
				substituted_del_args.reserve(source.delegating_initializer()->arguments.size());
				for (const ASTNode& arg : source.delegating_initializer()->arguments) {
					substituteInitArg(arg, substituted_del_args);
				}
				substituted_delegating_initializer.emplace(std::move(substituted_del_args));
			}

			target.replace_initializers(
				std::move(substituted_member_initializers),
				std::move(substituted_base_initializers),
				std::move(substituted_delegating_initializer));
		};

		// Constructor-template stubs retain parsed inline initializer AST even though
		// their bodies are not materialized yet. Substitute that semantic initializer
		// data for every specialization; out-of-line stubs simply contribute an empty
		// list here and receive their initializers during delayed replay below.
		substituteConstructorInitializers(ctor_decl, new_ctor_ref);
		copyInstantiatedConstructorDeclarationFlags(ctor_decl, new_ctor_ref,
			std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()));
		materializeInstantiatedConstructorNoexcept(new_ctor_ref, ctor_decl,
			std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()));

		std::optional<ASTNode> body_to_substitute;
		if (ctor_decl.is_materialized()) {
			body_to_substitute = ctor_decl.get_definition();
		} else if (ctor_decl.has_template_body_position()) {
			TemplateParamNameVector param_names;
			param_names.reserve(lazy_info.template_params.size());
			for (const auto& tparam_node : lazy_info.template_params) {
				param_names.push_back(tparam_node.nameHandle());
			}
			std::optional<TemplateEnvironment> outer_environment;
			TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
				lazy_info.outer_template_environment_snapshot,
				std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
				std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()),
				outer_environment);
			FlashCpp::TemplateParameterScope template_scope;
			registerTypeParamsInScope(substitution_environment, template_scope);
			ScopedDefinitionLookupContext definition_ctx_scope(
				current_template_definition_lookup_context_,
				lazy_info.definition_lookup_context.is_valid()
					? &lazy_info.definition_lookup_context
					: current_template_definition_lookup_context_);

			// When re-parsing a deferred template constructor body with concrete types,
			// we're no longer in a dependent template context.
			FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
			parsing_template_depth_ = 0;

			SaveHandle current_pos = save_token_position();
			auto parse_ctor_with_current_context = [&]() {
				FlashCpp::ScopedState guard_subs(template_param_substitutions_);
				populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);
				DelayedFunctionBody delayed{
					nullptr,
					ctor_decl.template_body_position(),
					ctor_decl.has_template_initializer_list_position() ? ctor_decl.template_initializer_list_position() : SaveHandle{},
					lazy_info.identity.instantiated_owner_name,
					{},
					nullptr,
					ctor_decl.has_template_initializer_list_position(),
					true,
					false,
					&new_ctor_ref,
					nullptr,
					{},
					false,
					false,
					false,
					true
				};
				if (auto struct_it = getTypesByNameMap().find(lazy_info.identity.instantiated_owner_name);
					struct_it != getTypesByNameMap().end()) {
					delayed.struct_type_index = struct_it->second->type_index_;
				}

				auto block_result = parse_delayed_function_body(delayed, body_to_substitute);
				if (block_result.is_error()) {
					body_to_substitute.reset();
				}
			};

			const bool had_initializers_before_replay =
				!new_ctor_ref.member_initializers().empty() ||
				!new_ctor_ref.base_initializers().empty() ||
				new_ctor_ref.delegating_initializer().has_value();
			parse_ctor_with_current_context();
			if (body_to_substitute.has_value() && !had_initializers_before_replay) {
				substituteConstructorInitializers(new_ctor_ref, new_ctor_ref);
			}
			restore_lexer_position_only(current_pos);
			discard_saved_token(current_pos);
		}

		if (!body_to_substitute.has_value()) {
			FLASH_LOG(Templates, Error,
				"Failed to obtain constructor body for lazy instantiation");
			return std::nullopt;
		}

		ASTNode substituted_body = substituteLazyMemberBody(
			*body_to_substitute,
			lazy_info.template_params,
			converted_template_args,
			lazy_info.outer_template_environment_snapshot,
			instantiated_owner_type_index,
			true,
			owner_struct_decl);
		new_ctor_ref.set_definition(substituted_body);
		new_ctor_ref.set_mangled_name(NameMangling::generateMangledNameFromNode(
			new_ctor_ref, {}, NameMangling::ConstructorVariant::Complete).view());
		pack_param_info_.resize(saved_ctor_pack_info);

		// Constructor templates must remain in the overload set; each concrete
		// instantiation is a distinct specialization. Replacing the template stub
		// would permanently drop other specializations (e.g. TupleImpl(U, const T&)
		// for different U). Non-template lazy OOL ctor stubs are still replaced in
		// place once their body is materialized.
		//
		// Constructor-template specializations are also NOT registered here. Callers
		// such as materializeMatchingConstructorTemplate attach them only after the
		// concrete signature is confirmed to match the call arguments, so failed
		// deduction probes do not pollute the overload set.
		const bool source_is_constructor_template = ctor_decl.has_template_parameters();
		if (source_is_constructor_template) {
			registerLateMaterializedOwningStructRoot(lazy_info.identity.instantiated_owner_name);
			normalizePendingSemanticRoots();
			return new_ctor_node;
		}

		auto struct_it = getTypesByNameMap().find(lazy_info.identity.instantiated_owner_name);
		if (struct_it != getTypesByNameMap().end()) {
			if (StructTypeInfo* struct_info = struct_it->second->getStructInfo()) {
				bool replaced_lazy_stub = false;
				for (auto& member_func : struct_info->member_functions) {
					if (!member_func.is_constructor) {
						continue;
					}
					if (!lazy_info.registry_key.isValid() ||
						getLazyMemberRegistryKeyForOwner(
							lazy_info.identity.instantiated_owner_name,
							member_func.function_decl) != lazy_info.registry_key) {
						continue;
					}
					journalLegacyStructTypeInfoMemberFunctionsMutation(*struct_info);
					member_func.function_decl = new_ctor_node;
					replaced_lazy_stub = true;
					break;
				}
				if (!replaced_lazy_stub) {
					bool already_present = false;
					for (const auto& member_func : struct_info->member_functions) {
						if (!member_func.is_constructor ||
							!member_func.function_decl.is<ConstructorDeclarationNode>()) {
							continue;
						}
						const auto& existing_ctor =
							member_func.function_decl.as<ConstructorDeclarationNode>();
						if (existing_ctor.mangled_name() == new_ctor_ref.mangled_name()) {
							already_present = true;
							break;
						}
					}
					if (!already_present) {
						struct_info->addConstructor(new_ctor_node, lazy_info.access);
					}
				}
			}
		}
		if (auto struct_root = lookupLateMaterializedOwningStructRoot(lazy_info.identity.instantiated_owner_name);
			struct_root.has_value() && struct_root->is<StructDeclarationNode>()) {
			bool replaced_lazy_stub = false;
			for (auto& member_func : struct_root->as<StructDeclarationNode>().member_functions()) {
				if (!member_func.is_constructor) {
					continue;
				}
				if (!lazy_info.registry_key.isValid() ||
					getLazyMemberRegistryKeyForOwner(
						lazy_info.identity.instantiated_owner_name,
						member_func.function_declaration) != lazy_info.registry_key) {
					continue;
				}
				member_func.function_declaration = new_ctor_node;
				replaced_lazy_stub = true;
				break;
			}
			if (!replaced_lazy_stub) {
				auto& struct_decl = struct_root->as<StructDeclarationNode>();
				bool already_present = false;
				for (const auto& member_func : struct_decl.member_functions()) {
					if (!member_func.is_constructor ||
						!member_func.function_declaration.is<ConstructorDeclarationNode>()) {
						continue;
					}
					const auto& existing_ctor =
						member_func.function_declaration.as<ConstructorDeclarationNode>();
					if (existing_ctor.mangled_name() == new_ctor_ref.mangled_name()) {
						already_present = true;
						break;
					}
				}
				if (!already_present) {
					struct_decl.add_constructor(new_ctor_node, lazy_info.access);
				}
			}
		}

		registerLateMaterializedOwningStructRoot(lazy_info.identity.instantiated_owner_name);
		normalizePendingSemanticRoots();

		return new_ctor_node;
	}

	if (lazy_info.identity.kind == DeferredMemberIdentity::Kind::Destructor && lazy_info.identity.original_member_node.is<DestructorDeclarationNode>()) {
		const auto& dtor_decl = lazy_info.identity.original_member_node.as<DestructorDeclarationNode>();
		if (dtor_decl.has_template_body_position()) {
			if (dtor_decl.is_materialized() || !materialize_body) {
				return lazy_info.identity.original_member_node;
			}
			return materializeDeferredDestructor(lazy_info, instantiated_owner_type_index);
		}
		if (!dtor_decl.is_materialized()) {
			throwLazyMemberDefinitionCompileError(
				lazy_info,
				"destructor",
				"has no materialized definition");
		}

		StringHandle dtor_name_handle = effectiveLookupName(lazy_info.identity);
		std::string_view dtor_name_view = StringTable::getStringView(dtor_name_handle);
		// Normalize destructor name for nested template instantiations:
		// - empty: missing in lazy registry entry
		// - qualified: need unqualified "~Class" form
		// - missing '~': malformed name that must be reconstructed
		if (dtor_name_view.empty() || dtor_name_view.find("::") != std::string_view::npos || dtor_name_view[0] != '~') {
			std::string_view struct_name = StringTable::getStringView(lazy_info.identity.instantiated_owner_name);
			std::string_view simple_name = struct_name;
			constexpr size_t kScopeResolutionLen = 2; // "::"
			if (size_t pos = struct_name.rfind("::"); pos != std::string_view::npos) {
				simple_name = struct_name.substr(pos + kScopeResolutionLen);
			}
			dtor_name_handle = StringTable::getOrInternStringHandle(StringBuilder().append("~").append(simple_name).commit());
		}

		auto [new_dtor_node, new_dtor_ref] = emplace_node_ref<DestructorDeclarationNode>(
			lazy_info.identity.instantiated_owner_name, dtor_name_handle);
		new_dtor_ref.set_lazy_member_registry_key(lazy_info.registry_key);
		new_dtor_ref.set_has_noexcept_specifier(dtor_decl.has_noexcept_specifier());

		std::vector<TemplateTypeArg> converted_template_args;
		converted_template_args.reserve(lazy_info.template_args.size());
		for (const auto& ttype_arg : lazy_info.template_args) {

			converted_template_args.push_back(ttype_arg);
		}

		const StructDeclarationNode* owner_struct_decl =
			lazy_info.identity.pattern_owner_struct_node;
		if (owner_struct_decl == nullptr) {
			if (auto owner_symbol = lookup_symbol(
					lazy_info.identity.template_owner_name);
				owner_symbol.has_value() &&
				owner_symbol->is<StructDeclarationNode>()) {
				owner_struct_decl = &owner_symbol->as<StructDeclarationNode>();
			}
		}

		materializeInstantiatedDestructorNoexcept(
			new_dtor_ref, dtor_decl,
			std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(converted_template_args.data(), converted_template_args.size()));

		new_dtor_ref.set_is_inline(dtor_decl.is_inline());
		new_dtor_ref.set_is_constexpr(dtor_decl.is_constexpr());

		ASTNode substituted_body = substituteLazyMemberBody(
			*dtor_decl.get_definition(),
			lazy_info.template_params,
			converted_template_args,
			lazy_info.outer_template_environment_snapshot,
			instantiated_owner_type_index,
			true,
			owner_struct_decl);
		new_dtor_ref.set_definition(substituted_body);

		registerAndNormalizeLateMaterializedTopLevelNode(new_dtor_node);
		return new_dtor_node;
	}

	// Get the original function declaration
	if (!lazy_info.identity.original_member_node.is<FunctionDeclarationNode>()) {
		throw InternalError("Lazy member function node is not a FunctionDeclarationNode");
	}

	const FunctionDeclarationNode& func_decl = lazy_info.identity.original_member_node.as<FunctionDeclarationNode>();
	const DeclarationNode& decl = func_decl.decl_node();

	if (!func_decl.has_any_body_source()) {
		throwLazyMemberDefinitionCompileError(
			lazy_info,
			"member function",
			"has no definition or deferred body position");
	}

	// Look up the owner struct once for use in both return type and parameter alias resolution.
	const StructDeclarationNode* owner_struct_decl =
		lazy_info.identity.pattern_owner_struct_node;
	if (owner_struct_decl == nullptr) {
		if (auto owner_symbol = lookup_symbol(lazy_info.identity.template_owner_name);
			owner_symbol.has_value() && owner_symbol->is<StructDeclarationNode>()) {
			owner_struct_decl = &owner_symbol->as<StructDeclarationNode>();
		}
	}

	// Resolve self-referential types: when a member function's return type or parameter type
	// refers to the template class itself (e.g., W& in W<T>::operator+=), the type_index
	// still points to the uninstantiated template base (e.g., W with size=0). We need to
	// resolve it to the instantiated class (e.g., W<int> with correct size). The owner
	// TypeIndex was resolved once at function entry and is reused for that purpose.
	// Invariant: fn_identifier_token.handle() == effectiveLookupName(lazy_info.identity).
	// This is asserted below after finalization (Slice 5).
	// Slice 4: use the canonical instantiated lookup name (from identity) as the
	// function identifier token so the emitted body matches the stub's registered name.
	StringHandle fn_name_handle = effectiveLookupName(lazy_info.identity);
	SubstitutedMemberFunctionShell shell = createSubstitutedMemberFunctionShell(
		func_decl,
		decl.type_node(),
		decl.type_specifier_node().token(),
		lazy_info.identity.instantiated_owner_name,
		lazy_info.template_params,
		lazy_info.template_args,
		owner_struct_decl,
		instantiated_owner_type_index,
		TypeIndex{}, // No pre-resolved return TypeIndex override
		lazy_info.identity.operator_kind,
		fn_name_handle, // Keep registry canonical lookup name stable across replay
		StringHandle{}, // No partial-pattern pointer-depth clamp in lazy replay path
		false,		   // Do not re-apply bound metadata to full substitution
		true);		   // Force resolved TypeIndex onto full AST substitutions
	ASTNode new_func_node = shell.function_node;
	FunctionDeclarationNode& new_func_ref = *shell.function;
	new_func_ref.set_lazy_member_registry_key(lazy_info.registry_key);
	const TypeInfo* owner_type_info = tryGetTypeInfo(instantiated_owner_type_index);
	if (owner_type_info == nullptr) {
		throw InternalError("Lazy member instantiation has no resolvable owner TypeIndex");
	}
	NamespaceHandle owner_namespace = owner_type_info->namespaceHandle();
	if (!owner_namespace.isValid()) {
		owner_namespace = func_decl.namespace_handle();
	}
	if (!owner_namespace.isValid()) {
		owner_namespace = NamespaceRegistry::GLOBAL_NAMESPACE;
	}
	new_func_ref.set_namespace_handle(owner_namespace);
	// Apply cv before body replay so injected `this` and implicit-this overload
	// ranking observe a const receiver inside const methods.
	new_func_ref.set_is_const_member_function(lazy_info.identity.is_const_method);
	new_func_ref.set_is_volatile_member_function(
		hasCVQualifier(lazy_info.identity.cv_qualifier, CVQualifier::Volatile));
	new_func_ref.set_function_reference_qualifier(lazy_info.identity.ref_qualifier);
	if (hasTemplateEnvironmentSnapshotBindings(lazy_info.outer_template_environment_snapshot)) {
		TemplateParamNameVector outer_param_names;
		TemplateArgInfoVector outer_args;
		populateTemplateEnvironmentLegacyViews(
			lazy_info.outer_template_environment_snapshot,
			outer_param_names,
			outer_args);
		new_func_ref.set_outer_template_bindings(outer_param_names, outer_args);
	}

	// Substitute and copy parameters, expanding variadic pack parameters into N individual
	// parameters (args_0, args_1, ...) and populating pack_param_info_ for body expansion.
	size_t saved_pack_info = pack_param_info_.size();
	struct PackParamInfoRestoreGuard {
		std::vector<PackParamInfo>& pack_info;
		size_t saved_size;
		~PackParamInfoRestoreGuard() {
			pack_info.resize(saved_size);
		}
	} pack_info_restore_guard{pack_param_info_, saved_pack_info};
	substituteAndCopyMemberFunctionParameters(
		func_decl.parameter_nodes(),
		new_func_ref,
		lazy_info.template_params,
		lazy_info.template_args,
		owner_struct_decl,
		instantiated_owner_type_index,
		TypeIndex{},
		TypeIndex{},
		SubstitutedDefaultArgumentPolicy::SubstituteTemplateParameters,
		true,  // Preserve declared parameter cv-qualifier in this path
		false, // Do not re-apply bound metadata to full substitution
		true,  // Force resolved TypeIndex onto full AST substitutions
		false); // Plain member lazy replay does not need dependent member-template signature preservation
	copy_function_properties(new_func_ref, func_decl);
	materializeInstantiatedFunctionExplicit(new_func_ref, func_decl, lazy_info.template_params, lazy_info.template_args);
	if (!materialize_body && func_decl.has_noexcept_expression()) {
		ASTNode substituted_noexcept = substituteTemplateParameters(
			func_decl.noexcept_expression()->node(),
			lazy_info.template_params,
			lazy_info.template_args,
			instantiated_owner_type_index,
			true,
			owner_struct_decl);
		FunctionSignature exception_specification;
		exception_specification.is_noexcept = func_decl.is_noexcept();
		exception_specification.noexcept_expression =
			ExpressionHandle(substituted_noexcept);
		foldInstantiatedNoexceptSpecification(
			exception_specification,
			std::span<const TemplateParameterNode>(
				lazy_info.template_params.data(),
				lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(
				lazy_info.template_args.data(),
				lazy_info.template_args.size()));
		new_func_ref.set_noexcept(exception_specification.is_noexcept);
		if (exception_specification.noexcept_expression.has_value()) {
			new_func_ref.set_noexcept_expression(
				*exception_specification.noexcept_expression);
		} else {
			new_func_ref.clear_noexcept_expression();
		}
	}
	if (!materialize_body) {
		compute_and_set_mangled_name(new_func_ref);
		return new_func_node;
	}

	// Get the function body - either from definition or by re-parsing from saved position
	std::optional<ASTNode> body_to_substitute;
	StringHandle body_reparse_failure_reason;

	const bool has_saved_body_position = func_decl.has_template_body_position();
	const bool has_parsed_body = func_decl.is_materialized();
	const bool parsed_body_has_local_class =
		has_parsed_body &&
		AstTraversal::visitASTUntil(
			*func_decl.get_definition(),
			[](const ASTNode& body_node) {
				return body_node.is<StructDeclarationNode>() &&
					body_node.as<StructDeclarationNode>().is_local_class();
			});
	const bool replay_saved_body =
		has_saved_body_position && (!has_parsed_body || parsed_body_has_local_class);
	if (has_saved_body_position && has_parsed_body) {
		FLASH_LOG(Templates, Trace, "Lazy member function has both parsed body and saved body position; ",
			parsed_body_has_local_class
				? "replaying local class declarations with concrete template bindings"
				: "using the parsed body for structural substitution");
	}

	if (replay_saved_body) {
		FLASH_LOG(Templates, Trace, "Lazy member function body: re-parsing from saved position");
		FLASH_LOG(
			Templates,
			Debug,
			"Lazy member replay metadata: key=",
			lazy_info.registry_key,
			", node=",
			reinterpret_cast<uintptr_t>(&func_decl),
			", body_pos=",
			static_cast<size_t>(func_decl.template_body_position()));
		// Re-parse the function body from saved position
		// This is needed for member struct templates where body parsing is deferred

		// Set up template parameter types in the type system for body parsing
		TemplateParamNameVector param_names;
		param_names.reserve(lazy_info.template_params.size());
		for (const auto& tparam_node : lazy_info.template_params) {
			param_names.push_back(tparam_node.nameHandle());
		}
		if (hasTemplateEnvironmentSnapshotBindings(lazy_info.outer_template_environment_snapshot)) {
			TemplateParamNameVector outer_param_names;
			TemplateArgInfoVector outer_args;
			populateTemplateEnvironmentLegacyViews(
				lazy_info.outer_template_environment_snapshot,
				outer_param_names,
				outer_args);
			for (StringHandle outer_name : outer_param_names) {
				param_names.push_back(outer_name);
			}
		}
		std::optional<TemplateEnvironment> outer_environment;
		TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
			lazy_info.outer_template_environment_snapshot,
			std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()),
			outer_environment);
		FlashCpp::TemplateParameterScope template_scope;
		registerTypeParamsInScope(substitution_environment, template_scope);

		// Save current position and parsing context
		SaveHandle current_pos = save_token_position();

		// When re-parsing a lazy member function body with concrete types,
		// we're no longer in a dependent template context. Set parsing_template_depth_
		// to false so that constant expressions like sizeof(int) are evaluated.
		FlashCpp::ScopedState guard_ptb(parsing_template_depth_);  // saves depth, restores on exit
		parsing_template_depth_ = 0;	 // suppress template body context during lazy instantiation

		// Restore to the function body start
		restore_lexer_position_only(func_decl.template_body_position());

		auto parse_body_with_current_context = [&]() {
			// Set up template parameter substitutions so non-type params (e.g., int N)
			// are resolved during parse_block() just as in try_instantiate_single_template.
			FlashCpp::ScopedState guard_subs(template_param_substitutions_);
			populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);

			// Parse the function body
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			for (const auto& pn : param_names) {
				pushCurrentTemplateParamName(pn);
			}

			FlashCpp::ScopedState guard_local_class_replay(replaying_template_member_local_classes_);
			replaying_template_member_local_classes_ = parsed_body_has_local_class;
			auto block_result = parse_function_body();	// handles function-try-blocks

			if (!block_result.is_error() && block_result.node().has_value()) {
				body_to_substitute = block_result.node();
			}
		};

		if (auto struct_it = getTypesByNameMap().find(lazy_info.identity.instantiated_owner_name);
			struct_it != getTypesByNameMap().end()) {
			FlashCpp::FunctionParsingScopeGuard func_guard(
				*this,
				true,
				!func_decl.is_static(),
				nullptr,
				lazy_info.identity.instantiated_owner_name,
				struct_it->second->type_index_,
				new_func_ref.parameter_nodes(),
				&new_func_ref);
			parse_body_with_current_context();
		} else {
			FlashCpp::SymbolTableScope func_scope(ScopeType::Function);
			FlashCpp::ScopedState guard_current_function(current_function_);
			current_function_ = &new_func_ref;
			register_parameters_in_scope(new_func_ref.parameter_nodes());
			parse_body_with_current_context();
		}

		// Restore original position
		restore_lexer_position_only(current_pos);
		discard_saved_token(current_pos);
		if (!body_to_substitute.has_value()) {
			StringBuilder reason_builder;
			body_reparse_failure_reason = StringTable::getOrInternStringHandle(
				reason_builder
					.append("failed to reparse lazy member body for ")
					.append(StringTable::getStringView(lazy_info.identity.instantiated_owner_name))
					.append("::")
					.append(StringTable::getStringView(fn_name_handle))
					.commit());
			new_func_ref.mark_failed_substitution(body_reparse_failure_reason);
			FLASH_LOG(Templates, Debug, "Marked lazy member function as failed substitution after body reparse: ",
					  StringTable::getStringView(body_reparse_failure_reason));
			const TemplateSubstitutionFailurePolicy failure_policy = currentTemplateSubstitutionFailurePolicy();
			if (failure_policy == TemplateSubstitutionFailurePolicy::HardUse) {
				throw CompileError(std::string(StringTable::getStringView(body_reparse_failure_reason)));
			}
			if (failure_policy == TemplateSubstitutionFailurePolicy::SfinaeProbe) {
				return std::nullopt;
			}
		}
	} else if (has_parsed_body) {
		// Use the already-parsed definition only when no deferred body position is available.
		body_to_substitute = func_decl.get_definition();
	}

		// Substitute template parameters in the function body
		if (body_to_substitute.has_value()) {
		// Build template argument vector for registration.
		// Use the full lazy-info parameter list here: for member templates this already
		// contains both the enclosing class template bindings and the member template's own
		// parameters. Using only the snapshot would drop the inner bindings and leave
		// dependent uses like sizeof(U) unresolved.
		TemplateParameterVector substitution_params;
		std::vector<TemplateTypeArg> converted_template_args;
		substitution_params.reserve(lazy_info.template_params.size());
		converted_template_args.reserve(lazy_info.template_args.size());
		for (const TemplateParameterNode& template_param : lazy_info.template_params) {
			substitution_params.push_back(template_param);
		}
		for (const auto& ttype_arg : lazy_info.template_args) {
			converted_template_args.push_back(ttype_arg);
		}
		// Also include outer template parameter bindings so that references to
		// enclosing-class params (e.g. OuterV, MiddleV) inside the re-parsed body
		// are substituted with their concrete values.
		if (hasTemplateEnvironmentSnapshotBindings(lazy_info.outer_template_environment_snapshot)) {
			TemplateParamNameVector outer_pnames;
			TemplateArgInfoVector outer_pargs;
			populateTemplateEnvironmentLegacyViews(
				lazy_info.outer_template_environment_snapshot, outer_pnames, outer_pargs);
			const size_t outer_count = std::min(outer_pnames.size(), outer_pargs.size());
			for (size_t i = 0; i < outer_count; ++i) {
				// Template param lists are small (typically ≤ 5 entries per level),
				// so a linear scan to skip duplicates is fine here.
				bool already_present = false;
				for (const auto& ep : substitution_params) {
					if (ep.nameHandle() == outer_pnames[i]) { already_present = true; break; }
				}
				if (already_present)
					continue;
				Token outer_tok(Token::Type::Identifier, StringTable::getStringView(outer_pnames[i]), 0, 0, 0);
				const TypeInfo::TemplateArgInfo& outer_arg_info = outer_pargs[i];
				const TemplateTypeArg outer_arg = toTemplateTypeArg(outer_arg_info);
				if (outer_arg.is_value) {
					// Non-type parameter (e.g. int N): TemplateParameterNode(name, TypeSpecifierNode, token)
					// creates kind = NonType so substituteTemplateParameters correctly matches it.
					TypeSpecifierNode nttp_type(
						outer_arg.type_index.withCategory(outer_arg.typeEnum()),
						TypeQualifier::None,
						get_type_size_bits(outer_arg.typeEnum()),
						outer_tok,
						outer_arg.cv_qualifier);
					nttp_type.set_reference_qualifier(outer_arg.ref_qualifier);
					for (size_t ptr_i = 0; ptr_i < outer_arg.pointer_depth; ++ptr_i) {
						CVQualifier ptr_cv = CVQualifier::None;
						if (ptr_i < outer_arg.pointer_cv_qualifiers.size()) {
							ptr_cv = outer_arg.pointer_cv_qualifiers[ptr_i];
						}
						nttp_type.add_pointer_level(ptr_cv);
					}
					if (outer_arg.is_array) {
						nttp_type.set_array_dimensions(
							std::span<const size_t>(outer_arg_info.array_dimensions.data(), outer_arg_info.array_dimensions.size()));
					}
					if (outer_arg.hasFunctionSignature()) {
						nttp_type.set_function_signature(outer_arg.functionSignature());
					}
					substitution_params.push_back(TemplateParameterNode(outer_pnames[i], nttp_type, outer_tok));
				} else {
					// Type parameter (e.g. typename T): TemplateParameterNode(name, token) gives kind = Type.
					substitution_params.push_back(TemplateParameterNode(outer_pnames[i], outer_tok));
				}
				converted_template_args.push_back(outer_arg);
			}
		}

		// Push struct parsing context so that get_class_template_pack_size can find pack info in the registry
		// This is needed for sizeof...(Pack) to work in lazy member function bodies
		StructParsingContext struct_ctx;
		struct_ctx.struct_name = StringTable::getStringView(lazy_info.identity.instantiated_owner_name);
		struct_ctx.struct_node = nullptr;
		struct_ctx.local_struct_info = nullptr;
		struct_parsing_context_stack_.push_back(struct_ctx);
		auto pop_struct_ctx = [this](void*) {
			if (!struct_parsing_context_stack_.empty())
				struct_parsing_context_stack_.pop_back();
		};
		std::unique_ptr<void, decltype(pop_struct_ctx)> struct_ctx_scope(reinterpret_cast<void*>(1), pop_struct_ctx);

		FlashCpp::SymbolTableScope func_scope(ScopeType::Function);
		FlashCpp::ScopedState guard_current_function(current_function_);
		current_function_ = &new_func_ref;
		register_parameters_in_scope(new_func_ref.parameter_nodes());
		ASTNode substituted_body = substituteLazyMemberBody(
			*body_to_substitute,
			std::span<const TemplateParameterNode>(substitution_params.data(), substitution_params.size()),
			std::span<const TemplateTypeArg>(converted_template_args.data(), converted_template_args.size()),
			lazy_info.outer_template_environment_snapshot,
			instantiated_owner_type_index,
			!func_decl.is_static(),
			owner_struct_decl);
		std::optional<TemplateEnvironment> outer_environment;
		TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
			lazy_info.outer_template_environment_snapshot,
			std::span<const TemplateParameterNode>(substitution_params.data(), substitution_params.size()),
			std::span<const TemplateTypeArg>(converted_template_args.data(), converted_template_args.size()),
			outer_environment);
		ExpressionSubstitutor owner_substitutor(substitution_environment, *this);
		owner_substitutor.setCurrentOwnerTypeName(lazy_info.identity.instantiated_owner_name);
		owner_substitutor.setCurrentOwnerDeclaration(owner_struct_decl);
		substituted_body = owner_substitutor.substitute(substituted_body);
		new_func_ref.set_definition(substituted_body);

		ASTNode resolved_return_type_node = new_func_ref.decl_node().type_node();
		const TypeInfo* return_type_info = tryGetTypeInfo(
			new_func_ref.decl_node().type_specifier_node().type_index());
		if (return_type_info != nullptr &&
			return_type_info->isDependentMemberType() &&
			return_type_info->hasDependentQualifiedName() &&
			resolveDependentMemberAlias(
				resolved_return_type_node,
				std::span<const TemplateParameterNode>(
					substitution_params.data(), substitution_params.size()),
				std::span<const TemplateTypeArg>(
					converted_template_args.data(), converted_template_args.size())) ==
				DependentAliasResolutionStatus::Resolved) {
			new_func_ref.decl_node().set_type_node(
				resolved_return_type_node.as<TypeSpecifierNode>());
		}
	}

	// Carry the const-method qualifier so mangling emits 'K' (Itanium) / 'QEBA' (MSVC).
	new_func_ref.set_is_const_member_function(lazy_info.identity.is_const_method);
	new_func_ref.set_is_volatile_member_function(hasCVQualifier(lazy_info.identity.cv_qualifier, CVQualifier::Volatile));
	new_func_ref.set_function_reference_qualifier(lazy_info.identity.ref_qualifier);

	if (new_func_ref.is_materialized()) {
		finalize_function_after_definition(new_func_ref);
	} else {
		// This is essential so the call expression can carry the correct mangled name
		// and codegen can resolve the correct function for each template instantiation
		compute_and_set_mangled_name(new_func_ref);
	}

	// Slice 5: assert that the emitted body's name matches the canonical identity name.
	{
		StringHandle expected = effectiveLookupName(lazy_info.identity);
		StringHandle actual = new_func_ref.decl_node().identifier_token().handle();
		if (actual != expected) {
			FLASH_LOG_FORMAT(Templates, Warning,
							 "Slice 5 identity assertion: emitted body name '{}' != expected '{}' for {}::{}",
							 StringTable::getStringView(actual),
							 StringTable::getStringView(expected),
							 StringTable::getStringView(lazy_info.identity.instantiated_owner_name),
							 StringTable::getStringView(expected));
		}
	}

	StringBuilder qualified_name_builder;
	qualified_name_builder.append(StringTable::getStringView(lazy_info.identity.instantiated_owner_name))
		.append("::")
		.append(effectiveLookupName(lazy_info.identity));
	StringHandle qualified_name_handle = StringTable::getOrInternStringHandle(qualified_name_builder.commit());
	OuterTemplateBinding outer_binding;
	collectOuterTemplateBinding(lazy_info.template_params, lazy_info.template_args, outer_binding);
	gTemplateRegistry.registerOuterTemplateBinding(qualified_name_handle, std::move(outer_binding));

	// Add the instantiated function to the AST so it gets visited during codegen
	// This is safe now that the StringBuilder bug is fixed
	registerAndNormalizeLateMaterializedTopLevelNode(new_func_node);

	// Also update the StructTypeInfo to replace the signature-only function with the full definition
	// Find the struct in getTypesByNameMap()
	auto struct_it = getTypesByNameMap().find(lazy_info.identity.instantiated_owner_name);
	if (struct_it != getTypesByNameMap().end()) {
		TypeInfo* struct_type_info = struct_it->second;
		StructTypeInfo* struct_info = struct_type_info->getStructInfo();
		if (struct_info) {
			// Find and update the member function
			for (auto& member_func : struct_info->member_functions) {
				if (getLazyMemberRegistryKeyForOwner(
						lazy_info.identity.instantiated_owner_name,
						member_func.function_decl) == lazy_info.registry_key) {
					// Replace with the instantiated function
					journalLegacyStructTypeInfoMemberFunctionsMutation(*struct_info);
					member_func.function_decl = new_func_node;
					FLASH_LOG(Templates, Trace, "Updated StructTypeInfo with instantiated function body");
					break;
				}
			}
		}
	}

	FLASH_LOG(Templates, Debug, "Successfully instantiated lazy member function: ",
			  lazy_info.identity.instantiated_owner_name, "::", effectiveLookupName(lazy_info.identity));

	return new_func_node;
}

// Instantiate a lazy static member on-demand
// This is called when a static member is accessed for the first time
// Returns true if instantiation was performed, false if not needed or failed
bool Parser::instantiateLazyStaticMember(StringHandle instantiated_class_name, StringHandle member_name) {
	// Check if this member needs lazy instantiation
	if (!LazyStaticMemberRegistry::getInstance().needsInstantiation(instantiated_class_name, member_name)) {
		return false;  // Not registered for lazy instantiation
	}

	StringHandle instantiation_key = StringTable::getOrInternStringHandle(
		StringBuilder().append(instantiated_class_name).append("::"sv).append(member_name).commit());
	static std::unordered_set<StringHandle> lazy_static_members_in_progress;
	if (lazy_static_members_in_progress.contains(instantiation_key)) {
		throw CompileError("Circular dependency between lazy static member initializers: " + std::string(instantiation_key.view()));
	}
	struct LazyStaticMemberInProgressGuard {
		std::unordered_set<StringHandle>& in_progress;
		StringHandle key;
		~LazyStaticMemberInProgressGuard() {
			in_progress.erase(key);
		}
	} inProgressGuard{lazy_static_members_in_progress, instantiation_key};
	lazy_static_members_in_progress.insert(instantiation_key);

	FLASH_LOG(Templates, Trace, "Lazy instantiation triggered for static member: ",
			  instantiated_class_name, "::", member_name);

	// Get the lazy member info (returns a pointer to avoid copying)
	const LazyStaticMemberInfo* lazy_info_ptr = LazyStaticMemberRegistry::getInstance().getLazyStaticMemberInfo(
		instantiated_class_name, member_name);
	if (!lazy_info_ptr) {
		FLASH_LOG(Templates, Error, "Failed to get lazy static member info for: ",
				  instantiated_class_name, "::", member_name);
		return false;
	}
	const LazyStaticMemberInfo& lazy_info = *lazy_info_ptr;
	const TemplateParameterVector& lazy_template_params_inline =
		lazy_info.template_params;

	// Find the struct_info to add the member to
	auto type_it = getTypesByNameMap().find(instantiated_class_name);
	if (type_it == getTypesByNameMap().end()) {
		FLASH_LOG(Templates, Error, "Failed to find struct info for: ", instantiated_class_name);
		return false;
	}

	StructTypeInfo* struct_info = type_it->second->getStructInfo();
	if (!struct_info) {
		FLASH_LOG(Templates, Error, "Type is not a struct: ", instantiated_class_name);
		return false;
	}

	// Perform initializer substitution if needed
	std::optional<ASTNode> substituted_initializer = lazy_info.initializer;

	auto try_reparse_lazy_static_initializer = [&]() -> bool {
		if (!lazy_info.initializer_position.has_value() || !lazy_info.declaration.has_value()) {
			FLASH_LOG(Templates, Trace, "try_reparse_lazy_static_initializer: skipping — ",
					  !lazy_info.initializer_position.has_value() ? "no initializer_position" : "no declaration");
			return false;
		}
		if (!lazy_info.declaration->is<DeclarationNode>()) {
			FLASH_LOG(Templates, Trace, "try_reparse_lazy_static_initializer: skipping — declaration is not a DeclarationNode");
			return false;
		}

		TemplateParamNameVector param_names;
		param_names.reserve(lazy_info.template_params.size());
		for (const auto& tparam_node : lazy_info.template_params) {
			param_names.push_back(tparam_node.nameHandle());
		}
		std::optional<TemplateEnvironment> outer_environment;
		TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
			lazy_info.outer_template_environment_snapshot,
			std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
			std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()),
			outer_environment);
		FlashCpp::TemplateParameterScope template_scope;
		registerTypeParamsInScope(substitution_environment, template_scope);

		SaveHandle current_pos = save_token_position();
		ScopedLexerPositionRestore lexer_restore(*this, current_pos);
		FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
		// Keep template-context parsing semantics during replay so dependent NTTP
		// expressions are preserved as AST and can be concretely substituted below.
		parsing_template_depth_ = 1;
		ScopedDefinitionLookupContext ctx_scope(
			current_template_definition_lookup_context_,
			lazy_info.definition_lookup_context.is_valid()
				? &lazy_info.definition_lookup_context
				: current_template_definition_lookup_context_);
		FlashCpp::ScopedState guard_subs(template_param_substitutions_);
		populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);
		const std::vector<std::pair<StringHandle, size_t>> saved_pack_sizes =
			template_param_pack_sizes_;
		ScopeGuard restore_pack_sizes([this, &saved_pack_sizes]() {
			template_param_pack_sizes_ = saved_pack_sizes;
		});
		for (const TemplateParameterNode& replay_param :
			 std::span<const TemplateParameterNode>(
				 lazy_info.template_params.data(),
				 lazy_info.template_params.size())) {
			if (!replay_param.is_variadic()) {
				continue;
			}
			template_param_pack_sizes_.emplace_back(
				replay_param.nameHandle(),
				countPackSizeFromParams(
					replay_param.name(),
					std::span<const TemplateParameterNode>(
						lazy_info.template_params.data(),
						lazy_info.template_params.size()),
					lazy_info.template_args.size())
					.value_or(0));
		}
		FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
		for (StringHandle param_name : param_names) {
			pushCurrentTemplateParamName(param_name);
		}

		TypeIndex struct_type_index{};
		if (auto inner_type_it = getTypesByNameMap().find(instantiated_class_name);
			inner_type_it != getTypesByNameMap().end()) {
			struct_type_index = inner_type_it->second->type_index_;
		}
		member_function_context_stack_.push_back({instantiated_class_name, struct_type_index, nullptr, struct_info});
		struct MemberContextGuard {
			Parser* parser;
			~MemberContextGuard() {
				if (!parser->member_function_context_stack_.empty()) {
					parser->member_function_context_stack_.pop_back();
				}
			}
		} member_ctx_scope{this};

		restore_lexer_position_only(*lazy_info.initializer_position);

		ASTNode decl_copy = *lazy_info.declaration;
		DeclarationNode& decl = decl_copy.as<DeclarationNode>();
		TypeSpecifierNode& type_spec = decl.type_specifier_node();

		if (peek() == "="_tok) {
			FLASH_LOG(Templates, Trace, "try_reparse_lazy_static_initializer: reparsing from '=' position");
			ParseResult init_result = parse_copy_initialization(decl, type_spec);
			if (!init_result.is_error()) {
				substituted_initializer = init_result.node();
			} else {
				FLASH_LOG(Templates, Trace,
					"try_reparse_lazy_static_initializer: parse_copy_initialization failed for ",
					decl.identifier_token().value(), ": ",
					init_result.error_message(),
					" - falling back to stored initializer AST");
				substituted_initializer.reset();
			}
			FLASH_LOG(Templates, Trace, "try_reparse_lazy_static_initializer: parse_copy_initialization result has_value=",
					  substituted_initializer.has_value());
		} else if (peek() == "{"_tok) {
			ParseResult init_result = parse_brace_initializer(type_spec);
			if (!init_result.is_error()) {
				substituted_initializer = init_result.node();
			} else {
				FLASH_LOG(Templates, Trace,
					"try_reparse_lazy_static_initializer: brace initializer parse failed for ",
					decl.identifier_token().value(), ": ",
					init_result.error_message(),
					" - falling back to stored initializer AST");
				substituted_initializer.reset();
			}
		} else {
			return false;
		}

		lexer_restore.restoreNow();
		return substituted_initializer.has_value();
	};

	bool structural_initializer_accepted = false;
	if (lazy_info.needs_substitution) {
		const std::span<const TemplateParameterNode> lazy_param_span(lazy_info.template_params.data(), lazy_info.template_params.size());
		const bool requires_replay_metadata = static_initializer_requires_replay_metadata(lazy_info.initializer, lazy_param_span);
		if (requires_replay_metadata) {
			const DeclarationNode* structural_member_declaration = nullptr;
			if (lazy_info.declaration.has_value()) {
				structural_member_declaration = get_decl_from_symbol(*lazy_info.declaration);
			}
			std::optional<ASTNode> structural_initializer = substitute_static_member_initializer_if_bound(
				lazy_info.initializer, lazy_param_span, std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()),
				instantiated_class_name, type_it->second->type_index_.withCategory(TypeCategory::Struct), struct_info->declaration_node, struct_info,
				structural_member_declaration, struct_info->getNamespaceHandle(), lazy_info.definition_lookup_context);
			if (structural_initializer.has_value()) {
				substituted_initializer = structural_initializer;
				structural_initializer_accepted = true;
			}
		}
		if (!structural_initializer_accepted && (!requires_replay_metadata || !try_reparse_lazy_static_initializer())) {
			substituted_initializer = lazy_info.initializer;
		}
	}

	if (!structural_initializer_accepted && lazy_info.needs_substitution && lazy_info.initializer.has_value() &&
		lazy_info.initializer->is<ExpressionNode>()) {
		const ExpressionNode& expr = lazy_info.initializer->as<ExpressionNode>();
		const auto& template_params = lazy_template_params_inline;
		const auto& template_args = lazy_info.template_args;

		// Helper to calculate pack size for substitution
		auto calculate_pack_size = [&](std::string_view pack_name) -> std::optional<size_t> {
			for (size_t i = 0; i < template_params.size(); ++i) {
				const TemplateParameterNode& tparam = template_params[i];
				if (tparam.name() == pack_name && tparam.is_variadic()) {
					size_t non_variadic_count = 0;
					for (const auto& param : template_params) {
						if (!param.is_variadic()) {
							non_variadic_count++;
						}
					}
					return template_args.size() - non_variadic_count;
				}
			}
			return std::nullopt;
		};

		// Helper to create a numeric literal from pack size
		auto make_pack_size_literal = [&](size_t pack_size) -> ASTNode {
			std::string_view pack_size_str = StringBuilder().append(pack_size).commit();
			Token num_token(Token::Type::Literal, pack_size_str, 0, 0, 0);
			return emplace_node<ExpressionNode>(
				NumericLiteralNode(num_token, static_cast<unsigned long long>(pack_size), TypeCategory::Int, TypeQualifier::None, 32));
		};

		bool was_substituted = false;

		// Handle SizeofPackNode
		if (const auto* sizeof_pack_ptr = std::get_if<SizeofPackNode>(&expr)) {
			const SizeofPackNode& sizeof_pack = *sizeof_pack_ptr;
			if (auto pack_size = calculate_pack_size(sizeof_pack.pack_name())) {
				substituted_initializer = make_pack_size_literal(*pack_size);
				was_substituted = true;
			}
		}
		// Handle FoldExpressionNode
		else if (std::holds_alternative<FoldExpressionNode>(expr)) {
			const FoldExpressionNode& fold = std::get<FoldExpressionNode>(expr);
			std::string_view pack_name = fold.pack_name();
			std::string_view op = fold.op();

			// Find the parameter pack
			std::optional<size_t> pack_param_idx;
			for (size_t p = 0; p < template_params.size(); ++p) {
				const TemplateParameterNode& tparam = template_params[p];
				if (tparam.name() == pack_name && tparam.is_variadic()) {
					pack_param_idx = p;
					break;
				}
			}

			if (pack_param_idx.has_value()) {
				// Collect pack values
				std::vector<int64_t> pack_values;
				bool all_values_found = true;

				size_t non_variadic_count = 0;
				for (const auto& param : template_params) {
					if (!param.is_variadic()) {
						non_variadic_count++;
					}
				}

				for (size_t i = non_variadic_count; i < template_args.size() && all_values_found; ++i) {
					if (template_args[i].is_value) {
						pack_values.push_back(template_args[i].value);
					} else {
						all_values_found = false;
					}
				}

				if (all_values_found && !pack_values.empty()) {
					auto fold_result = ConstExpr::evaluate_fold_expression(op, pack_values);
					if (fold_result.has_value()) {
						// Create a bool literal for && and ||, numeric for others
						if (op == "&&" || op == "||") {
							Token bool_token(Token::Type::Keyword, *fold_result ? "true"sv : "false"sv, 0, 0, 0);
							substituted_initializer = emplace_node<ExpressionNode>(
								BoolLiteralNode(bool_token, *fold_result != 0));
						} else {
							std::string_view val_str = StringBuilder().append(static_cast<uint64_t>(*fold_result)).commit();
							Token num_token(Token::Type::Literal, val_str, 0, 0, 0);
							substituted_initializer = emplace_node<ExpressionNode>(
								NumericLiteralNode(num_token, static_cast<unsigned long long>(*fold_result), TypeCategory::Int, TypeQualifier::None, 64));
						}
						was_substituted = true;
					}
				}
			}
		}
		// Handle TemplateParameterReferenceNode
		else if (std::holds_alternative<TemplateParameterReferenceNode>(expr)) {
			const TemplateParameterReferenceNode& tparam_ref = std::get<TemplateParameterReferenceNode>(expr);
			if (auto subst = substitute_nontype_template_param(
					tparam_ref.param_name().view(), template_args, lazy_info.template_params)) {
				substituted_initializer = subst;
				was_substituted = true;
			}
		}
		// Handle IdentifierNode that might be a template parameter
		else if (std::holds_alternative<IdentifierNode>(expr)) {
			const IdentifierNode& id_node = std::get<IdentifierNode>(expr);
			if (auto subst = substitute_nontype_template_param(
					id_node.name(), template_args, lazy_info.template_params)) {
				substituted_initializer = subst;
				was_substituted = true;
			}
		}

		// Saved initializer source is now the primary substitution path. Keep the AST-based
		// substitutor only for lazy statics that still arrive without replayable source metadata
		// or that reduce to specialized expression forms first and still need a final rewrite.
		if (!was_substituted) {
			// Use ExpressionSubstitutor for general template parameter substitution
			std::optional<TemplateEnvironment> outer_environment;
			TemplateEnvironment substitution_environment = buildLazySubstitutionEnvironment(
				lazy_info.outer_template_environment_snapshot,
				std::span<const TemplateParameterNode>(template_params.data(), template_params.size()),
				std::span<const TemplateTypeArg>(template_args.data(), template_args.size()),
				outer_environment);
			auto sub_map = buildSubstitutionParamMap(substitution_environment);
			if (!sub_map.empty()) {
				ExpressionSubstitutor substitutor(substitution_environment, *this);
				substitutor.setCurrentOwnerTypeName(struct_info->getName());
				substituted_initializer = substitutor.substitute(substituted_initializer.value());
				FLASH_LOG(Templates, Trace, "Applied general template parameter substitution to lazy static member initializer");
			}
		}

		if (substituted_initializer.has_value()) {
			substituted_initializer = rebindStaticMemberInitializerFunctionCalls(
				substituted_initializer.value(),
				struct_info,
				true);
		}

		if (substituted_initializer.has_value()) {
			std::unordered_set<StringHandle> referenced_lazy_members;
			RebindStaticMemberAst::visitAST(substituted_initializer.value(), [&](const ASTNode& node) {
				if (node.is<IdentifierNode>()) {
					StringHandle referenced_name = node.as<IdentifierNode>().getOrInternNameHandle();
					if (referenced_name != lazy_info.member_name &&
						LazyStaticMemberRegistry::getInstance().needsInstantiation(instantiated_class_name, referenced_name)) {
						referenced_lazy_members.insert(referenced_name);
					}
				}
			});

			for (StringHandle referenced_name : referenced_lazy_members) {
				instantiateLazyStaticMember(instantiated_class_name, referenced_name);
			}
		}

		// Try to evaluate the substituted expression to a constant value.
		// This turns expressions like "1 * __static_sign$hash::value / __static_gcd$hash::value"
		// into a single NumericLiteralNode, enabling downstream constexpr evaluation.
		if (substituted_initializer.has_value() && substituted_initializer->is<ExpressionNode>()) {
			ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
			// Provide struct context so the evaluator prefers same-struct member functions over globals.
			eval_ctx.struct_info = struct_info;
			// Provide template args so sizeof(T) etc. resolve correctly.
			std::optional<TemplateEnvironment> outer_environment;
			eval_ctx.template_environment = buildLazySubstitutionEnvironment(
				lazy_info.outer_template_environment_snapshot,
				std::span<const TemplateParameterNode>(lazy_info.template_params.data(), lazy_info.template_params.size()),
				std::span<const TemplateTypeArg>(lazy_info.template_args.data(), lazy_info.template_args.size()),
				outer_environment);
			for (size_t i = 0; i < lazy_info.template_params.size() && i < lazy_info.template_args.size(); ++i) {
				eval_ctx.template_param_names.push_back(lazy_info.template_params[i].name());
				eval_ctx.template_args.push_back(lazy_info.template_args[i]);
			}
			auto eval_result = ConstExpr::Evaluator::evaluate(*substituted_initializer, eval_ctx);
			if (!eval_result.success()) {
				FLASH_LOG(Templates, Warning, "Inner ConstExpr eval FAILED for substituted lazy member initializer (error: ",
						  eval_result.error_message, ")");
			}
			if (eval_result.success()) {
				int64_t val = eval_result.as_int();
				if (val < 0) {
					// For negative values, create UnaryOperator('-', NumericLiteral(abs(val)))
					// to avoid uint64_t cast producing wrong string/value
					std::string_view val_str = StringBuilder().append(static_cast<uint64_t>(-static_cast<uint64_t>(val))).commit();
					Token num_token(Token::Type::Literal, val_str, 0, 0, 0);
					auto& literal_node = emplace_node_ref<ExpressionNode>(
											 NumericLiteralNode(num_token, static_cast<unsigned long long>(-static_cast<uint64_t>(val)), TypeCategory::Int, TypeQualifier::None, 64))
											 .second;
					Token minus_token(Token::Type::Operator, "-"sv, 0, 0, 0);
					substituted_initializer = emplace_node<ExpressionNode>(
						UnaryOperatorNode(minus_token, ASTNode(&literal_node), true, false));
				} else {
					std::string_view val_str = StringBuilder().append(static_cast<uint64_t>(val)).commit();
					Token num_token(Token::Type::Literal, val_str, 0, 0, 0);
					substituted_initializer = emplace_node<ExpressionNode>(
						NumericLiteralNode(num_token, static_cast<unsigned long long>(val), TypeCategory::Int, TypeQualifier::None, 64));
				}
				FLASH_LOG(Templates, Trace, "Evaluated lazy static member initializer to constant: ", val);
			}
		}
	}

	// Perform type substitution
	TypeSpecifierNode original_type_spec(lazy_info.memberType(), TypeQualifier::None, lazy_info.size * 8, Token{}, CVQualifier::None);
	original_type_spec.set_type_index(lazy_info.type_index);

	TypeIndex substituted_type_index = substitute_template_parameter(
		original_type_spec, lazy_template_params_inline, lazy_info.template_args);

	size_t substituted_size = get_type_size_bits(substituted_type_index.category()) / 8;
	if (lazy_info.is_array) {
		for (size_t dim_size : lazy_info.array_dimensions) {
			substituted_size *= dim_size;
		}
	}

	// Update the existing static member with the computed initializer
	// (The member was already added during template instantiation with std::nullopt initializer)
	if (!struct_info->updateStaticMemberInitializerWithMetadata(
			lazy_info.member_name,
			substituted_initializer,
			lazy_info.declaration,
			lazy_info.initializer_position,
			lazy_info.definition_lookup_context)) {
		// Member doesn't exist yet - add it (shouldn't normally happen with lazy instantiation)
		struct_info->addStaticMember(
			lazy_info.member_name,
			substituted_type_index,
			substituted_size,
			lazy_info.alignment,
			lazy_info.access,
			substituted_initializer,
			lazy_info.cv_qualifier,
			lazy_info.reference_qualifier,
			lazy_info.pointer_depth,
			lazy_info.is_array,
			lazy_info.array_dimensions,
			lazy_info.declaration,
			lazy_info.initializer_position,
			lazy_info.definition_lookup_context,
			lazy_info.is_constexpr);
		struct_info->static_members.back().canonical_type_id =
			lazy_info.canonical_type_id;
	}

	// Mark as instantiated (remove from lazy registry)
	LazyStaticMemberRegistry::getInstance().markInstantiated(instantiated_class_name, member_name);
	registerLateMaterializedOwningStructRoot(instantiated_class_name);

	FLASH_LOG(Templates, Debug, "Successfully instantiated lazy static member: ",
			  instantiated_class_name, "::", member_name);

	return true;
}

// Phase 2: Instantiate a lazy class to the specified phase
// Returns true if instantiation was performed or already at/past target phase, false on failure
bool Parser::instantiateLazyClassToPhase(StringHandle instantiated_name, ClassInstantiationPhase target_phase) {
	auto& registry = LazyClassInstantiationRegistry::getInstance();

	// Check if the class is registered for lazy instantiation
	if (!registry.isRegistered(instantiated_name)) {
		// Not a lazily instantiated class - might be already fully instantiated or not a template
		return true;
	}

	// Check if already at or past target phase
	ClassInstantiationPhase current_phase = registry.getCurrentPhase(instantiated_name);
	if (static_cast<uint8_t>(current_phase) >= static_cast<uint8_t>(target_phase)) {
		return true;	 // Already done
	}

	const LazyClassInstantiationInfo* lazy_info = registry.getLazyClassInfo(instantiated_name);
	if (!lazy_info) {
		FLASH_LOG(Templates, Error, "Failed to get lazy class info for: ", instantiated_name);
		return false;
	}

	FLASH_LOG(Templates, Debug, "Instantiating lazy class '", instantiated_name,
			  "' from phase ", static_cast<int>(current_phase),
			  " to phase ", static_cast<int>(target_phase));

	// Phase A -> B transition: Compute size and alignment
	if (current_phase < ClassInstantiationPhase::Layout &&
		target_phase >= ClassInstantiationPhase::Layout) {

		// Look up the type info
		auto type_it = getTypesByNameMap().find(instantiated_name);
		if (type_it == getTypesByNameMap().end()) {
			FLASH_LOG(Templates, Error, "Type not found in getTypesByNameMap(): ", instantiated_name);
			return false;
		}

		// Get the StructTypeInfo and ensure layout is computed
		// Note: Layout computation happens during try_instantiate_class_template
		// when the struct_info is created, so this phase is mostly about
		// ensuring members have been processed for size computation
		const TypeInfo* type_info = type_it->second;
		if (type_info->isStruct()) {
			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info) {
				// Layout is already computed during minimal instantiation
				// Just verify it's valid
				if (!struct_info->sizeInBytes().is_set() && !struct_info->members.empty()) {
					FLASH_LOG(Templates, Warning, "Struct has members but zero size: ", instantiated_name);
				}
			}
		}

		registry.updatePhase(instantiated_name, ClassInstantiationPhase::Layout);
		current_phase = ClassInstantiationPhase::Layout;

		FLASH_LOG(Templates, Trace, "Completed Layout phase for: ", instantiated_name);
	}

	// Phase B -> C transition: Instantiate all members and base classes
	if (current_phase < ClassInstantiationPhase::Full &&
		target_phase >= ClassInstantiationPhase::Full) {

		// Force instantiate all static members
		auto type_it = getTypesByNameMap().find(instantiated_name);
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			const StructTypeInfo* struct_info = type_it->second->getStructInfo();
			if (struct_info) {
				// Trigger lazy instantiation of all static members
				for (const auto& static_member : struct_info->static_members) {
					if (!static_member.initializer.has_value()) {
						// May need lazy instantiation
						instantiateLazyStaticMember(instantiated_name, static_member.name);
					}
				}
			}
		}

		// Mark as fully instantiated
		registry.markFullyInstantiated(instantiated_name);

		FLASH_LOG(Templates, Trace, "Completed Full phase for: ", instantiated_name);
	}

	normalizePendingSemanticRoots();

	return true;
}

// Phase 3: Evaluate a lazy type alias on-demand
// Returns the evaluated type and type index, or nullopt if not found/failed
std::optional<TypeIndex> Parser::evaluateLazyTypeAlias(
	StringHandle instantiated_class_name, StringHandle member_name) {

	auto& registry = LazyTypeAliasRegistry::getInstance();

	// Check for cached result first
	auto cached = registry.getCachedResult(instantiated_class_name, member_name);
	if (cached.has_value()) {
		FLASH_LOG(Templates, Debug, "Using cached type alias result for: ",
				  instantiated_class_name, "::", member_name);
		return cached;
	}

	// Get the lazy alias info (nullptr if not registered)
	const LazyTypeAliasInfo* lazy_info = registry.getLazyTypeAliasInfo(instantiated_class_name, member_name);
	if (!lazy_info) {
		return std::nullopt;	 // Not registered for lazy evaluation
	}

	FLASH_LOG(Templates, Trace, "Evaluating lazy type alias: ",
			  instantiated_class_name, "::", member_name);

	// Evaluate the type alias by substituting template parameters
	if (!lazy_info->unevaluated_target.is<TypeSpecifierNode>()) {
		FLASH_LOG(Templates, Error, "Lazy type alias target is not a TypeSpecifierNode: ",
				  instantiated_class_name, "::", member_name);
		return std::nullopt;
	}

	const TypeSpecifierNode& target_type = lazy_info->unevaluated_target.as<TypeSpecifierNode>();

	// Perform template parameter substitution
	const TemplateParameterVector& lazy_template_params_inline =
		lazy_info->template_params;
	TypeIndex substituted_type_index = substitute_template_parameter(
		target_type, lazy_template_params_inline, lazy_info->template_args);

	// Cache the result
	registry.markEvaluated(instantiated_class_name, member_name, substituted_type_index);

	FLASH_LOG(Templates, Trace, "Successfully evaluated lazy type alias: ",
			  instantiated_class_name, "::", member_name,
			  " -> type=", static_cast<int>(substituted_type_index.category()), ", index=", substituted_type_index);

	return substituted_type_index;
}

// Phase 4: Instantiate a lazy nested type on-demand
// Returns the type index of the instantiated nested type, or nullopt if not found/failed
std::optional<TypeIndex> Parser::instantiateLazyNestedType(
	StringHandle parent_class_name, StringHandle nested_type_name) {

	auto& registry = LazyNestedTypeRegistry::getInstance();

	// Get the lazy nested type info (nullptr if not registered or already instantiated)
	const LazyNestedTypeInfo* lazy_info = registry.getLazyNestedTypeInfo(parent_class_name, nested_type_name);
	if (!lazy_info) {
		return std::nullopt;	 // Not registered for lazy instantiation (or already instantiated)
	}

	FLASH_LOG(Templates, Trace, "Instantiating lazy nested type: ",
			  parent_class_name, "::", nested_type_name);

	// Get the nested type declaration
	if (!lazy_info->nested_type_declaration.is<StructDeclarationNode>()) {
		FLASH_LOG(Templates, Error, "Lazy nested type declaration is not a StructDeclarationNode: ",
				  parent_class_name, "::", nested_type_name);
		return std::nullopt;
	}

	const StructDeclarationNode& nested_struct = lazy_info->nested_type_declaration.as<StructDeclarationNode>();

	// Create the qualified name for the nested type
	std::string_view qualified_name = StringTable::getStringView(lazy_info->qualified_name);

	// Check if type already exists (may have been instantiated through another path)
	auto existing_type_it = getTypesByNameMap().find(lazy_info->qualified_name);
	if (existing_type_it != getTypesByNameMap().end()) {
		TypeIndex existing_index = existing_type_it->second->type_index_;
		registry.markInstantiated(parent_class_name, nested_type_name);
		return existing_index;
	}

	// Derive the declaration-site namespace from the parent class name, not the
	// nested type's qualified_name. The qualified_name (e.g., "ns::Container$hash::Inner")
	// would create a bogus "Container$hash" namespace via fromQualifiedName. Instead,
	// look up the parent class's NamespaceHandle which correctly gives "ns".
	NamespaceHandle decl_ns = gSymbolTable.get_current_namespace_handle();
	{
		auto parent_it = getTypesByNameMap().find(lazy_info->parent_class_name);
		if (parent_it != getTypesByNameMap().end()) {
			NamespaceHandle parent_ns = parent_it->second->namespaceHandle();
			if (parent_ns.isValid()) {
				decl_ns = parent_ns;
			}
		}
	}

	// Create a new struct type for the nested class
	TypeInfo& nested_type_info = add_struct_type(lazy_info->qualified_name, decl_ns);
	const TemplateParameterVector& parent_template_params_inline = lazy_info->parent_template_params;
	TypeIndex type_index = nested_type_info.type_index_;

	// Create StructTypeInfo for the nested type in the cold arena
	StructTypeInfo* nested_struct_info = &nested_type_info.emplaceStructInfo(lazy_info->qualified_name, nested_struct.default_access(), nested_struct.is_union(), decl_ns);

	auto instantiated_nested_struct = emplace_node<StructDeclarationNode>(
		nested_struct.name(),
		nested_struct.is_class(),
		nested_struct.is_union());
	StructDeclarationNode& instantiated_nested_struct_ref = instantiated_nested_struct.as<StructDeclarationNode>();
	nested_struct_info->declaration_node = &instantiated_nested_struct_ref;
	for (const ClassUsingDeclaration& using_declaration : nested_struct.class_using_declarations()) {
		instantiated_nested_struct_ref.add_class_using_declaration(using_declaration.target_name, using_declaration.member_name,
			using_declaration.target_type_index, using_declaration.target_base_ordinal, using_declaration.access);
	}
	instantiated_nested_struct_ref.set_injected_class_pattern_declaration(&nested_struct);
	if (lazy_info->enclosing_class_declaration != nullptr) {
		// Publish the selected specialization's declaration as the owner chain
		// root, so canonical Itanium names reach its template arguments.
		instantiated_nested_struct_ref.set_enclosing_class(lazy_info->enclosing_class_declaration);
	}
	setOuterTemplateBindingsFromParams(
		instantiated_nested_struct_ref,
		lazy_info->parent_template_params,
		lazy_info->parent_template_args);

	// Process members with template parameter substitution
	for (const auto& member_decl : nested_struct.members()) {
		const DeclarationNode& decl = member_decl.declaration.as<DeclarationNode>();
		const TypeSpecifierNode& type_spec = decl.type_specifier_node();

		// Substitute template parameters using parent's template args
		TypeIndex substituted_type_index = substitute_template_parameter(
			type_spec, parent_template_params_inline, lazy_info->parent_template_args);
		TypeSpecifierNode substituted_type_spec = type_spec;
		substituted_type_spec.set_type_index(substituted_type_index);
		materializeSubstitutedFunctionTypeMetadata(
			*this,
			substituted_type_spec,
			type_spec,
			lazy_info->parent_template_params,
			lazy_info->parent_template_args);

		// Get size and alignment for the member
		auto [member_size, member_alignment] = calculateResolvedMemberSizeAndAlignment(substituted_type_spec, substituted_type_index);

		// Get the name from the identifier token
		StringHandle member_name_handle = decl.identifier_token().handle();

		// Substitute default member initializers with the parent's concrete args.
		std::optional<ASTNode> substituted_default_initializer;
		if (member_decl.default_initializer.has_value()) {
			substituted_default_initializer = substituteTemplateParameters(*member_decl.default_initializer, lazy_info->parent_template_params,
				lazy_info->parent_template_args);
		}

		// Add member to nested struct info
		const TypeId canonical_member_type_id = importCanonicalStructMemberType(
			requireFrontendContext().canonicalTypes(), substituted_type_spec, false, false, std::span<const size_t>{});
		nested_struct_info->addMember(
			member_name_handle,
			substituted_type_index,
			canonical_member_type_id,
			member_size,
			member_alignment,
			member_decl.access,
			std::move(substituted_default_initializer),
			type_spec.reference_qualifier(),
			member_size * 8,
			false,  // is_array
			{},		// array_dimensions
			false,  // pointee_array_declarator
			static_cast<int>(type_spec.runtime_pointer_depth()),
			member_decl.bitfield_width,
			getCanonicalFunctionPointerSignature(substituted_type_spec),
			member_decl.is_no_unique_address,
			substituted_type_spec.top_level_cv_qualifier());
	}

	for (const auto& type_alias : nested_struct.type_aliases()) {
		if (!type_alias.type_node.is<TypeSpecifierNode>()) {
			continue;
		}
		const TypeSpecifierNode& alias_type_spec = type_alias.type_node.as<TypeSpecifierNode>();
		TypeIndex substituted_alias_index = substitute_template_parameter(
			alias_type_spec, lazy_info->parent_template_params, lazy_info->parent_template_args);
		TypeSpecifierNode substituted_alias_spec = alias_type_spec;
		substituted_alias_spec.set_type_index(substituted_alias_index);
		substituted_alias_spec.set_size_in_bits(get_type_size_bits(substituted_alias_index.category()));
		const TypeInfo* alias_semantic_source = tryGetTypeInfo(substituted_alias_index);
		if (!isConcreteAliasSemanticSource(alias_semantic_source)) {
			alias_semantic_source = nullptr;
		}
		StringHandle qualified_alias_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(lazy_info->qualified_name).append("::").append(type_alias.alias_name).commit());
		const int alias_size_bits = substituted_alias_spec.size_in_bits();
		TypeInfo& alias_type_info =
			alias_semantic_source != nullptr
				? add_type_alias_copy(qualified_alias_name, substituted_alias_index, alias_size_bits, substituted_alias_spec, *alias_semantic_source)
				: add_type_alias_copy(qualified_alias_name, substituted_alias_index, alias_size_bits, substituted_alias_spec);
		getTypesByNameMap().insert_or_assign(qualified_alias_name, &alias_type_info);
	}

	for (size_t nested_base_index = 0; nested_base_index < nested_struct.base_classes().size(); ++nested_base_index) {
		const BaseClassSpecifier& base = nested_struct.base_classes()[nested_base_index];
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		if (base.is_deferred) {
			base_type_info = nullptr;
			bool matches_parent_parameter = false;
			for (size_t param_index = 0;
				 param_index < lazy_info->parent_template_params.size() && param_index < lazy_info->parent_template_args.size();
				 ++param_index) {
				if (lazy_info->parent_template_params[param_index].name() != base.name) {
					continue;
				}
				matches_parent_parameter = true;
				const TemplateTypeArg& base_arg = lazy_info->parent_template_args[param_index];
				if (base_arg.type_index.is_valid()) {
					base_type_info = tryGetTypeInfo(base_arg.type_index);
				}
				break;
			}
			if (!matches_parent_parameter) {
				// A deferred template-id base is replayed from the full metadata below.
				continue;
			}
		}
		if (base_type_info == nullptr) {
			base_type_info = findTypeByName(StringTable::getOrInternStringHandle(base.name));
		}
		if (base_type_info == nullptr || base_type_info->getStructInfo() == nullptr) {
			throw InternalError("Nested class base type was not materialized");
		}
		nested_struct_info->addBaseClass(
			StringTable::getStringView(base_type_info->name()), base_type_info->registeredTypeIndex().withCategory(base_type_info->typeEnum()),
			base.access, base.is_virtual);
		if (nested_base_index < BaseClassSpecifier::NoSourceOrdinal) {
			nested_struct_info->base_classes.back().source_ordinal = static_cast<uint16_t>(nested_base_index);
		}
	}

	replayDeferredTemplateBasesForPattern(
		nested_struct, std::span<const TemplateParameterNode>(lazy_info->parent_template_params.data(), lazy_info->parent_template_params.size()),
		std::span<const TemplateTypeArg>(lazy_info->parent_template_args.data(), lazy_info->parent_template_args.size()),
		std::span<const TemplateTypeArg>(lazy_info->parent_template_args.data(), lazy_info->parent_template_args.size()),
		*nested_struct_info);

	// Finalize layout. Deferred template bases are added to StructTypeInfo above
	// and do not appear in the pattern AST's direct base list.
	if (!nested_struct_info->base_classes.empty()) {
		nested_struct_info->finalizeWithBases();
	} else {
		nested_struct_info->finalize();
	}

	// Process member functions: register for lazy instantiation and add signatures to StructTypeInfo.
	// Uses the shared helper defined in Parser_Templates_Inst_ClassTemplate.cpp (included first
	// in the unity build, so it is visible here).
	TemplateEnvironmentSnapshot nested_outer_snapshot = buildTemplateEnvironmentSnapshotFromBindings(
		lazy_info->parent_template_params,
		lazy_info->parent_template_args,
		nullptr);
	std::optional<ASTNode> instantiated_destructor;
	for (const StructMemberFunctionDecl& mem_func : nested_struct.member_functions()) {
		if (!mem_func.is_destructor) {
			continue;
		}
		instantiated_destructor = tryMaterializeNestedTemplateDestructor(
			*this, mem_func, nested_struct, nested_type_info, parent_template_params_inline, lazy_info->parent_template_args);
		if (!instantiated_destructor.has_value()) {
			continue;
		}
		instantiated_nested_struct_ref.add_destructor(*instantiated_destructor, mem_func.access, mem_func.is_virtual);
		// A class has exactly one destructor, so this is the only declaration the
		// special-member materializer below can be asked to substitute.
		break;
	}
	const NestedDestructorOwner destructor_owner = instantiated_destructor.has_value() ? NestedDestructorOwner::Instantiation : NestedDestructorOwner::Pattern;
	registerNestedMemberFunctionsForLazy(nested_struct, *nested_struct_info, lazy_info->parent_class_name, lazy_info->qualified_name,
		parent_template_params_inline, lazy_info->parent_template_args,
		hasTemplateEnvironmentSnapshotBindings(nested_outer_snapshot) ? &nested_outer_snapshot : nullptr,
		shouldCommitTemplateInstantiationArtifacts(), destructor_owner,
		[&](const StructMemberFunctionDecl&) -> ASTNode {
			if (!instantiated_destructor.has_value()) {
				throw InternalError("Instantiated nested destructor is missing");
			}
			return *instantiated_destructor;
		});

	if (!nested_struct_info->hasAnyConstructor()) {
		nested_struct_info->needs_default_constructor = true;
	}

	nested_type_info.attachStructInfo(*nested_struct_info);
	nested_type_info.bindStructInfoOwnership();

	// Mark as instantiated (removes from lazy registry)
	registry.markInstantiated(parent_class_name, nested_type_name);

	FLASH_LOG(Templates, Debug, "Successfully instantiated lazy nested type: ",
			  qualified_name, " (type_index=", type_index, ")");

	return type_index;
}

// Try to parse an out-of-line template member function definition
// Pattern: template<typename T> ReturnType ClassName<T>::functionName(...) { ... }
// Returns true if successfully parsed, false if not an out-of-line definition
