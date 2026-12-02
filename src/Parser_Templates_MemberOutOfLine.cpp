#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "TemplateFunctionSignatureShape.h"
#include "TypeTraitEvaluator.h"

std::optional<bool> Parser::try_parse_out_of_line_template_member(
	const TemplateParameterVector& template_params,
	const TemplateParamNameVector& template_param_names,
	const TemplateParameterVector& inner_template_params,
	const TemplateParamNameVector& inner_template_param_names,
	const std::optional<ASTNode>& head_requires_clause) {
	auto makeQualifiedClassIdentifier = [&](std::string_view class_name) {
		return QualifiedIdentifier::fromQualifiedName(
			class_name,
			gSymbolTable.get_current_namespace_handle());
	};
	auto resolveOwnerName = [&](std::string_view class_name) {
		StringHandle exact_owner_name =
			StringTable::getOrInternStringHandle(class_name);
		const NamespaceHandle definition_namespace =
			gSymbolTable.get_current_namespace_handle();
		if (definition_namespace.isValid() &&
			!definition_namespace.isGlobal()) {
			const std::string_view definition_namespace_name =
				gNamespaceRegistry.getQualifiedName(definition_namespace);
			if (!class_name.starts_with(definition_namespace_name) ||
				class_name.size() <= definition_namespace_name.size() + 2 ||
				class_name.substr(definition_namespace_name.size(), 2) != "::") {
				exact_owner_name = StringTable::getOrInternStringHandle(
					StringBuilder()
						.append(definition_namespace_name)
						.append("::")
						.append(class_name)
						.commit());
			}
		}
		return exact_owner_name;
	};
	auto resolvePatternOwner = [&](std::string_view class_name)
		-> const StructDeclarationNode* {
		const std::optional<ASTNode> owner_template =
			gTemplateRegistry.lookupTemplate(resolveOwnerName(class_name));
		if (owner_template.has_value() &&
			owner_template->is<TemplateClassDeclarationNode>()) {
			return &owner_template->as<TemplateClassDeclarationNode>()
				.class_decl_node();
		}
		return nullptr;
	};
	// A plain class has no registered class-template pattern owner. Its
	// declaration is published under a class EntityId, so the type registry can
	// hand back the owning declaration without deriving identity from a source
	// spelling. Instances, injected patterns, and template-owned declarations
	// are declined: their members must resolve through the owning template.
	auto resolvePlainClassOwner = [&](std::string_view class_name)
		-> StructDeclarationNode* {
		const TypeInfo* owner_type = findTypeByName(resolveOwnerName(class_name));
		if (owner_type == nullptr || !owner_type->isStruct() ||
			owner_type->isTemplateInstantiation()) {
			return nullptr;
		}
		const StructTypeInfo* owner_struct = owner_type->getStructInfo();
		if (owner_struct == nullptr || owner_struct->declaration_node == nullptr) {
			return nullptr;
		}
		const StructDeclarationNode& declaration = *owner_struct->declaration_node;
		if (!declaration.has_entity_id() || declaration.has_template_decl_id() ||
			declaration.has_canonical_specialization_owner()) {
			return nullptr;
		}
		// ASTNode deliberately holds non-const pointers to globally-owned nodes;
		// the declaration itself arrived from the published type registry.
		return &ASTNode(&declaration).as<StructDeclarationNode>();
	};

	// Save position in case this isn't an out-of-line definition
	SaveHandle saved_pos = save_token_position();

	// Check for out-of-line constructor/destructor pattern first:
	// ClassName<Args>::ClassName(...)  (constructor)
	// ClassName<Args>::~ClassName()    (destructor)
	// ns::ClassName<Args>::ClassName(...)  (namespace-qualified constructor)
	// parse_type_specifier would consume the full qualified name as a type, so detect this early
	if (peek().is_identifier()) {
		Token potential_class = peek_info();
		SaveHandle ctor_check = save_token_position();
		bool is_dtor = false;
		bool past_scope_op = false;

		// Quick check: simple ClassName[<...>]::[~]ClassName( pattern (no namespace prefix)
		// consume_constructor_or_destructor_prefix advances past ClassName[<...>]::[~]
		// and leaves the position just before the second ClassName on success.
		auto simple = consume_constructor_or_destructor_prefix(potential_class.value());
		if (simple.detected) {
			is_dtor = simple.is_destructor;
			past_scope_op = true;
		} else {
			// Consume failed — restore to before the prefix attempt
			restore_token_position(ctor_check);
			ctor_check = save_token_position();
			// Complex case: namespace-qualified, nested class patterns
			advance(); // consume first name (could be namespace or class name)

			// Skip namespace qualifiers: ns1::ns2::ClassName<Args>::ClassName(...)
			// Keep advancing past identifier::identifier until we find identifier< or identifier::~
			while (peek() == "::"_tok && !peek().is_eof()) {
				// Look ahead to see if this is namespace::name or class::ctor pattern
				SaveHandle ns_check = save_token_position();
				advance(); // consume '::'
				bool is_dtor_check = false;
				if (peek_info().value() == "~") {
					is_dtor_check = true;
				}
				if (!is_dtor_check && peek().is_identifier()) {
					Token next_name = peek_info();
					advance(); // consume name
					if (peek() == "<"_tok || peek() == "::"_tok) {
						// This name is either a class (followed by <Args>) or another namespace (followed by ::)
						// Update potential_class and continue
						potential_class = next_name;
						if (peek() == "<"_tok) {
							skip_template_arguments();
						}
						discard_saved_token(ns_check);
						continue;
					} else if (peek() == "("_tok && next_name.value() == potential_class.value()) {
						// Found ClassName::ClassName( pattern without template args
						restore_token_position(ns_check);
						break;
					}
					// Unexpected pattern - restore and break
					restore_token_position(ns_check);
					break;
				}
				// Found :: followed by ~ or non-identifier - restore and let main logic handle it
				restore_token_position(ns_check);
				break;
			}

			// Handle both ClassName<Args>::ClassName(...) and ClassName::ClassName(...)
			if (peek() == "<"_tok) {
				skip_template_arguments();
			}
			if (peek() == "::"_tok) {
				advance(); // consume '::'
				if (peek_info().value() == "~") {
					advance(); // consume '~'
					is_dtor = true;
				}
				past_scope_op = true;
			}
		}

		if (past_scope_op) {
			// Handle nested class member function: ClassName<Args>::NestedClass::ctor/dtor/func(...)
			// E.g., basic_ostream<_CharT, _Traits>::sentry::sentry(...)
			//        basic_ostream<_CharT, _Traits>::sentry::~sentry()
			if (!is_dtor && peek().is_identifier() && peek_info().value() != potential_class.value()) {
				SaveHandle nested_check = save_token_position();
				Token nested_class_token = peek_info();
				advance(); // consume nested class name
				if (peek() == "::"_tok) {
					advance(); // consume '::'
					bool is_nested_dtor = false;
					if (peek_info().value() == "~") {
						advance(); // consume '~'
						is_nested_dtor = true;
					}
					if (peek().is_identifier()) {
						advance(); // consume function name
						if (peek() == "("_tok) {
							// Out-of-line nested class member function definition
							// Skip the entire definition (params, body, etc.)
							discard_saved_token(nested_check);
							discard_saved_token(ctor_check);
							FLASH_LOG_FORMAT(Templates, Trace,
											 "Skipping out-of-line nested class member function: {}::{}::{}",
											 potential_class.value(), nested_class_token.value(),
											 (is_nested_dtor ? "~dtor" : "ctor/func"));
							skip_balanced_parens();
							FlashCpp::MemberQualifiers nested_quals;
							skip_function_trailing_specifiers(nested_quals);
							// Skip member initializer list
							if (peek() == ":"_tok) {
								advance();
								while (!peek().is_eof() && peek() != ";"_tok) {
									if (peek() == "("_tok)
										skip_balanced_parens();
									else if (peek() == "{"_tok) {
										skip_balanced_braces();
										if (peek() != ","_tok)
											break;
									} else
										advance();
								}
							}
							if (peek() == "{"_tok)
								skip_balanced_braces();
							else if (peek() == "="_tok) {
								advance(); // consume '='
								if (peek() == "default"_tok || peek() == "delete"_tok)
									advance();
								if (peek() == ";"_tok)
									advance();
							} else if (peek() == ";"_tok)
								advance();
							discard_saved_token(saved_pos);
							return true;
						}
					}
				}
				// Not a nested class member - restore to after the first '::'
				restore_token_position(nested_check);
			}
			if (peek().is_identifier() && peek_info().value() == potential_class.value()) {
				Token ctor_name_token = peek_info();
				advance(); // consume constructor/destructor name
				if (peek() == "("_tok) {
						// This IS a constructor/destructor definition!
					discard_saved_token(ctor_check);
					std::string_view ctor_class_name = potential_class.value();

						// Create a void return type for constructors/destructors
					auto void_type = emplace_node<TypeSpecifierNode>(TypeCategory::Void, TypeQualifier::None, 0, ctor_name_token, CVQualifier::None);
					auto [ctor_decl_node, ctor_decl_ref] = emplace_node_ref<DeclarationNode>(void_type, ctor_name_token);
					auto [ctor_func_node, ctor_func_ref] = emplace_node_ref<FunctionDeclarationNode>(ctor_decl_ref, ctor_name_token.value());

						// Parse parameter list
					FlashCpp::ParsedParameterList ctor_params;
					auto ctor_param_result = parse_parameter_list(ctor_params);
					if (ctor_param_result.is_error()) {
						discard_saved_token(saved_pos);
						return true; // consumed tokens, can't backtrack
					}
					for (const auto& param : ctor_params.parameters) {
						ctor_func_ref.add_parameter_node(param);
					}
					ctor_func_ref.set_is_variadic(ctor_params.is_variadic);

						// Skip trailing specifiers (const, noexcept, etc.)
					FlashCpp::MemberQualifiers ctor_quals;
					skip_function_trailing_specifiers(ctor_quals);
						// Skip requires clause if present, diagnosing a missing constraint-expression
					skip_trailing_requires_clause();
					SaveHandle ctor_initializer_list_start{};
					bool ctor_has_initializer_list = false;
					// Skip member initializer list (for constructors)
					if (peek() == ":"_tok) {
						ctor_initializer_list_start = save_token_position();
						ctor_has_initializer_list = true;
						advance(); // consume ':'
							// Skip entries: name(args), name{args}, name<T>(args), ...
							// Brace-init in the list must be skipped as balanced
							// pairs so we don't confuse them with the function body '{'.
						while (!peek().is_eof() && peek() != ";"_tok) {
							if (peek() == "("_tok) {
								skip_balanced_parens();
							} else if (peek() == "{"_tok) {
									// Could be brace-init (member{val}) or function body.
									// After balanced braces, if next is ',' there are more initializers;
									// otherwise we've found the function body start.
								skip_balanced_braces();
								if (peek() != ","_tok)
									break;
							} else {
								advance();
							}
						}
					}

						// Save body position and consume body / = default / = delete
					bool ctor_is_defaulted = false;
					SaveHandle ctor_body_start = save_token_position();
					if (peek() == "{"_tok) {
						skip_balanced_braces();
					} else if (peek() == "="_tok) {
							// Handle = default; and = delete;
						advance(); // consume '='
						if (peek() == "default"_tok) {
							ctor_is_defaulted = true;
							advance(); // special member, may be defaulted
						} else if (peek() == "delete"_tok) {
							// An out-of-line constructor/destructor is never the
							// first declaration ([dcl.fct.def.delete]/1).
							throw makeStructuredCompileError(
								context_.diagnostics(),
								DiagnosticId::DeletedDefinitionNotFirstDeclaration,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(current_token_),
								"Deleted definition must be the first declaration",
								{});
						}
						if (peek() == ";"_tok) {
							advance(); // consume ';'
						}
					} else if (peek() == ";"_tok) {
						advance();
					}

						// Register as out-of-line member function
					OutOfLineMemberFunction out_of_line_ctor;
					out_of_line_ctor.pattern_owner_struct_node =
						resolvePatternOwner(ctor_class_name);
					out_of_line_ctor.template_params = template_params;
					out_of_line_ctor.function_node = ctor_func_node;
					out_of_line_ctor.body_start = ctor_body_start;
					out_of_line_ctor.initializer_list_start = ctor_initializer_list_start;
					out_of_line_ctor.template_param_names = template_param_names;
					out_of_line_ctor.inner_template_params = inner_template_params;
					out_of_line_ctor.inner_template_param_names = inner_template_param_names;
					setOutOfLineMemberFunctionFlag(
						out_of_line_ctor.flags,
						OutOfLineMemberFunctionFlags::HasInitializerList,
						ctor_has_initializer_list);
					setOutOfLineMemberFunctionFlag(
						out_of_line_ctor.flags,
						OutOfLineMemberFunctionFlags::IsDefaulted,
						ctor_is_defaulted);
					out_of_line_ctor.definition_lookup_context =
						buildDefinitionLookupContextFromToken(
							ctor_name_token,
							StringTable::getOrInternStringHandle(ctor_class_name));

					gTemplateRegistry.registerOutOfLineMember(
						makeQualifiedClassIdentifier(ctor_class_name),
						out_of_line_ctor);

					FLASH_LOG(Templates, Trace, "Registered out-of-line template ",
							  (is_dtor ? "destructor" : "constructor"), ": ",
							  ctor_class_name);
					discard_saved_token(saved_pos);
					return true;
				}
			}
		}
		restore_token_position(ctor_check);
	}

	// parse_type_specifier() deliberately skips declaration specifiers, so capture constexpr/constinit
	// before parsing the type and propagate them to the replay declaration metadata.
	FlashCpp::DeclarationSpecifiers declaration_specs = parse_declaration_specifiers();
	const bool out_of_line_decl_is_constexpr = declaration_specs.is_constexpr();
	const bool out_of_line_decl_is_constinit = declaration_specs.is_constinit();

	// Try to parse return type
	ParseResult return_type_result;
	{
		FlashCpp::ScopedState implicit_typename_guard(parsing_implicit_typename_context_);
		parsing_implicit_typename_context_ = true;
		return_type_result = parse_type_specifier();
	}
	if (return_type_result.is_error() || !return_type_result.node().has_value()) {
		restore_token_position(saved_pos);
		return std::nullopt;
	}

	ASTNode return_type_node = *return_type_result.node();
	return_type_node.as<TypeSpecifierNode>().add_cv_qualifier(
		declaration_specs.cv_qualifier);

	// Apply pointer/reference modifiers to the return type. The class-template
	// scanner uses the same helper when it recovers a definition's return type,
	// so both paths publish the same signature shape for a declarator such as
	// `T* Class<T>::address(T*)`. The previous token-skipping loop dropped the
	// pointer level and made a redeclaration probe fail against its declaration.
	if (return_type_node.is<TypeSpecifierNode>()) {
		consume_pointer_ref_modifiers(return_type_node.as<TypeSpecifierNode>());
	}

	// Check for class name (identifier) or constructor pattern
	// For constructors: ClassName<Args>::ClassName(...)
	// parse_type_specifier already consumed "ClassName" as a type, so next is '<'
	Token class_name_token;
	std::string_view class_name;
	std::string qualified_class_name_storage;

	if (peek().is_identifier()) {
		// Normal case: return_type ClassName<Args>::FunctionName(...)
		class_name_token = peek_info();
		class_name = class_name_token.value();
		qualified_class_name_storage.append(class_name);
		advance();
	} else if (peek() == "<"_tok && return_type_node.is<TypeSpecifierNode>()) {
		// Constructor pattern: ClassName<Args>::ClassName(...)
		// parse_type_specifier consumed "ClassName" as return type, but it's really the class name
		class_name_token = return_type_node.as<TypeSpecifierNode>().token();
		class_name = class_name_token.value();
		qualified_class_name_storage.append(class_name);
	} else if (peek() == "::"_tok && return_type_node.is<TypeSpecifierNode>()) {
		// Namespace-qualified constructor pattern: ns::ClassName<Args>::ClassName(...)
		// parse_type_specifier consumed the full "ns::ClassName<Args>" as a type
		// The :: that follows leads to the member function/constructor name
		class_name_token = return_type_node.as<TypeSpecifierNode>().token();
		class_name = class_name_token.value();
		qualified_class_name_storage.append(class_name);
	} else {
		restore_token_position(saved_pos);
		return std::nullopt;
	}

	// Check for template arguments after class name: ClassName<T>, etc.
	// This is optional - only present for template classes
	// Uses skip_template_arguments() which correctly handles '>>' tokens
	// for nested templates like hash<vector<bool, _Alloc>>
	bool class_head_had_template_args = false;
	if (peek() == "<"_tok) {
		class_head_had_template_args = true;
		skip_template_arguments();
	}

	// Check for '::'
	if (peek() != "::"_tok) {
		restore_token_position(saved_pos);
		return std::nullopt;
	}
	advance();  // consume '::'

	// The first nested-name-specifier segment may carry a dependent member class
	// template introduced by the `template` disambiguator:
	//   Outer<T>::template Inner<U>::data
	if (peek() == "template"_tok) {
		advance();
	}

	// This IS an out-of-line template member function definition!
	// Discard the saved position - we're committed to parsing this
	discard_saved_token(saved_pos);

	auto parseOperatorMemberName = [&]() -> std::optional<Token> {
		if (peek() != "operator"_tok) {
			return std::nullopt;
		}

		Token op_token = peek_info();
		advance(); // consume 'operator'
		StringBuilder op_builder;
		op_builder.append("operator"sv);

		if (peek() == "("_tok) {
			auto next_saved = save_token_position();
			advance(); // consume '('
			if (peek() == ")"_tok) {
				advance(); // consume ')'
				discard_saved_token(next_saved);
				op_builder.append("()"sv);
			} else {
				restore_token_position(next_saved);
			}
		} else if (peek() == "["_tok) {
			auto bracket_saved = save_token_position();
			advance(); // consume '['
			if (peek() == "]"_tok) {
				advance(); // consume ']'
				discard_saved_token(bracket_saved);
				op_builder.append("[]"sv);
			} else {
				restore_token_position(bracket_saved);
			}
		} else {
			while (!peek().is_eof() && peek() != "("_tok) {
				if (peek() == "{"_tok || peek() == ";"_tok) {
					break;
				}
				op_builder.append(peek_info().value());
				advance();
			}
		}

		return Token(
			Token::Type::Identifier,
			op_builder.commit(),
			op_token.line(),
			op_token.column(),
			op_token.file_index());
	};

	// Parse function name (or constructor/destructor/operator name)
	Token function_name_token;
	std::vector<TemplateTypeArg> function_template_args;
	if (!peek().is_identifier()) {
		if (auto operator_name = parseOperatorMemberName(); operator_name.has_value()) {
			function_name_token = *operator_name;
		} else {

			// Check for destructor: ~ClassName
			if (peek_info().value() == "~") {
				advance(); // consume '~'
				if (peek().is_identifier()) {
					// Destructor - skip the name and body
					advance(); // consume destructor name
					// Skip the parameter list and body
					if (peek() == "("_tok) {
						skip_balanced_parens();
					}
					FlashCpp::MemberQualifiers dtor_quals;
					skip_function_trailing_specifiers(dtor_quals);
					if (peek() == "{"_tok) {
						skip_balanced_braces();
					} else if (peek() == ";"_tok) {
						advance();
					}
					return true;
				}
			}
			return std::nullopt;	 // Error - expected function name
		}
	} else {
		function_name_token = peek_info();
		advance();

		// Check for template arguments after function name: handle<SmallStruct>
		// We need to parse these to register the specialization correctly
		if (peek() == "<"_tok) {
			auto template_args_opt = parse_explicit_template_arguments();
			if (template_args_opt.has_value()) {
				function_template_args = template_args_opt->toVector();
			} else {
				// If we can't parse template arguments, just skip them
				advance();  // consume '<'
				int angle_bracket_depth = 1;
				while (angle_bracket_depth > 0 && !peek().is_eof()) {
					if (peek() == "<"_tok) {
						angle_bracket_depth++;
					} else if (peek() == ">"_tok) {
						angle_bracket_depth--;
					}
					advance();
				}
			}
		}
	}

	// Handle nested class template member: ClassName::NestedTemplate<Args>::FunctionName
	// When we have ClassName::NestType<Args>:: followed by more identifiers,
	// the actual function name is further down. Keep consuming qualified parts.
	// Note: saved_pos was already discarded above - we are committed to this parsing path,
	// so we must not return std::nullopt from within this loop. Instead, break out and let
	// the downstream code handle any unexpected tokens.
	while (peek() == "::"_tok) {
		advance(); // consume '::'

		// The previous function_name_token was actually a nested class name,
		// not a function name. Update class_name to track the innermost class.
		qualified_class_name_storage.append("::").append(function_name_token.value());
		class_name = function_name_token.value();

		// Handle 'template' keyword disambiguator (e.g., ::template member<Args>)
		if (peek() == "template"_tok) {
			advance(); // consume 'template'
		}

		// Handle 'operator' keyword for operator member functions
		// (e.g., ClassName::operator==, ClassName::operator(), ClassName::operator[])
		if (peek() == "operator"_tok) {
			function_name_token = *parseOperatorMemberName();
			function_template_args.clear();
			break; // operator name consumed; next token should be '('
		}

		// Handle destructor: ~ClassName
		bool is_dtor = false;
		if (peek() == "~"_tok) {
			advance(); // consume '~'
			is_dtor = true;
		}

		// If we can't find an identifier here, break out of the loop
		// and let the downstream code handle the unexpected token
		if (!peek().is_identifier()) {
			break;
		}

		if (is_dtor) {
			// Build "~ClassName" token
			Token ident = peek_info();
			std::string_view dtor_name = StringBuilder().append("~"sv).append(ident.value()).commit();
			function_name_token = Token(Token::Type::Identifier, dtor_name,
										ident.line(), ident.column(), ident.file_index());
		} else {
			function_name_token = peek_info();
		}
		advance();
		// Reset function template args - they belonged to the nested class, not the function
		function_template_args.clear();
		// Check for template arguments on this new name
		if (peek() == "<"_tok) {
			auto template_args_opt = parse_explicit_template_arguments();
			if (template_args_opt.has_value()) {
				function_template_args = template_args_opt->toVector();
			} else {
				advance();  // consume '<'
				int angle_bracket_depth = 1;
				while (angle_bracket_depth > 0 && !peek().is_eof()) {
					if (peek() == "<"_tok)
						angle_bracket_depth++;
					else if (peek() == ">"_tok)
						angle_bracket_depth--;
					advance();
				}
			}
		}
	}

	// An out-of-line static data member may carry its own array declarator:
	//   template<class T> int S<T>::data[3];
	// The element type parsed above becomes the array's element type here.
	if (peek() == "["_tok) {
		if (!return_type_node.is<TypeSpecifierNode>()) {
			return std::nullopt;
		}
		ParseResult array_result = parseArrayDeclaratorSuffix(return_type_node.as<TypeSpecifierNode>(), nullptr, ArrayDeclaratorContext::Ordinary);
		if (array_result.is_error()) {
			return std::nullopt;
		}
	}

	std::string_view qualified_class_name = StringTable::getStringView(
		StringTable::getOrInternStringHandle(qualified_class_name_storage));
	auto build_out_of_line_static_replay_params =
		[&template_params, &inner_template_params]() {
		TemplateParameterVector replay_template_params;
		replay_template_params.reserve(
			template_params.size() + inner_template_params.size());
		replay_template_params.insert(
			replay_template_params.end(),
			template_params.begin(),
			template_params.end());
		replay_template_params.insert(
			replay_template_params.end(),
			inner_template_params.begin(),
			inner_template_params.end());
		return replay_template_params;
	};

	auto create_out_of_line_static_member_declaration = [&]() -> ASTNode {
		ASTNode declaration_node = emplace_node<DeclarationNode>(return_type_node, function_name_token);
		ASTNode var_declaration_node = emplace_node<VariableDeclarationNode>(
			declaration_node,
			std::nullopt,
			StorageClass::Static);
		VariableDeclarationNode& var_declaration_ref = var_declaration_node.as<VariableDeclarationNode>();
		var_declaration_ref.set_is_constexpr(out_of_line_decl_is_constexpr);
		var_declaration_ref.set_is_constinit(out_of_line_decl_is_constinit);
		return var_declaration_node;
	};

	// Check if this is a static member variable definition (=) or a member function (()
	if (peek() == "="_tok) {
		// This is a static member variable definition: template<typename T> Type ClassName<T>::member = value;
		SaveHandle initializer_position = save_token_position();
		TemplateDefinitionLookupContext definition_lookup_context =
			buildDefinitionLookupContextFromToken(
				function_name_token,
				StringTable::getOrInternStringHandle(qualified_class_name));

		ASTNode var_declaration_node = create_out_of_line_static_member_declaration();
		VariableDeclarationNode& var_declaration_ref = var_declaration_node.as<VariableDeclarationNode>();
		DeclarationNode& declaration_ref = var_declaration_ref.declaration();

		// Parse copy-initialization so both `= expr` and `= {expr}` preserve two-phase lookup:
		// unqualified function lookup binds at definition time and overload resolution occurs at instantiation.
		ScopedDefinitionLookupContext ctx_scope(
			current_template_definition_lookup_context_,
			definition_lookup_context.is_valid()
				? &definition_lookup_context
				: current_template_definition_lookup_context_);
		ParseResult init_result = parse_copy_initialization(
			declaration_ref,
			declaration_ref.type_specifier_node());
		if (init_result.is_error()) {
			FLASH_LOG(Parser, Error,
				"Failed to parse initializer for static member variable ",
				qualified_class_name, "::", function_name_token.value(), ": ",
				init_result.error_message());
			return std::nullopt;
		}
		std::optional<ASTNode> initializer = init_result.node();
		if (!initializer.has_value()) {
			FLASH_LOG(Parser, Error,
				"Failed to materialize initializer AST for static member variable ",
				qualified_class_name, "::", function_name_token.value());
			return std::nullopt;
		}

		// Expect semicolon
		if (!consume(";"_tok)) {
			FLASH_LOG(Parser, Error, "Expected ';' after static member variable definition");
			return std::nullopt;
		}

		// Register the static member variable definition
		OutOfLineMemberVariable out_of_line_var;
		// A nested class template owner is instantiated with the inner template
		// arguments. Its own parameters bind the argument vector, while the full
		// outer+inner replay set keeps both parameter identities visible when the
		// dependent initializer is re-parsed.
		out_of_line_var.template_params = inner_template_params.empty() ? template_params : inner_template_params;
		out_of_line_var.replay_template_params = build_out_of_line_static_replay_params();
		out_of_line_var.member_name = function_name_token.handle();	// Actually the variable name
		out_of_line_var.type_node = return_type_node;				  // Actually the variable type
		out_of_line_var.declaration = var_declaration_node;
		out_of_line_var.initializer = *initializer;
		out_of_line_var.initializer_position = initializer_position;
		out_of_line_var.definition_lookup_context = definition_lookup_context;
		out_of_line_var.template_param_names = inner_template_params.empty() ? template_param_names : inner_template_param_names;

		gTemplateRegistry.registerOutOfLineMemberVariable(
			makeQualifiedClassIdentifier(qualified_class_name),
			out_of_line_var);

		FLASH_LOG(Templates, Trace, "Registered out-of-class static member variable definition: ",
				  class_name, "::", function_name_token.value());

		return true;	 // Successfully parsed out-of-line static member variable definition
	}

	// Check if this is a static member variable definition without initializer (;)
	// Pattern: template<typename T> Type ClassName<T>::member;
	if (peek() == ";"_tok) {
		advance();  // consume ';'

		// Register the static member variable definition without initializer
		// This is used for providing storage for static constexpr members declared in the class
		OutOfLineMemberVariable out_of_line_var;
		out_of_line_var.template_params = inner_template_params.empty() ? template_params : inner_template_params;
		out_of_line_var.replay_template_params = build_out_of_line_static_replay_params();
		out_of_line_var.member_name = function_name_token.handle();	// Actually the variable name
		out_of_line_var.type_node = return_type_node;				  // Actually the variable type
		out_of_line_var.declaration = create_out_of_line_static_member_declaration();
		// No initializer for this case
		out_of_line_var.template_param_names = inner_template_params.empty() ? template_param_names : inner_template_param_names;

		gTemplateRegistry.registerOutOfLineMemberVariable(
			makeQualifiedClassIdentifier(qualified_class_name),
			out_of_line_var);

		FLASH_LOG(Templates, Trace, "Registered out-of-class static member variable definition (no initializer): ",
				  class_name, "::", function_name_token.value());

		return true;	 // Successfully parsed out-of-line static member variable definition
	}

	// Parse parameter list for member function
	if (peek() != "("_tok) {
		return std::nullopt;	 // Error - expected '(' for function definition
	}

	// Create a function declaration node
	auto [func_decl_node, func_decl_ref] = emplace_node_ref<DeclarationNode>(return_type_node, function_name_token);
	auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(func_decl_ref, qualified_class_name);

	// Parse parameters using unified parameter list parsing (Phase 1)
	FlashCpp::ParsedParameterList params;
	auto param_result = parse_parameter_list(params);
	if (param_result.is_error()) {
		return std::nullopt;
	}

	// Apply parsed parameters to the function
	for (const auto& param : params.parameters) {
		func_ref.add_parameter_node(param);
	}
	func_ref.set_is_variadic(params.is_variadic);

	// Signature validation is deferred until class-template instantiation where concrete
	// template arguments are available. Parse-time checks here see dependent placeholders
	// and can produce false mismatches for valid C++20 code.

	// Preserve function trailing specifiers (cv/ref qualifiers, noexcept, etc.).
	FlashCpp::MemberQualifiers member_quals;
	skip_function_trailing_specifiers(member_quals);
	func_ref.set_is_const_member_function(member_quals.is_const());
	func_ref.set_is_volatile_member_function(member_quals.is_volatile());
	func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);

	// Handle trailing return type: auto Class<T>::method(params) -> RetType { ... }
	if (peek() == "->"_tok) {
		advance(); // consume '->'
		// Parse and discard the trailing return type
		FlashCpp::ScopedState implicit_typename_guard(parsing_implicit_typename_context_);
		parsing_implicit_typename_context_ = true;
		auto trailing_type = parse_type_specifier();
		if (trailing_type.node().has_value() && trailing_type.node()->is<TypeSpecifierNode>()) {
			TypeSpecifierNode& trailing_ts = trailing_type.node()->as<TypeSpecifierNode>();
			consume_pointer_ref_modifiers(trailing_ts);
		}
	}

	// Parse the trailing requires clause so the definition can prove constraint
	// equivalence with the in-class declaration before adopting its identity.
	// [temp.constr.decl] The template-head clause also contributes; keep their
	// conjunction so a two-head definition with both clauses can identify its
	// replay target instead of falling back to structural attachment.
	const Token trailing_requires_token = peek_info();
	const bool has_trailing_requires = peek() == "requires"_tok;
	const auto [definition_has_trailing_requires, trailing_requires_clause] = parse_trailing_requires_clause_for_identity();
	if (has_trailing_requires && !trailing_requires_clause.has_value()) {
		diagnoseMalformedRequiresClause(trailing_requires_token, {});
	}
	const bool definition_has_requires_clause = head_requires_clause.has_value() || definition_has_trailing_requires;
	const std::optional<ASTNode> requires_clause = mergeRequiresClauses(head_requires_clause, trailing_requires_clause);

	// Skip member initializer list (for constructors): ": member(args), ..."
	SaveHandle initializer_list_start{};
	bool has_initializer_list = false;
	if (peek() == ":"_tok) {
		// Save the position of ':' so the initializer list can be replayed during instantiation.
		initializer_list_start = save_token_position();
		has_initializer_list = true;
		advance(); // consume ':'
		// Skip entries: name(args), name{args}, name<T>(args), ...
		// Brace-init in the list (e.g., member{value}) must be skipped as balanced
		// pairs so we don't confuse them with the function body '{'.
		while (!peek().is_eof() && peek() != ";"_tok) {
			if (peek() == "("_tok) {
				skip_balanced_parens();
			} else if (peek() == "{"_tok) {
				// Could be brace-init (member{val}) or function body.
				// After balanced braces, if next is ',' there are more initializers;
				// otherwise we've found the function body start.
				skip_balanced_braces();
				if (peek() != ","_tok)
					break;
			} else {
				advance();
			}
		}
	}

	// Save the position of the function body for delayed parsing
	// body_start must be right before '{' - trailing specifiers and initializer lists
	// are already consumed above
	bool member_is_defaulted = false;
	bool member_is_deleted = false;
	SaveHandle body_start = save_token_position();

	// Skip the function body for now (we'll re-parse it during instantiation or first use)
	if (peek() == "{"_tok) {
		skip_balanced_braces();
	} else if (peek() == "="_tok) {
		// Handle = default; and = delete; - store on function node and out-of-line record
		advance(); // consume '='
		if (peek() == "default"_tok) {
			member_is_defaulted = true;
			advance(); // consume 'default'
		} else if (peek() == "delete"_tok) {
			member_is_deleted = true;
			func_ref.set_is_deleted(true);
			advance(); // consume 'delete'
		}
		if (peek() == ";"_tok) {
			advance(); // consume ';'
		}
	} else if (peek() == ";"_tok) {
		advance(); // consume ';' (declaration without body)
	}

	if (member_is_defaulted || member_is_deleted) {
		std::string_view class_simple_name = qualified_class_name;
		if (const size_t separator = class_simple_name.rfind("::");
			separator != std::string_view::npos) {
			class_simple_name = class_simple_name.substr(separator + 2);
		}
		// Only special member functions and comparison operators may be
		// defaulted ([dcl.fct.def.default]/1).
		if (member_is_defaulted &&
			!isDefaultableMemberFunction(func_ref, class_simple_name)) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::DefaultedFunctionNotSpecialMember,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Only special member functions and comparison operators may be defaulted",
				{});
		}
		// A deleted definition must be the first declaration
		// ([dcl.fct.def.delete]/1); the explicit-specialization form (template<>)
		// is the exception, and template_params is empty only there.
		if (member_is_deleted && !template_params.empty()) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::DeletedDefinitionNotFirstDeclaration,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Deleted definition must be the first declaration",
				{});
		}
	}

	// Check if this is a template member function specialization
	bool is_specialization = !function_template_args.empty();

	if (is_specialization) {
		// 1. Extract non-type template args (e.g., get<0> → {0}) and store on the function node
		//    so mangling can include the template argument encoding.
		{
			std::vector<int64_t> non_type_args;
			for (const auto& arg : function_template_args) {
				if (arg.is_value) {
					non_type_args.push_back(arg.value);
				}
			}
			if (!non_type_args.empty()) {
				func_ref.set_non_type_template_args(std::move(non_type_args));
			}
		}

		// 2. Build the qualified name for registry lookup (e.g., "Point::get").
		std::string_view qualified_name = StringBuilder()
											  .append(qualified_class_name)
											  .append("::")
											  .append(function_name_token.value())
											  .commit();

		// 3. Compute the proper ABI-conforming mangled name for this member function specialization,
		//    including template argument encoding (e.g., ILm0E for <0>) and const qualifier (K).
		{
			NamespaceHandle ns_handle = gSymbolTable.get_current_namespace_handle();
			StringHandle struct_name_handle = StringTable::getOrInternStringHandle(qualified_class_name);
			const DeclarationNode& decl = func_ref.decl_node();
			const TypeSpecifierNode& return_type = decl.type_specifier_node();
			std::vector<TypeSpecifierNode> param_types;
			for (const auto& param_node : func_ref.parameter_nodes()) {
				if (param_node.is<DeclarationNode>()) {
					param_types.push_back(param_node.as<DeclarationNode>().type_specifier_node());
				}
			}
			auto specialization_mangled_name = NameMangling::generateMangledNameForSpecialization(function_name_token.value(), return_type, param_types,
				function_template_args, func_ref.is_variadic(), struct_name_handle, ns_handle, member_quals.is_const(), func_ref.function_reference_qualifier());
			func_ref.set_mangled_name(specialization_mangled_name.view());
		}

		// 4. For explicit specializations on non-template classes (no outer template params),
		//    parse the body immediately and add to the AST so the IrGenerator emits a definition.
		//    When template_params is non-empty we have an outer template context that requires
		//    lazy instantiation instead.
		if (template_params.empty() && !member_is_defaulted && !member_is_deleted) {
			// Save the current parse position (after the skipped body) to restore later.
			SaveHandle after_body = save_token_position();

			// Rewind the lexer to just before '{' for immediate body parsing.
			restore_lexer_position_only(body_start);
			discard_saved_token(body_start);

			// Helper lambda: parse the body and set the definition on func_ref.
			// Returns true on success, false on parse error.
			// Called once, inside either the member-context or the plain-scope path below.
			auto parse_and_set_body = [&]() -> bool {
				auto body_result = parse_function_body();
				if (body_result.is_error()) {
					FLASH_LOG(Templates, Error,
						"Failed to parse body of member function template specialization: ",
						qualified_class_name, "::", function_name_token.value());
					return false;
				} else if (body_result.node().has_value()) {
					func_ref.set_definition(*body_result.node());
					finalize_function_signature_after_definition(func_ref);
				}
				return true;
			};

			// Parse the body with proper member function scope and implicit `this` injection.
			StringHandle class_name_handle = StringTable::getOrInternStringHandle(qualified_class_name);
			bool body_ok = false;
			if (auto struct_it = getTypesByNameMap().find(class_name_handle);
				struct_it != getTypesByNameMap().end()) {
				FlashCpp::FunctionParsingScopeGuard func_guard(
					*this, true, !func_ref.is_static(), nullptr,
					class_name_handle, struct_it->second->type_index_,
					func_ref.parameter_nodes(), &func_ref);
				body_ok = parse_and_set_body();
			} else {
				throw CompileError(std::string(StringBuilder()
					.append("member function template specialization '")
					.append(qualified_class_name)
					.append("::")
					.append(function_name_token.value())
					.append("' references an unknown or forward-declared-only class; "
							"the class must be fully defined before its member specializations")
					.commit()));
			}

			// Restore lexer to after the original body and release the saved handle.
			restore_lexer_position_only(after_body);
			discard_saved_token(after_body);

			if (!body_ok) {
				// Body parse failed: skip registration to avoid polluting later compiler phases.
				return std::nullopt;
			}

			// Expose via symbol table so normal call resolution can also find the specialization.
			gSymbolTable.insert(function_name_token.value(), func_node);

			// Add to AST so the IrGenerator visits this node and emits the function definition.
			appendUserNode(func_node);
		} else {
			// Outer template context: store body position for lazy instantiation.
			func_ref.set_template_body_position(body_start);
		}

		gTemplateRegistry.registerSpecialization(
			QualifiedIdentifier{
				gSymbolTable.get_current_namespace_handle(),
				StringTable::getOrInternStringHandle(qualified_name)},
			function_template_args, func_node);

		FLASH_LOG(Templates, Trace, "Registered template member function specialization: ",
				  qualified_name, " with ", function_template_args.size(), " template args");
	} else {
		// Regular out-of-line member function for a template class
		OutOfLineMemberFunction out_of_line_member;
		out_of_line_member.pattern_owner_struct_node =
			resolvePatternOwner(qualified_class_name);
		out_of_line_member.template_params = template_params;
		out_of_line_member.function_node = func_node;
		out_of_line_member.body_start = body_start;
		out_of_line_member.template_param_names = template_param_names;
		out_of_line_member.inner_template_params = inner_template_params;
		out_of_line_member.inner_template_param_names = inner_template_param_names;
		out_of_line_member.requires_clause = requires_clause;
		setOutOfLineMemberFunctionFlag(
			out_of_line_member.flags,
			OutOfLineMemberFunctionFlags::HasInitializerList,
			has_initializer_list);
		setOutOfLineMemberFunctionFlag(
			out_of_line_member.flags,
			OutOfLineMemberFunctionFlags::IsDefaulted,
			member_is_defaulted);
		out_of_line_member.initializer_list_start = initializer_list_start;
		out_of_line_member.definition_lookup_context =
			buildDefinitionLookupContextFromToken(
				function_name_token,
				StringTable::getOrInternStringHandle(qualified_class_name));

		// Adopt the matching in-class member template declaration's identity and
		// stamp this node's own type-parameter references positionally with it.
		// Non-template members and unresolved declarations keep the existing
		// first-use behaviour. A plain (non-template) class owns its member
		// templates through its published class EntityId, so the declaration is
		// reached through the type registry's declaration instead of a pattern
		// owner. A class-head template-id always belongs to the template path.
		const TemplateFunctionDeclarationNode* declaration = nullptr;
		StructDeclarationNode* plain_owner = nullptr;
		if (!inner_template_params.empty()) {
			declaration = resolveOutOfLineMemberTemplateDeclaration(
				out_of_line_member.pattern_owner_struct_node, function_name_token.handle(), out_of_line_member.inner_template_params, func_ref,
				definition_has_requires_clause, out_of_line_member.requires_clause, SignatureTypeMatchMode::AllowStructuralFallback);
		} else if (!class_head_had_template_args) {
			plain_owner = resolvePlainClassOwner(qualified_class_name);
			TemplateParameterVector plain_function_params = template_params;
			declaration = resolveOutOfLineMemberTemplateDeclaration(
				plain_owner, function_name_token.handle(), plain_function_params, func_ref,
				definition_has_requires_clause, out_of_line_member.requires_clause, SignatureTypeMatchMode::AllowStructuralFallback);
		}
		if (declaration != nullptr) {
			out_of_line_member.template_decl_id = declaration->template_decl_id();
			if (plain_owner != nullptr) {
				// A plain class has no instantiation step that replays out-of-line
				// definitions, so attach the delayed body directly to the matched
				// in-class declaration and keep the definition's parameter names.
				for (StructMemberFunctionDecl& member : plain_owner->member_functions()) {
					auto* template_decl = member.function_declaration.get_if<TemplateFunctionDeclarationNode>();
					if (template_decl == nullptr || template_decl != declaration) {
						continue;
					}
					FunctionDeclarationNode& declaration_function = template_decl->function_decl_node();
					if (!declaration_function.has_template_body_position() && !declaration_function.is_materialized()) {
						declaration_function.set_template_body_position(out_of_line_member.body_start);
						declaration_function.set_definition_lookup_context(out_of_line_member.definition_lookup_context);
						copyDefinitionParameterIdentifiers(declaration_function.parameter_nodes(), func_ref.parameter_nodes());
					}
					break;
				}
				auto& body_parameters = out_of_line_member_template_body_parameters_[body_start];
				body_parameters.function_parameters.assign(template_params.begin(), template_params.end());
			}
		}

		gTemplateRegistry.registerOutOfLineMember(
			makeQualifiedClassIdentifier(qualified_class_name),
			out_of_line_member);

		if (!inner_template_params.empty()) {
			FLASH_LOG(Templates, Trace, "Registered nested template out-of-line member: ",
					  class_name, "::", function_name_token.value(),
					  " (outer params: ", template_params.size(),
					  ", inner params: ", inner_template_params.size(), ")");
		}
	}

	return true;	 // Successfully parsed out-of-line definition
}

// Parse a template function body with concrete type bindings
// This is called during code generation to instantiate member function templates
std::optional<ASTNode> Parser::parseTemplateBody(
	SaveHandle body_pos,
	std::span<const std::string_view> template_param_names,
	std::span<const TypeCategory> concrete_types,
	StringHandle struct_name,
	TypeIndex struct_type_index) {
	// Save current parser state using save_token_position so we can restore properly
	SaveHandle saved_cursor = save_token_position();

	// Bind template parameters to concrete types using RAII scope guard (Phase 6)
	FlashCpp::TemplateParameterScope template_scope;
	for (size_t i = 0; i < template_param_names.size() && i < concrete_types.size(); ++i) {
		TypeCategory concrete_cat = concrete_types[i];
		auto param_name = StringTable::getOrInternStringHandle(template_param_names[i]);

		// Add a TypeInfo for this concrete type with the template parameter name
		auto& type_info = add_instantiated_type(
			param_name,
			concrete_cat,
			0 // Placeholder size
		);

		// Register in global type lookup (already done by add_instantiated_type, but insert_or_assign)
		getTypesByNameMap()[param_name] = &type_info;
		template_scope.addParameter(&type_info);	 // RAII cleanup on all return paths
	}

	// If this is a member function, set up member function context
	bool setup_member_context = struct_name.isValid() && struct_type_index.is_valid();
	ASTNode this_decl_node;	// Need to keep this alive for the duration of parsing
	if (setup_member_context) {
		// Find the struct in the type system
		auto struct_type_it = getTypesByNameMap().find(struct_name);
		if (struct_type_it != getTypesByNameMap().end()) {
			[[maybe_unused]] const TypeInfo* type_info = struct_type_it->second;

			// Add 'this' pointer to global symbol table
			// Create a token for 'this'
			Token this_token(Token::Type::Keyword, "this"sv, 0, 0, 0);

			// Create type node for 'this' (pointer to struct)
			auto this_type_node = ASTNode::emplace_node<TypeSpecifierNode>(
				struct_type_index.withCategory(TypeCategory::Struct),
				64,	// Pointer size
				this_token,
				CVQualifier::None,
				ReferenceQualifier::None);
			this_type_node.as<TypeSpecifierNode>().add_pointer_level(CVQualifier::None);

			// Create declaration for 'this'
			this_decl_node = ASTNode::emplace_node<DeclarationNode>(this_type_node, this_token);

			// Add to global symbol table
			gSymbolTable.insert("this"sv, this_decl_node);

			// Also push member function context for good measure
			// Try to find the StructDeclarationNode in the symbol table
			auto struct_symbol_opt = lookup_symbol(struct_name);
			StructDeclarationNode* struct_node_ptr = nullptr;
			if (struct_symbol_opt.has_value() && struct_symbol_opt->is<StructDeclarationNode>()) {
				struct_node_ptr = &struct_symbol_opt->as<StructDeclarationNode>();
			}

			MemberFunctionContext ctx;
			ctx.struct_name = struct_name;
			ctx.struct_type_index = TypeIndex{struct_type_index};
			ctx.struct_node = struct_node_ptr;
			ctx.local_struct_info = nullptr;	 // Not needed for template member function instantiation
			member_function_context_stack_.push_back(ctx);
		}
	}

	// Restore to template body position (this sets current_token_ to the saved token)
	restore_lexer_position_only(body_pos);

	// The current token should now be '{' (the token that was saved)
	// parse_function_body() will consume it, so don't consume it here

	// Parse the block body
	auto block_result = parse_function_body();

	// Clean up member function context if we set it up
	if (setup_member_context && !member_function_context_stack_.empty()) {
		member_function_context_stack_.pop_back();
		// Remove 'this' from global symbol table
		// Note: gSymbolTable doesn't have a remove method, but since we're about to restore
		// the parser state anyway, the symbol table will revert to its previous state
	}

	// template_scope RAII guard automatically cleans up temporary type bindings

	// Restore original parser state
	restore_lexer_position_only(saved_cursor);

	if (block_result.is_error() || !block_result.node().has_value()) {
		return std::nullopt;
	}

	return block_result.node();
}

// Substitute template parameters in an AST node with concrete types/values
// This recursively traverses the AST and replaces TemplateParameterReferenceNode instances
