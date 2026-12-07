#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "FrontendContext.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "ParserTemplateClassShared.h"
#include "TemplateConstraintSubsumption.h"
#include "TypeTraitEvaluator.h"

namespace {
// [except.spec]/7: a noexcept operand must be a constant expression. Report a
// located diagnostic rather than an unlocated CompileError so the top-level
// handler renders file/line/column and the diagnostic id.
[[noreturn]] void throwNoexceptSpecifierNotConstant(DiagnosticEngine& diagnostics, SourceLocation location) {
	throw makeStructuredCompileError(
		diagnostics,
		DiagnosticId::NoexceptSpecifierNotConstant,
		DiagnosticSeverity::Error,
		location,
		"noexcept specification is not a constant expression",
		{});
}

// Re-evaluate a retained dependent noexcept operand for a function-like node
// under a specialization's arguments. Shared by constructors and member
// functions, whose node types expose the same noexcept accessors.
template <typename Node>
void materializeInstantiatedNoexcept(Parser& parser, Node& target, const Node& pattern,
	std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args) {
	if (!pattern.has_noexcept_expression()) {
		target.set_noexcept(pattern.is_noexcept());
		return;
	}
	ASTNode substituted_expression = parser.substituteTemplateParameters(pattern.noexcept_expression()->node(), template_params, template_args);
	ConstExpr::EvaluationContext context(gSymbolTable, parser);
	context.template_args = template_args;
	for (const TemplateParameterNode& template_param : template_params) {
		context.template_param_names.push_back(template_param.name());
	}
	const ConstExpr::EvalResult evaluated = ConstExpr::Evaluator::evaluate(substituted_expression, context);
	if (!evaluated.success()) {
		// The operand still depends on this node's own template parameters or is
		// otherwise not yet evaluable; retain it for a later substitution and
		// stay conservative until then.
		target.set_noexcept(false);
		target.set_noexcept_expression(ExpressionHandle(substituted_expression));
		return;
	}
	target.set_noexcept(evaluated.as_bool());
	target.clear_noexcept_expression();
}
}  // namespace

// Phase 1: Unified parameter list parsing
// This method handles all the common parameter parsing logic:
// - Basic parameters: (int x, float y)
// - Variadic parameters: (int x, ...)
// - Default values: (int x = 0, float y = 1.0)
// - Empty parameter lists: ()
ParseResult Parser::parse_parameter_list(FlashCpp::ParsedParameterList& out_params, CallingConvention calling_convention) {
	out_params.parameters.clear();
	out_params.is_variadic = false;

	if (!consume("("_tok)) {
		return ParseResult::error("Expected '(' for parameter list", current_token_);
	}

	bool seen_default_param = false;
	while (!consume(")"_tok)) {
		// Handle C-style (void) parameter list meaning "no parameters"
		// In C/C++, f(void) is equivalent to f()
		if (out_params.parameters.empty() && peek() == "void"_tok) {
			// Check if this is exactly "(void)" - void followed by ')'
			SaveHandle void_check = save_token_position();
			advance(); // consume 'void'
			if (peek() == ")"_tok) {
				// This is (void) - empty parameter list
				discard_saved_token(void_check);
				advance(); // consume ')'
				break;
			}
			// Not (void), restore and continue with normal parameter parsing
			restore_token_position(void_check);
		}

		// Check for variadic parameter (...)
		if (peek() == "..."_tok) {
			advance(); // consume '...'
			out_params.is_variadic = true;

			// Validate calling convention for variadic functions
			// Only __cdecl and __vectorcall support variadic parameters (caller cleanup)
			if (calling_convention != CallingConvention::Default &&
				calling_convention != CallingConvention::Cdecl &&
				calling_convention != CallingConvention::Vectorcall) {
				return ParseResult::error(
					"Variadic functions must use __cdecl or __vectorcall calling convention "
					"(other conventions use callee cleanup which is incompatible with variadic arguments)",
					current_token_);
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after variadic '...'", current_token_);
			}
			break;
		}

		// Parse parameter type and name
		FlashCpp::ScopedState parameter_type_id_guard(
			parsing_parameter_declaration_type_id_);
		parsing_parameter_declaration_type_id_ = true;
		ParseResult type_and_name_result = parse_type_and_name(CVQualifier::None);
		if (type_and_name_result.is_error()) {
			return type_and_name_result;
		}

		if (auto node = type_and_name_result.node()) {
			// Apply array-to-pointer decay for function parameters
			// In C++, function parameters declared as T arr[N] are treated as T* arr
			// C++20 [dcl.fct]/5: only an array-typed parameter adjusts to a
			// pointer. A pointer-to-array declarator such as int (*p)[3] already
			// declares a pointer and must keep its type.
			if (node->is<DeclarationNode>()) {
				auto& decl = node->as<DeclarationNode>();
				const TypeSpecifierNode& orig_type = decl.type_specifier_node();
				const bool alias_array_parameter =
					!decl.is_array() && orig_type.is_array() && !orig_type.is_reference() &&
					!orig_type.has_pointee_array_declarator();
				const bool ordered_outer_array = orig_type.has_ordered_declarator() &&
					!orig_type.declarator_components().empty() &&
					(orig_type.declarator_components().front().kind == DeclaratorComponentKind::Array ||
					 orig_type.declarator_components().front().kind == DeclaratorComponentKind::UnknownBoundArray);
				if (ordered_outer_array && !orig_type.is_reference()) {
					TypeSpecifierNode param_type = orig_type.adjusted_function_parameter_type();
					ASTNode new_decl = emplace_node<DeclarationNode>(
						emplace_node<TypeSpecifierNode>(param_type),
						decl.identifier_token());
					new_decl.as<DeclarationNode>().copyMetadataFrom(decl);
					if (decl.has_default_value()) {
						new_decl.as<DeclarationNode>().set_default_value(decl.default_value());
					}
					if (decl.is_parameter_pack()) {
						new_decl.as<DeclarationNode>().set_parameter_pack(true);
					}
					out_params.parameters.push_back(new_decl);
				} else if ((decl.array_size().has_value() || alias_array_parameter) &&
					!orig_type.is_reference() &&
					!orig_type.has_pointee_array_declarator()) {
					// This is an array parameter - convert to pointer
					// Get the underlying type and add a pointer level
					TypeSpecifierNode param_type = orig_type;  // Copy needed since we modify
					std::vector<size_t> pointee_dimensions;
					bool inner_unresolved = false;
					if (alias_array_parameter) {
						const auto dimensions = orig_type.array_dimensions();
						if (dimensions.size() > 1) {
							pointee_dimensions.assign(dimensions.begin() + 1, dimensions.end());
						}
						param_type.set_array(false);
					} else {
						const auto& dimensions = decl.array_dimensions();
						const size_t first_inner_dimension = decl.is_unsized_array() ? 0 : 1;
						for (size_t i = first_inner_dimension; i < dimensions.size(); ++i) {
							const auto dimension = tryEvaluateConstantExpression(dimensions[i], ConstantEvaluationMode::Speculative);
							if (dimension.has_value() && dimension->value <= 0) {
								return error(
									DiagnosticId::FunctionTemplateArrayBoundUnresolved,
									decl.identifier_token(),
									"Function parameter array bound must be a positive constant expression");
							}
							if (!dimension.has_value()) {
								inner_unresolved = true;
								pointee_dimensions.clear();
								break;
							}
							pointee_dimensions.push_back(static_cast<size_t>(dimension->value));
						}
						if (inner_unresolved && !isTemplateParameterTrackingActive()) {
							return error(
								DiagnosticId::FunctionTemplateArrayBoundUnresolved,
								decl.identifier_token(),
								"Function parameter array bound must be a positive constant expression");
						}
					}
					param_type.add_pointer_level();
					if (!pointee_dimensions.empty()) {
						param_type.set_pointee_array_dimensions(pointee_dimensions);
						param_type.set_pointee_array_declarator(true);
						promoteDeclaratorShapeToOrdered(param_type);
					} else if (inner_unresolved) {
						param_type.set_pointee_array_declarator(true);
					}

					// Create new declaration without array size (now a pointer).
					// Dependent inner bounds stay on the declaration so instantiation
					// can substitute them; a concrete inner list is folded onto the
					// type specifier like a directly written pointer-to-array.
					ASTNode new_decl = emplace_node<DeclarationNode>(
						emplace_node<TypeSpecifierNode>(param_type),
						decl.identifier_token());

					if (inner_unresolved) {
						new_decl.as<DeclarationNode>().copyMetadataFrom(decl);
					} else {
						if (decl.has_default_value()) {
							new_decl.as<DeclarationNode>().set_default_value(decl.default_value());
						}
						if (decl.is_parameter_pack()) {
							new_decl.as<DeclarationNode>().set_parameter_pack(true);
						}
					}

					out_params.parameters.push_back(new_decl);
				} else {
					out_params.parameters.push_back(*node);
				}
			} else {
				out_params.parameters.push_back(*node);
			}
		}

		// Parse default parameter value (if present)
		// Note: '=' is an Operator token, not a Punctuator token
		if (peek() == "="_tok) {
			advance(); // consume '='
			// Check if the default value is a braced initializer for a struct parameter
			// parse_expression doesn't handle braces outside of a function body,
			// so we use parse_brace_initializer directly when the parameter type is known
			ParseResult default_value = ParseResult::error("", Token());
			if (peek() == "{"_tok && !out_params.parameters.empty()) {
				auto& last_param = out_params.parameters.back();
				if (last_param.is<DeclarationNode>()) {
					const auto& param_type = last_param.as<DeclarationNode>().type_specifier_node();
					if (is_struct_type(param_type.category())) {
						SaveHandle brace_pos = save_token_position();
						default_value = parse_brace_initializer(param_type);
						if (!default_value.is_error()) {
							discard_saved_token(brace_pos);
						} else {
							restore_token_position(brace_pos);
						}
					}
				}
			}
			// Fallback to normal expression parsing
			if (default_value.is_error()) {
				default_value = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			}
			if (default_value.is_error()) {
				return default_value;
			}
			// Store default value in parameter node
			if (default_value.node().has_value() && !out_params.parameters.empty()) {
				auto& last_param = out_params.parameters.back();
				if (last_param.is<DeclarationNode>()) {
					last_param.as<DeclarationNode>().set_default_value(*default_value.node());
				}
			}
		}

		// C++20 [dcl.fct.default]/4: If a parameter has a default argument,
		// all subsequent parameters shall also have default arguments.
		bool current_has_default = !out_params.parameters.empty() &&
								   out_params.parameters.back().is<DeclarationNode>() &&
								   out_params.parameters.back().as<DeclarationNode>().has_default_value();
		if (current_has_default) {
			seen_default_param = true;
		} else if (seen_default_param && !out_params.parameters.empty() &&
				   out_params.parameters.back().is<DeclarationNode>()) {
			const auto& param = out_params.parameters.back().as<DeclarationNode>();
			// C++20 [dcl.fct.default]/4: parameter packs are exempt from the
			// trailing-default requirement ("unless the parameter was expanded
			// from a parameter pack or is a function parameter pack").
			if (!param.is_parameter_pack()) {
				return errorf(DiagnosticId::MissingDefaultArgumentForTrailingParameter,
					param.identifier_token(),
					"Missing default argument on parameter '{}'",
					param.identifier_token().value());
			}
		}

		// Skip GCC attributes on parameters (e.g., __attribute__((__unused__)))
		skip_gcc_attributes();

		if (consume(","_tok)) {
			// After a comma, check if the next token is '...' for variadic parameters
			if (peek() == "..."_tok) {
				advance(); // consume '...'
				out_params.is_variadic = true;

				// Validate calling convention for variadic functions
				if (calling_convention != CallingConvention::Default &&
					calling_convention != CallingConvention::Cdecl &&
					calling_convention != CallingConvention::Vectorcall) {
					return ParseResult::error(
						"Variadic functions must use __cdecl or __vectorcall calling convention "
						"(other conventions use callee cleanup which is incompatible with variadic arguments)",
						current_token_);
				}

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after variadic '...'", current_token_);
				}
				break;
			}
			continue;
		} else if (consume(")"_tok)) {
			break;
		} else {
			return ParseResult::error("Expected ',' or ')' in parameter list", current_token_);
		}
	}

	return ParseResult::success();
}

// Unified function call argument parsing
// This method consolidates the 6+ places where function call arguments are parsed in the codebase.
// It handles:
// - Comma-separated argument list parsing
// - Pack expansion (...) after arguments
// - Optional argument type collection for template deduction
// - Simple pack identifier expansion (for already-expanded packs in symbol table)
FlashCpp::ParsedFunctionArguments Parser::parse_function_arguments(const FlashCpp::FunctionArgumentContext& ctx) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(FunctionArguments);
#endif
	using namespace FlashCpp;

	// Check if function call has arguments (not empty parentheses)
	if (peek().is_eof() || peek() == ")"_tok) {
		// Empty argument list - return empty result without allocating
		ParsedFunctionArguments result;
		result.success = true;
		return result;
	}

	// We have arguments, so allocate storage
	ChunkedVector<ASTNode> args;
	std::vector<TypeSpecifierNode> arg_types;
	std::span<const ASTNode> callee_params;
	if (ctx.callee_decl) {
		callee_params = ctx.callee_decl->parameter_nodes();
	} else if (!ctx.callee_name.empty()) {
		auto func_lookup = gSymbolTable.lookup(ctx.callee_name);
		if (func_lookup.has_value() && func_lookup->is<FunctionDeclarationNode>()) {
			callee_params = func_lookup->as<FunctionDeclarationNode>().parameter_nodes();
		}
	}

	while (true) {
		// Handle brace-init-list argument: func({.x=1}) -> func(ParamType{.x=1})
		// When a '{' is encountered as an argument, infer the parameter type from the function signature
		if (peek() == "{"_tok && !callee_params.empty()) {
			size_t arg_index = args.size();
			if (arg_index < callee_params.size() && callee_params[arg_index].is<DeclarationNode>()) {
				const auto& param_decl = callee_params[arg_index].as<DeclarationNode>();
				{
					const auto& param_type = param_decl.type_specifier_node();
						// Only handle struct/user-defined types
					if (is_struct_type(param_type.category())) {
							// Save position before parse_brace_initializer since it consumes '{'
						SaveHandle brace_pos = save_token_position();
						auto init_result = parse_brace_initializer(param_type);
						if (!init_result.is_error() && init_result.node()) {
							discard_saved_token(brace_pos);
							if (init_result.node()->is<InitializerListNode>()) {
									// Convert InitializerListNode to ConstructorCallNode
								auto type_node = emplace_node<TypeSpecifierNode>(param_type);
								const InitializerListNode& init_list = init_result.node()->as<InitializerListNode>();
								ChunkedVector<ASTNode> ctor_args;
								for (const auto& init : init_list.initializers()) {
									ctor_args.push_back(init);
								}
								args.push_back(emplace_node<ExpressionNode>(
									ConstructorCallNode(type_node, std::move(ctor_args), peek_info())));
							} else {
								args.push_back(*init_result.node());
							}
							if (ctx.collect_types) {
								arg_types.push_back(param_type);
							}
								// Check for comma or end
							if (peek() == ","_tok) {
								advance(); // consume ','
								continue;
							}
							break;
						} else {
								// parse_brace_initializer failed - restore token stream
							restore_token_position(brace_pos);
						}
					}
				}
			}
		}

		auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return ParsedFunctionArguments::make_error(arg_result.error_message(),
													   arg_result.error_token());
		}

		if (auto arg = arg_result.node()) {
			// Check for pack expansion (...) after the argument
			if (ctx.handle_pack_expansion && peek() == "..."_tok) {
				Token ellipsis_token = peek_info();
				advance(); // consume '...'

				// Handle simple pack expansion if enabled
				bool expanded = false;
				if (ctx.expand_simple_packs) {
					std::string_view pack_name;
					if (arg->is<IdentifierNode>()) {
						pack_name = arg->as<IdentifierNode>().name();
					} else if (arg->is<ExpressionNode>() && std::holds_alternative<IdentifierNode>(arg->as<ExpressionNode>())) {
						pack_name = std::get<IdentifierNode>(arg->as<ExpressionNode>()).name();
					}
					if (!pack_name.empty()) {
						if (std::optional<size_t> pack_size = get_pack_size(pack_name);
							pack_size.has_value()) {
							for (size_t i = 0; i < *pack_size; ++i) {
								std::string_view element_name = StringBuilder()
																	.append(pack_name)
																	.append("_")
																	.append(i)
																	.commit();

							// Use ellipsis token position for proper error reporting
								Token elem_token(Token::Type::Identifier, element_name,
												 ellipsis_token.line(), ellipsis_token.column(), ellipsis_token.file_index());
								auto elem_node = emplace_node<ExpressionNode>(IdentifierNode(elem_token));
								args.push_back(elem_node);

							// Collect type if needed
								if (ctx.collect_types) {
									std::optional<TypeSpecifierNode> elem_type = get_expression_type(elem_node);
									if (elem_type.has_value()) {
										arg_types.push_back(*elem_type);
									} else {
										arg_types.emplace_back(TypeCategory::Int, TypeQualifier::None, 32, ellipsis_token, CVQualifier::None);
									}
								}
							}
							expanded = true;
						} else {
							// Fallback for older parser flows that still materialize pack
							// elements in the symbol table without active pack metadata.
							size_t symbol_pack_size = 0;
							StringBuilder sb;
							for (size_t i = 0; i < MAX_PACK_ELEMENTS; ++i) {
								std::string_view element_name = sb
																	.append(pack_name)
																	.append("_")
																	.append(i)
																	.preview();

								if (gSymbolTable.lookup(element_name).has_value()) {
									++symbol_pack_size;
									sb.reset();
								} else {
									break;
								}
							}
							sb.reset();

							if (symbol_pack_size > 0) {
								for (size_t i = 0; i < symbol_pack_size; ++i) {
									std::string_view element_name = StringBuilder()
																		.append(pack_name)
																		.append("_")
																		.append(i)
																		.commit();

									Token elem_token(Token::Type::Identifier, element_name,
													 ellipsis_token.line(), ellipsis_token.column(), ellipsis_token.file_index());
									auto elem_node = emplace_node<ExpressionNode>(IdentifierNode(elem_token));
									args.push_back(elem_node);

									if (ctx.collect_types) {
										std::optional<TypeSpecifierNode> elem_type = get_expression_type(elem_node);
										if (elem_type.has_value()) {
											arg_types.push_back(*elem_type);
										} else {
											arg_types.emplace_back(TypeCategory::Int, TypeQualifier::None, 32, ellipsis_token, CVQualifier::None);
										}
									}
								}
								expanded = true;
							}
						}
					} // !pack_name.empty()

					if (!expanded && !pack_param_info_.empty()) {
						TemplateAstNodeVector expanded_args = expandPackExpressionArgument(*arg);
						if (!expanded_args.empty()) {
							for (const ASTNode& expanded_arg : expanded_args) {
								args.push_back(expanded_arg);
								if (ctx.collect_types) {
									std::optional<TypeSpecifierNode> expanded_arg_type =
										get_expression_type(expanded_arg);
									if (expanded_arg_type.has_value()) {
										arg_types.push_back(*expanded_arg_type);
									} else {
										arg_types.emplace_back(TypeCategory::Int, TypeQualifier::None, 32, ellipsis_token, CVQualifier::None);
									}
								}
							}
							expanded = true;
						}
					}
				}

				if (!expanded) {
					// Wrap the argument in a PackExpansionExprNode
					auto pack_expr = emplace_node<ExpressionNode>(
						PackExpansionExprNode(*arg, ellipsis_token));
					args.push_back(pack_expr);

					// For pack expansions, we can't reliably determine the type
					if (ctx.collect_types) {
						std::optional<TypeSpecifierNode> arg_type = get_expression_type(*arg);
						if (arg_type.has_value()) {
							arg_types.push_back(*arg_type);
						} else {
							arg_types.emplace_back(TypeCategory::Int, TypeQualifier::None, 32, ellipsis_token, CVQualifier::None);
						}
					}
				}

				FLASH_LOG(Parser, Debug, "Handled pack expansion for function argument");
			} else {
				args.push_back(*arg);

				// Collect argument type if requested
				if (ctx.collect_types) {
					std::optional<TypeSpecifierNode> arg_type = get_expression_type(*arg);
					if (arg_type.has_value()) {
						arg_types.push_back(*arg_type);
					} else {
						// Fallback: try to deduce from the expression
						// Use current_token_ for error location since we've just parsed the expression
						std::optional<TypeSpecifierNode> fallback_type;
						if (arg->is<ExpressionNode>()) {
							const ExpressionNode& expr = arg->as<ExpressionNode>();
							if (const auto* numeric_literal = std::get_if<NumericLiteralNode>(&expr)) {
								fallback_type = TypeSpecifierNode(
									numeric_literal->type(),
									TypeQualifier::None,
									numeric_literal->sizeInBits(),
									current_token_,
									CVQualifier::None);
							} else if (std::holds_alternative<IdentifierNode>(expr)) {
								const auto& ident = std::get<IdentifierNode>(expr);
								auto symbol = lookup_symbol(StringTable::getOrInternStringHandle(ident.name()));
								if (symbol.has_value()) {
									if (const FunctionDeclarationNode* func_decl = FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(*symbol)) {
										fallback_type = FlashCpp::ParserFunctionTypeHelpers::buildFunctionPointerTypeFromFunctionDeclaration(*func_decl);
									} else if (const DeclarationNode* decl = get_decl_from_symbol(*symbol)) {
										fallback_type = decl->type_specifier_node();
									}
								}
							}
						}
						if (fallback_type.has_value()) {
							arg_types.push_back(*fallback_type);
						} else {
arg_types.emplace_back(TypeCategory::Int, TypeQualifier::None, get_type_size_bits(TypeCategory::Int), current_token_, CVQualifier::None);
						}
					}
				}
			}
		}

		if (peek().is_eof()) {
			return ParsedFunctionArguments::make_error("Expected ',' or ')' in function call", current_token_);
		}

		if (peek() == ")"_tok) {
			break;
		}

		if (!consume(","_tok)) {
			return ParsedFunctionArguments::make_error("Expected ',' between function arguments", current_token_);
		}
	}

	if (ctx.collect_types) {
		return ParsedFunctionArguments::make_success(std::move(args), std::move(arg_types));
	}
	return ParsedFunctionArguments::make_success(std::move(args));
}

namespace {
bool hasSemaOwnedCategory(const ASTNode& node) {
	if (!node.is<ExpressionNode>()) {
		return false;
	}
	const ExpressionNode& expr = node.as<ExpressionNode>();
	if (std::holds_alternative<CallExprNode>(expr)) {
		return true;
	}
	const auto* binary = std::get_if<BinaryOperatorNode>(&expr);
	return binary != nullptr && (binary->op() == "," || tok::isAssignmentOp(binary->op()));
}

ReferenceQualifier referenceQualifierFromSemanticCategory(ValueCategory category) {
	switch (category) {
		case ValueCategory::LValue:
			return ReferenceQualifier::LValueReference;
		case ValueCategory::XValue:
			return ReferenceQualifier::RValueReference;
		case ValueCategory::PRValue:
			return ReferenceQualifier::None;
	}
	throw InternalError("Unexpected semantic value category in forwarding deduction");
}
}

// Helper to apply lvalue reference for perfect forwarding deduction
// This is used when collecting argument types for template instantiation.
// In perfect forwarding (T&&), lvalues should deduce to T& while rvalues deduce to T.
std::vector<TypeSpecifierNode> Parser::apply_lvalue_reference_deduction(
	const ChunkedVector<ASTNode>& args,
	std::span<const TypeSpecifierNode> arg_types) {
	std::vector<TypeSpecifierNode> result;
	result.reserve(arg_types.size());

	for (size_t i = 0; i < arg_types.size(); ++i) {
		TypeSpecifierNode arg_type_node = arg_types[i];
		bool is_bare_function = false;
		if (i < args.size()) {
			if (auto function_type = FlashCpp::ParserFunctionTypeHelpers::tryGetBareFunctionIdentifierType(args[i]); function_type.has_value()) {
				arg_type_node = *function_type;
				is_bare_function = true;
			}
		}

		// [temp.deduct.call]: an lvalue argument deduces T& and an xvalue or
		// prvalue deduces T. A call keeps the reference of its return type, and
		// a member of an xvalue stays an xvalue. Bare function identifiers decay
		// to pointers instead of keeping the function-lvalue category.
		if (i < args.size() && !is_bare_function) {
			// [temp.deduct.call]: sema owns assignment, comma, and call result
			// categories. Other forms keep the parser's local walk because
			// sema does not publish an authoritative category for them here.
			ReferenceQualifier category = ReferenceQualifier::None;
			if (hasSemaOwnedCategory(args[i])) {
				category = referenceQualifierFromSemanticCategory(semantic_analysis_.parserSemanticServices().getExpressionValueCategory(args[i]));
			} else {
				category = expressionValueCategoryQualifier(args[i]);
			}
			if (category != ReferenceQualifier::None) {
				attachExpressionValueCategory(arg_type_node, category);
			}
		}

		result.push_back(arg_type_node);
	}

	return result;
}

// Parse the actual operand once; dependent conditions keep structural identity
// until the constructor specialization supplies its template arguments.
bool Parser::parseExplicitSpecifier(ExprId& retained_condition) {
	const Token token = peek_info();
	retained_condition = {};
	if (!consume("explicit"_tok)) {
		throw InternalError("explicit specifier parser requires the explicit keyword");
	}
	if (!consume("("_tok)) {
		return true;
	}
	ParseResult expression = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
	if (expression.is_error() || !expression.node().has_value() || !consume(")"_tok)) {
		throw makeStructuredCompileError(diagnostics(), DiagnosticId::ExplicitSpecifierNotConstant, DiagnosticSeverity::Error,
			SourceLocation::fromToken(token), "explicit specifier requires a parenthesized constant expression", {});
	}
	const ASTNode operand = *expression.node();
	if (ParserExpressionDependency::nodeHasDeferredTemplateDependency(operand, currentTemplateParamNames())) {
		retained_condition = requireFrontendContext().dependentExpressions().intern(operand);
		return true;
	}
	const auto evaluated = tryEvaluateConstantExpression(operand, ConstantEvaluationMode::Speculative);
	if (evaluated.has_value()) {
		return evaluated->value != 0;
	}
	throw makeStructuredCompileError(diagnostics(), DiagnosticId::ExplicitSpecifierNotConstant, DiagnosticSeverity::Error,
		SourceLocation::fromToken(token), "explicit specifier is not a constant expression", {});
}

// Handles explicit(condition) syntax. Returns a bitmask of MemberLeadingSpecifiers flags.
FlashCpp::MemberLeadingSpecifiers Parser::parse_member_leading_specifiers(ExprId* retained_explicit_condition) {
	using enum FlashCpp::MemberLeadingSpecifiers;
	FlashCpp::MemberLeadingSpecifiers specs = MLS_None;
	while (true) {
		AttributeInfo attributes;
		if (tryParseDeclspecSpecifiers(attributes)) {
			continue;
		}

		auto k = peek();
		if (k == "constexpr"_tok) {
			specs |= MLS_Constexpr;
			advance();
		} else if (k == "consteval"_tok) {
			specs |= MLS_Consteval;
			advance();
		} else if (k == "inline"_tok) {
			specs |= MLS_Inline;
			advance();
		} else if (k == "explicit"_tok) {
			ExprId condition{};
			if (parseExplicitSpecifier(condition)) {
				specs |= MLS_Explicit;
			}
			if (retained_explicit_condition != nullptr) {
				*retained_explicit_condition = condition;
			}
		} else if (k == "virtual"_tok) {
			specs |= MLS_Virtual;
			advance();
		} else if (k == "["_tok && peek_info(1).value() == "[") {
			CppAttributeInfo attribute_info = consume_cpp_attribute_blocks();
			if (attribute_info.has_no_unique_address) {
				specs |= MLS_NoUniqueAddress;
			}
			if (attribute_info.has_noreturn) {
				specs |= MLS_NoReturn;
			}
			skip_gcc_attributes();
		} else {
			break;
		}
	}
	return specs;
}

// Phase 2: Unified trailing specifiers parsing
// This method handles all common trailing specifiers after function parameters:
// - CV qualifiers: const, volatile
// - Ref qualifiers: &, &&
// - noexcept specifier: noexcept, noexcept(expr)
// - Virtual specifiers: override, final
// - Special definitions: = 0 (pure virtual), = default, = delete
// - Attributes: __attribute__((...))
ParseResult Parser::parse_function_trailing_specifiers(
	FlashCpp::MemberQualifiers& out_quals,
	FlashCpp::FunctionSpecifiers& out_specs) {
	static const std::vector<ASTNode> no_params;
	return parse_function_trailing_specifiers(out_quals, out_specs, no_params);
}

ParseResult Parser::parse_function_type_qualifiers(
	FlashCpp::MemberQualifiers& out_quals,
	FlashCpp::FunctionSpecifiers& out_specs) {
	static const std::vector<ASTNode> no_params;
	return parse_function_type_qualifiers(out_quals, out_specs, no_params);
}

ParseResult Parser::parse_noexcept_specifier(FlashCpp::FunctionSpecifiers& out_specs, std::span<const ASTNode> params) {
	if (peek() == "noexcept"_tok) {
		out_specs.noexcept_keyword_location = SourceLocation::fromToken(peek_info());
		advance(); // consume 'noexcept'
		out_specs.is_noexcept = true;
		if (peek() == "("_tok) {
			advance(); // consume '('
			FlashCpp::SymbolTableScope noexcept_scope(ScopeType::Function);
			register_parameters_in_scope(params);
			ParseResult expression_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (expression_result.is_error()) {
				return expression_result;
			}
			if (!expression_result.node().has_value()) {
				throw InternalError("Parsed noexcept specification is missing its expression node");
			}
			out_specs.noexcept_expr = ExpressionHandle(*expression_result.node());
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after noexcept expression", current_token_);
			}
		}
		return ParseResult::success();
	}

	if (peek() == "throw"_tok) {
		advance(); // consume 'throw'
		if (peek() == "("_tok) {
			skip_balanced_parens(); // skip throw(...)
		}
		// throw() is equivalent to noexcept(true) ([except.spec]).
		out_specs.is_noexcept = true;
		return ParseResult::success();
	}

	return ParseResult::success();
}

ParseResult Parser::parse_function_type_qualifiers(
	FlashCpp::MemberQualifiers& out_quals,
	FlashCpp::FunctionSpecifiers& out_specs,
	std::span<const ASTNode> params) {
	out_quals = FlashCpp::MemberQualifiers{};
	out_specs = FlashCpp::FunctionSpecifiers{};

	while (!peek().is_eof()) {
		const Token token = peek_info();
		const CVQualifier cv = parse_cv_qualifiers();
		if (cv != CVQualifier::None) {
			out_quals.cv_qualifier |= cv;
			continue;
		}

		const ReferenceQualifier ref = parse_reference_qualifier();
		if (ref != ReferenceQualifier::None) {
			out_quals.ref_qualifier = ref;
			continue;
		}

		if (token.kind() == "noexcept"_tok || token.kind() == "throw"_tok) {
			ParseResult noexcept_result = parse_noexcept_specifier(out_specs, params);
			if (noexcept_result.is_error()) {
				return noexcept_result;
			}
			continue;
		}

		break;
	}

	return ParseResult::success();
}

void Parser::apply_parsed_function_type_qualifiers(
	FunctionSignature& signature,
	const FlashCpp::MemberQualifiers& qualifiers,
	const FlashCpp::FunctionSpecifiers& specifiers) {
	signature.is_const = qualifiers.is_const();
	signature.is_volatile = qualifiers.is_volatile();
	signature.function_reference_qualifier = qualifiers.ref_qualifier;
	signature.is_noexcept = specifiers.is_noexcept;
	signature.noexcept_expression = specifiers.noexcept_expr;
	signature.dependent_noexcept = ExprId{};
	if (!signature.noexcept_expression.has_value()) {
		return;
	}
	const bool dependent_noexcept_expression =
		ParserExpressionDependency::nodeHasDeferredTemplateDependency(
			signature.noexcept_expression->node(), currentTemplateParamNames());
	if (dependent_noexcept_expression) {
		signature.is_noexcept = false;
		DependentExpressionTable& exprs =
			requireFrontendContext().dependentExpressions();
		signature.dependent_noexcept =
			exprs.intern(signature.noexcept_expression->node());
		return;
	}

	const auto evaluated = tryEvaluateConstantExpression(signature.noexcept_expression->node(), ConstantEvaluationMode::Speculative);
	if (evaluated.has_value()) {
		signature.is_noexcept = evaluated->value != 0;
		signature.noexcept_expression.reset();
		signature.dependent_noexcept = ExprId{};
		return;
	}
	if (!isDependentTemplateContext()) {
		throwNoexceptSpecifierNotConstant(diagnostics(), specifiers.noexcept_keyword_location);
	}
	signature.is_noexcept = false;
	DependentExpressionTable& exprs =
		requireFrontendContext().dependentExpressions();
	signature.dependent_noexcept =
		exprs.intern(signature.noexcept_expression->node());
}

void Parser::applyParsedDestructorNoexcept(DestructorDeclarationNode& destructor, const FlashCpp::FunctionSpecifiers& specifiers) {
	if (!specifiers.is_noexcept) {
		return;
	}
	destructor.set_has_noexcept_specifier(true);
	applyParsedNoexcept(destructor, specifiers);
}

Parser::ParsedNoexceptResolution Parser::resolveParsedNoexcept(const FlashCpp::FunctionSpecifiers& specifiers) {
	ParsedNoexceptResolution resolved{};
	if (!specifiers.noexcept_expr.has_value()) {
		resolved.is_noexcept = true;  // bare noexcept
		return resolved;
	}
	const ExpressionHandle expression = *specifiers.noexcept_expr;
	const bool is_dependent = ParserExpressionDependency::nodeHasDeferredTemplateDependency(expression.node(), currentTemplateParamNames());
	if (is_dependent) {
		// A dependent operand cannot be folded until substitution; retain it for
		// re-evaluation and treat it as potentially throwing meanwhile.
		resolved.expression = expression;
		return resolved;
	}
	const auto evaluated = tryEvaluateConstantExpression(expression.node(), ConstantEvaluationMode::Speculative);
	if (evaluated.has_value()) {
		resolved.is_noexcept = evaluated->value != 0;
		return resolved;
	}
	if (isDependentTemplateContext()) {
		resolved.expression = expression;
		return resolved;
	}
	throwNoexceptSpecifierNotConstant(diagnostics(), specifiers.noexcept_keyword_location);
}

void Parser::copyInstantiatedConstructorDeclarationFlags(const ConstructorDeclarationNode& pattern, ConstructorDeclarationNode& target,
	std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args) {
	copyConstructorDeclarationFlags(pattern, target);
	if (!pattern.explicit_condition()) {
		return;
	}
	DependentExpressionTable& expressions = requireFrontendContext().dependentExpressions();
	const ASTNode substituted = substituteTemplateParameters(expressions.node(pattern.explicit_condition()), template_params, template_args);
	ConstExpr::EvaluationContext context(gSymbolTable, *this);
	context.template_args = template_args;
	for (const TemplateParameterNode& parameter : template_params) {
		context.template_param_names.push_back(parameter.name());
	}
	const ConstExpr::EvalResult evaluated = ConstExpr::Evaluator::evaluate(substituted, context);
	if (evaluated.success()) {
		target.set_explicit(evaluated.as_bool());
		target.set_explicit_condition({});
		return;
	}
	if (ParserExpressionDependency::nodeHasDeferredTemplateDependency(substituted, currentTemplateParamNames())) {
		target.set_explicit_condition(expressions.intern(substituted));
		return;
	}
	const Token token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(substituted).value_or(pattern.name_token());
	throw makeStructuredCompileError(diagnostics(), DiagnosticId::ExplicitSpecifierNotConstant, DiagnosticSeverity::Error,
		SourceLocation::fromToken(token), "explicit specifier is not a constant expression", {});
}

void Parser::materializeInstantiatedConstructorNoexcept(ConstructorDeclarationNode& target, const ConstructorDeclarationNode& pattern,
	std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args) {
	materializeInstantiatedNoexcept(*this, target, pattern, template_params, template_args);
}

void Parser::materializeInstantiatedFunctionNoexcept(FunctionDeclarationNode& target, const FunctionDeclarationNode& pattern,
	std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args) {
	materializeInstantiatedNoexcept(*this, target, pattern, template_params, template_args);
}

void Parser::materializeInstantiatedDestructorNoexcept(DestructorDeclarationNode& target, const DestructorDeclarationNode& pattern,
	std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args) {
	target.set_has_noexcept_specifier(pattern.has_noexcept_specifier());
	materializeInstantiatedNoexcept(*this, target, pattern, template_params, template_args);
}

ParseResult Parser::parse_function_trailing_specifiers(
	FlashCpp::MemberQualifiers& out_quals,
	FlashCpp::FunctionSpecifiers& out_specs,
	std::span<const ASTNode> params) {
	ParseResult qualifier_result =
		parse_function_type_qualifiers(out_quals, out_specs, params);
	if (qualifier_result.is_error()) {
		return qualifier_result;
	}

	while (!peek().is_eof()) {
		const Token& token = peek_info();

		// Parse requires clause - skip the constraint expression
		// Pattern: func() noexcept requires constraint { }
		// Also handles: requires requires { expr } (nested requires expression)
		if (token.kind() == "requires"_tok) {
			out_specs.has_trailing_requires_clause = true;
			advance(); // consume 'requires'

			// Skip the constraint expression by counting balanced brackets/parens
			// The constraint expression ends before '{', ';', '= default', '= delete', or '= 0'
			// BUT: If the constraint is a requires-expression, its body uses { } which shouldn't end the clause
			int paren_depth = 0;
			int angle_depth = 0;
			int brace_depth = 0;
			while (!peek().is_eof()) {
				auto tk = peek();

				// Special handling for 'requires' keyword inside the constraint
				// This indicates a requires-expression like: requires requires { ... }
				// The { } after a nested 'requires' is the requires-expression body, not the function body
				if (tk == "requires"_tok) {
					advance(); // consume nested 'requires'
					// Skip optional parameter list: requires(const T t) { ... }
					if (peek() == "("_tok) {
						advance(); // consume '('
						int param_paren_depth = 1;
						while (!peek().is_eof() && param_paren_depth > 0) {
							if (peek() == "("_tok)
								param_paren_depth++;
							else if (peek() == ")"_tok)
								param_paren_depth--;
							advance();
						}
					}
					// Expect the requires-expression body
					if (peek() == "{"_tok) {
						advance(); // consume '{'
						brace_depth++;
					}
					continue;
				}

				// At top level, check for end of constraint BEFORE updating depth tracking
				// This ensures we break on the function body '{' instead of consuming it
				if (paren_depth == 0 && angle_depth == 0 && brace_depth == 0) {
					// Body start or end of declaration
					if (tk == "{"_tok || tk == ";"_tok) {
						break;
					}
					// Check for = default, = delete, = 0
					if (tk == "="_tok) {
						break;
					}
				}

				// Track nested brackets (after checking for end of constraint)
				if (tk == "("_tok)
					paren_depth++;
				else if (tk == ")"_tok)
					paren_depth--;
				else if (tk == "{"_tok)
					brace_depth++;
				else if (tk == "}"_tok)
					brace_depth--;
				else
					update_angle_depth(tk, angle_depth);

				advance();
			}
			continue;
		}

		// Parse override/final
		// Note: 'override' and 'final' are contextual keywords in C++11+
		// They may be tokenized as either Keyword or Identifier depending on context
		// We accept both to be safe
		if (token.kind() == "override"_tok ||
			(token.type() == Token::Type::Identifier && token.value() == "override")) {
			out_specs.is_override = true;
			advance();
			continue;
		}
		if (token.kind() == "final"_tok ||
			(token.type() == Token::Type::Identifier && token.value() == "final")) {
			out_specs.is_final = true;
			advance();
			continue;
		}

		// Parse = 0 (pure virtual), = default, = delete
		if (token.kind() == "="_tok) {
			auto next_kind = peek(1);
			if (next_kind.is_literal()) {
				// Check for "= 0" (pure virtual) — need string check for "0"
				if (peek_info(1).value() == "0") {
					advance(); // consume '='
					advance(); // consume '0'
					out_specs.definition = FlashCpp::DefinitionSpecifier::PureVirtual;
					continue;
				}
			}
			if (next_kind == "default"_tok) {
				advance(); // consume '='
				advance(); // consume 'default'
				out_specs.definition = FlashCpp::DefinitionSpecifier::Defaulted;
				continue;
			}
			if (next_kind == "delete"_tok) {
				advance(); // consume '='
				advance(); // consume 'delete'
				out_specs.definition = FlashCpp::DefinitionSpecifier::Deleted;
				continue;
			}
			// '=' followed by something else - not a trailing specifier
			break;
		}

		// Parse __attribute__((...))
		// Note: __attribute__ is an identifier, not a keyword — string compare required
		if (token.type() == Token::Type::Identifier && token.value() == "__attribute__") {
			skip_gcc_attributes();
			continue;
		}

		// Parse GNU declaration suffix symbol renaming: __asm("symbol")
		if (skip_asm_suffix(&out_specs.asm_symbol_name)) {
			continue;
		}

		// Not a trailing specifier, stop
		break;
	}

	return ParseResult::success();
}

// Phase 4: Unified function header parsing
// This method parses the complete function header (return type, name, parameters, trailing specifiers)
// in a unified way across all function types (free functions, member functions, constructors, etc.)
ParseResult Parser::parse_function_header(
	const FlashCpp::FunctionParsingContext& ctx,
	FlashCpp::ParsedFunctionHeader& out_header) {
	// Initialize output header
	out_header = FlashCpp::ParsedFunctionHeader{};

	// Parse return type (if not constructor/destructor)
	if (ctx.kind != FlashCpp::FunctionKind::Constructor &&
		ctx.kind != FlashCpp::FunctionKind::Destructor) {
		auto type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}
		if (type_result.node().has_value() && type_result.node()->is<TypeSpecifierNode>()) {
			// Store pointer to the type node
			out_header.return_type = &type_result.node()->as<TypeSpecifierNode>();
		}
	}

	// Parse function name
	// Note: For operators, we need special handling
	if (ctx.kind == FlashCpp::FunctionKind::Operator || ctx.kind == FlashCpp::FunctionKind::Conversion) {
		// Operator parsing is complex - for now, just check for 'operator' keyword
		if (peek() == "operator"_tok) {
			out_header.name_token = peek_info();
			advance();
			// Operator symbol parsing would continue here in full implementation
		} else {
			return ParseResult::error("Expected 'operator' keyword", current_token_);
		}
	} else if (ctx.kind == FlashCpp::FunctionKind::Constructor) {
		// Constructor name must match the parent struct name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected constructor name", current_token_);
		}
		if (peek_info().value() != ctx.parent_struct_name) {
			return ParseResult::error("Constructor name must match class name", peek_info());
		}
		out_header.name_token = peek_info();
		advance();
	} else if (ctx.kind == FlashCpp::FunctionKind::Destructor) {
		// Destructor must start with '~'
		if (peek() != "~"_tok) {
			return ParseResult::error("Expected '~' for destructor", current_token_);
		}
		advance();  // consume '~'
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected destructor name", current_token_);
		}
		if (peek_info().value() != ctx.parent_struct_name) {
			return ParseResult::error("Destructor name must match class name", peek_info());
		}
		out_header.name_token = peek_info();
		advance();
	} else {
		// Regular function name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected function name", current_token_);
		}
		out_header.name_token = peek_info();
		advance();
	}

	// Parse parameter list using Phase 1 unified method
	auto params_result = parse_parameter_list(out_header.params, out_header.storage.calling_convention);
	if (params_result.is_error()) {
		return params_result;
	}

	// Parse trailing specifiers using Phase 2 unified method
	auto specs_result = parse_function_trailing_specifiers(out_header.member_quals, out_header.specifiers, out_header.params.parameters);
	if (specs_result.is_error()) {
		return specs_result;
	}

	// Validate specifiers for function kind
	if (ctx.kind == FlashCpp::FunctionKind::Free) {
		if (out_header.specifiers.is_virtual) {
			return ParseResult::error("Free functions cannot be virtual", out_header.name_token);
		}
		if (out_header.specifiers.is_override || out_header.specifiers.is_final) {
			return ParseResult::error("Free functions cannot use override/final", out_header.name_token);
		}
		if (out_header.specifiers.is_pure_virtual()) {
			return ParseResult::error("Free functions cannot be pure virtual", out_header.name_token);
		}
		// CV qualifiers don't apply to free functions
		if (out_header.member_quals.is_const() || out_header.member_quals.is_volatile()) {
			return ParseResult::error("Free functions cannot have const/volatile qualifiers", out_header.name_token);
		}
	}

	if (ctx.kind == FlashCpp::FunctionKind::StaticMember) {
		// Static member functions can't be virtual or have CV qualifiers
		if (out_header.specifiers.is_virtual) {
			return ParseResult::error("Static member functions cannot be virtual", out_header.name_token);
		}
		if (out_header.member_quals.is_const() || out_header.member_quals.is_volatile()) {
			return ParseResult::error("Static member functions cannot have const/volatile qualifiers", out_header.name_token);
		}
	}

	if (ctx.kind == FlashCpp::FunctionKind::Constructor) {
		// Constructors can't be virtual, override, final, or have return type
		if (out_header.specifiers.is_virtual) {
			return ParseResult::error("Constructors cannot be virtual", out_header.name_token);
		}
		if (out_header.specifiers.is_override || out_header.specifiers.is_final) {
			return ParseResult::error("Constructors cannot use override/final", out_header.name_token);
		}
	}

	// Parse trailing return type if present (for auto return type)
	if (peek() == "->"_tok) {
		auto trailing_result = parse_trailing_return_type_with_params(out_header.params.parameters);
		if (trailing_result.is_error()) {
			return trailing_result;
		}
		out_header.trailing_return_type = trailing_result.node();
	}

	return ParseResult::success();
}

// Helper: Parse trailing return type with parameters visible for decltype expressions.
// Expects '->' as the next token. Registers params in a temporary SymbolTableScope so that
// decltype(param_name) resolves correctly (C++11/C++20 trailing-return-type rule).
// Uses RAII (SymbolTableScope) to ensure the temporary scope is always popped, even on exceptions.
ParseResult Parser::parse_trailing_return_type_with_params(std::span<const ASTNode> params) {
	if (peek() != "->"_tok)
		return ParseResult::error("Expected '->' for trailing return type", peek_info());
	advance();  // consume '->'

	FlashCpp::SymbolTableScope param_scope(ScopeType::Function);
	register_parameters_in_scope(params);

	FlashCpp::ScopedState implicit_typename_guard(parsing_implicit_typename_context_);
	parsing_implicit_typename_context_ = true;
	auto trailing_result = parse_type_specifier();
	if (trailing_result.is_error())
		return trailing_result;

	if (trailing_result.node().has_value() && trailing_result.node()->is<TypeSpecifierNode>()) {
		TypeSpecifierNode& type_spec = trailing_result.node()->as<TypeSpecifierNode>();
		consume_type_id_abstract_declarators(type_spec);
		consume_type_id_parenthesized_declarator_followup(type_spec);
	}

	return trailing_result;
}

ParseResult Parser::parse_member_trailing_return_type(FunctionDeclarationNode& func_decl) {
	if (peek() != "->"_tok) {
		return ParseResult::success();
	}

	bool save_trailing_position = false;
	{
		const auto& current_return_type = func_decl.decl_node().type_specifier_node();
		save_trailing_position = isPlaceholderAutoType(current_return_type.type());
	}

	std::optional<SaveHandle> trailing_pos;
	if (save_trailing_position) {
		trailing_pos = save_token_position();
	}

	auto trailing_result = parse_trailing_return_type_with_params(func_decl.parameter_nodes());
	if (trailing_result.is_error()) {
		return trailing_result;
	}
	if (!trailing_result.node().has_value() || !trailing_result.node()->is<TypeSpecifierNode>()) {
		return ParseResult::error("Expected type specifier for trailing return type", current_token_);
	}

	const TypeSpecifierNode& trailing_type = trailing_result.node()->as<TypeSpecifierNode>();
	func_decl.decl_node().set_type_node(trailing_type);
	if (trailing_pos.has_value()) {
		func_decl.set_trailing_return_type_position(*trailing_pos);
	}

	return ParseResult::success();
}

// Phase 4: Create a FunctionDeclarationNode from a ParsedFunctionHeader
ParseResult Parser::create_function_from_header(
	const FlashCpp::ParsedFunctionHeader& header,
	[[maybe_unused]] const FlashCpp::FunctionParsingContext& ctx) {
	// Create the type specifier node for the return type
	ASTNode type_node;
	if (header.return_type != nullptr) {
		type_node = ASTNode::emplace_node<TypeSpecifierNode>(*header.return_type);
	} else {
		// For constructors/destructors, create a void return type
		type_node = ASTNode::emplace_node<TypeSpecifierNode>(TypeIndex{}.withCategory(TypeCategory::Void), 0, Token(), CVQualifier::None, ReferenceQualifier::None);
	}

	// Create the declaration node with type and name
	auto [decl_node, decl_ref] = emplace_node_ref<DeclarationNode>(type_node, header.name_token);

	// Create the function declaration node using the DeclarationNode reference
	auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(decl_ref);

	// Set the namespace handle for the function
	{
		NamespaceHandle ns_h = gSymbolTable.get_current_namespace_handle();
		func_ref.set_namespace_handle(ns_h);
		FLASH_LOG_FORMAT(Templates, Trace, "[build_func_decl] name='{}' ns={}",
			header.name_token.value(),
			ns_h.isValid() ? gNamespaceRegistry.getQualifiedName(ns_h) : "(global)");
	}

	// Set calling convention
	func_ref.set_calling_convention(header.storage.calling_convention);

	// Set linkage
	if (current_linkage_ != Linkage::None) {
		func_ref.set_linkage(current_linkage_);
	} else if (header.storage.linkage != Linkage::None) {
		func_ref.set_linkage(header.storage.linkage);
	} else {
		// Check if there's a forward declaration with linkage and inherit it
		// Use lookup_all to check all overloads in case there are multiple
		auto all_overloads = gSymbolTable.lookup_all(header.name_token.value());
		for (const auto& overload : all_overloads) {
			if (overload.is<FunctionDeclarationNode>()) {
				const auto& forward_decl = overload.as<FunctionDeclarationNode>();
				if (forward_decl.linkage() != Linkage::None) {
					func_ref.set_linkage(forward_decl.linkage());
					break;  // Found a forward declaration with linkage, use it
				}
			}
		}
	}

	// Add parameters
	for (const auto& param : header.params.parameters) {
		func_ref.add_parameter_node(param);
	}
	func_ref.set_is_variadic(header.params.is_variadic);

	// Set noexcept if specified
	applyParsedNoexcept(func_ref, header.specifiers);

	if (header.specifiers.asm_symbol_name.has_value()) {
		func_ref.set_mangled_name(*header.specifiers.asm_symbol_name);
	}

	// Set constexpr/consteval
	func_ref.set_is_constexpr(header.storage.is_constexpr());
	func_ref.set_is_consteval(header.storage.is_consteval());
	func_ref.set_is_inline(header.storage.is_inline);

	return func_node;
}
