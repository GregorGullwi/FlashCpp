#include "Parser.h"
#include "FrontendContext.h"
#include "TemplateEngine.h"
#include "MigrationStats.h"
#include "CallNodeHelpers.h"
#include "OverloadResolution.h"
#include "TemplateRegistry.h"
#include "ConstExprEvaluator.h"
#include "NameMangling.h"
#include "TemplateProfilingStats.h"
#include "ExpressionSubstitutor.h"
#include "ExpressionStructure.h"
#include "TypeTraitEvaluator.h"
#include "TemplateInstantiationHelper.h"
#include "LazyMemberResolver.h"
#include "RebindStaticMemberAst.h"
#include "SemanticAnalysis.h"
#include "Parser_FunctionTypeHelpers.h"
#include "TemplateEnvironment.h"
#include <atomic> // Include atomic for constrained partial specialization counter
#include <string_view> // Include string_view header
#include <unordered_set> // Include unordered_set header
#include <ranges> // Include ranges for std::ranges::find
#include <array> // Include array for std::array
#include <charconv> // Include charconv for std::from_chars
#include <cctype>
#include "StringBuilder.h"
#include "Log.h"

// Break into the debugger only on Windows
#if defined(_WIN32) || defined(_WIN64)
#ifndef NOMINMAX
#define NOMINMAX	 // Prevent Windows.h from defining min/max macros
#endif
#include <windows.h>
#define DEBUG_BREAK()          \
	if (IsDebuggerPresent()) { \
		DebugBreak();          \
	}
#else
	// On non-Windows platforms, define as a no-op (does nothing)
#define DEBUG_BREAK() ((void)0)
#endif

// Define the global symbol table (declared as extern in SymbolTable.h)
SymbolTable gSymbolTable;
ChunkedStringAllocator gChunkedStringAllocator;
// Global registries
TemplateRegistry gTemplateRegistry;
ConceptRegistry gConceptRegistry;
const std::unordered_set<std::string_view> type_keywords = {
	"int", "float", "double", "char", "bool", "void",
	"short", "long", "signed", "unsigned", "const", "volatile", "alignas",
	"auto", "wchar_t", "char8_t", "char16_t", "char32_t", "decltype",
	"__int8", "__int16", "__int32", "__int64"};

MemberSizeAndAlignment calculateMemberSizeAndAlignment(const TypeSpecifierNode& type_spec) {
	MemberSizeAndAlignment result;

	// For pointers, references, and function pointers, size and alignment are always sizeof(void*)
	if (type_spec.is_pointer() || type_spec.is_reference() || type_spec.is_function_pointer()) {
		result.size = sizeof(void*);
		result.alignment = sizeof(void*);
	} else {
		result.size = get_type_size_bits(type_spec.type()) / 8;
		result.alignment = get_type_alignment(type_spec.type(), result.size);
	}

	return result;
}

const StructTypeInfo* tryGetStructTypeInfo(TypeIndex type_index) {
	if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
		if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
			return struct_info;
		}
		if (type_info->isTypeAlias()) {
			ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_index);
			if (resolved_alias.type_index.index() != type_index.index()) {
				if (const TypeInfo* resolved_type_info = tryGetTypeInfo(resolved_alias.type_index)) {
					return resolved_type_info->getStructInfo();
				}
			}
		}
		std::string_view type_name = StringTable::getStringView(type_info->name());
		size_t sep_pos = type_name.rfind("::");
		if (sep_pos != std::string_view::npos) {
			std::string_view parent_name = type_name.substr(0, sep_pos);
			std::string_view nested_name = type_name.substr(sep_pos + 2);
			std::string_view base_template_name = extractBaseTemplateName(parent_name);
			if (!base_template_name.empty()) {
				const StructTypeInfo* resolved_struct_info = nullptr;
				for (const auto& [candidate_name, candidate_type_info] : getTypesByNameMap()) {
					if (!candidate_type_info || !candidate_type_info->getStructInfo()) {
						continue;
					}
					std::string_view candidate_view = StringTable::getStringView(candidate_name);
					size_t candidate_sep = candidate_view.rfind("::");
					if (candidate_sep == std::string_view::npos) {
						continue;
					}
					std::string_view candidate_parent = candidate_view.substr(0, candidate_sep);
					std::string_view candidate_nested = candidate_view.substr(candidate_sep + 2);
					if (candidate_nested != nested_name) {
						continue;
					}
					if (extractBaseTemplateName(candidate_parent) != base_template_name) {
						continue;
					}
					if (candidate_parent.find('$') == std::string_view::npos) {
						continue;
					}
					if (resolved_struct_info != nullptr) {
						FLASH_LOG(Types, Warning,
								  "Ambiguous nested instantiated struct lookup for alias-remapped type '",
								  type_name, "' while matching nested name '", nested_name,
								  "' under base template '", base_template_name, "'");
						return nullptr;
					}
					resolved_struct_info = candidate_type_info->getStructInfo();
				}
				if (resolved_struct_info) {
					return resolved_struct_info;
				}
			}
		}
	}
	return nullptr;
}

static TypeIndex resolveMemberLayoutTypeIndex(
	const TypeSpecifierNode& type_spec,
	TypeIndex resolved_type_index) {
	TypeIndex canonical_type_index = canonicalize_type_alias(resolved_type_index).resolvedTypeIndex();
	if (!canonical_type_index.is_valid()) {
		canonical_type_index = canonicalize_type_alias(type_spec.type_index()).resolvedTypeIndex();
	}
	if (canonical_type_index.is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(canonical_type_index)) {
			canonical_type_index = canonical_type_index.withCategory(type_info->typeEnum());
		}
	}
	return canonical_type_index;
}

static const TypeInfo* tryGetMemberLayoutTypeInfo(TypeIndex canonical_type_index) {
	if (!canonical_type_index.is_valid()) {
		return nullptr;
	}
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(canonical_type_index);
	return resolved_alias.terminal_type_info;
}

static TypeCategory getMemberLayoutTypeCategory(
	const TypeSpecifierNode& type_spec,
	TypeIndex canonical_type_index,
	const TypeInfo* type_info) {
	if (type_info != nullptr) {
		return type_info->typeEnum();
	}
	if (canonical_type_index.category() != TypeCategory::Invalid) {
		return canonical_type_index.category();
	}
	return type_spec.type();
}

size_t getResolvedTypeSizeBytes(const TypeSpecifierNode& type_spec, TypeIndex resolved_type_index) {
	const int size_bits = getTypeSpecSizeBits(type_spec);
	if (size_bits > 0) {
		return static_cast<size_t>((size_bits + 7) / 8);
	}
	const TypeIndex canonical_type_index = resolveMemberLayoutTypeIndex(type_spec, resolved_type_index);
	const TypeInfo* type_info = tryGetMemberLayoutTypeInfo(canonical_type_index);
	if (type_info != nullptr) {
		if (const StructTypeInfo* struct_info = type_info->getStructInfo();
			struct_info != nullptr && struct_info->hasCompleteObjectLayout()) {
			return toSizeT(struct_info->sizeInBytes());
		}
		if (const EnumTypeInfo* enum_info = type_info->getEnumInfo()) {
			return toSizeT(enum_info->sizeInBytes());
		}
		if (!type_info->isStruct() && !type_info->isEnum() && type_info->hasStoredSize()) {
			return toSizeT(type_info->sizeInBytes());
		}
	}
	const TypeCategory resolved_category =
		getMemberLayoutTypeCategory(type_spec, canonical_type_index, type_info);
	if (needs_type_index(resolved_category)) {
		return 0;
	}
	return static_cast<size_t>(get_type_size_bits(resolved_category) / 8);
}

MemberSizeAndAlignment calculateResolvedMemberSizeAndAlignment(
	const TypeSpecifierNode& type_spec,
	TypeIndex resolved_type_index) {
	if (type_spec.is_pointer() || type_spec.is_reference() || type_spec.is_rvalue_reference() ||
		type_spec.is_function_pointer()) {
		return MemberSizeAndAlignment{sizeof(void*), sizeof(void*)};
	}

	const TypeIndex canonical_type_index = resolveMemberLayoutTypeIndex(type_spec, resolved_type_index);
	const TypeInfo* type_info = tryGetMemberLayoutTypeInfo(canonical_type_index);
	const size_t size = getResolvedTypeSizeBytes(type_spec, canonical_type_index);
	const TypeCategory resolved_category =
		getMemberLayoutTypeCategory(type_spec, canonical_type_index, type_info);

	size_t alignment = get_type_alignment(resolved_category, size);
	if (type_info != nullptr) {
		if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
			alignment = struct_info->alignment;
		} else if (const EnumTypeInfo* enum_info = type_info->getEnumInfo()) {
			alignment = get_type_alignment(enum_info->underlying_type, size);
		}
	}

	return MemberSizeAndAlignment{size, alignment};
}

// Helper function to safely get type size from TemplateTypeArg
int getTypeSizeFromTemplateArgument(const TemplateTypeArg& arg) {
	// Check if this is a builtin type that get_type_size_bits can handle
	if (is_builtin_type(arg.category())) {
		return static_cast<size_t>(get_type_size_bits(arg.category()));
	}
	// For UserDefined and other types, use type_index for direct O(1) lookup
	if (const TypeInfo* type_info = tryGetTypeInfo(arg.type_index)) {
		if (type_info->hasStoredSize()) {
			return static_cast<size_t>(type_info->sizeInBits().value);
		}
	}
	return 0;  // Will be resolved during member access
}

// Helper to convert a std::vector of template arguments into an InlineVector so
// the existing substitution helpers can reuse the current argument list without
// re-implementing the conversion at each call site.
TemplateArgumentVector toInlineTemplateArgs(std::span<const TemplateTypeArg> template_args) {
	TemplateArgumentVector result;
	for (const auto& arg : template_args) {
		result.push_back(arg);
	}
	return result;
}

// Helper to convert TemplateTypeArg vector to TypeInfo::TemplateArgInfo vector
// This enables storing template instantiation metadata in TypeInfo for O(1) lookup
TemplateArgInfoVector convertToTemplateArgInfo(std::span<const TemplateTypeArg> template_args) {
	return toTemplateArgInfoList(template_args);
}

// Helper to check if a type name is a dependent template placeholder.
// This now relies on canonical TypeInfo metadata instead of reconstructing from strings.
// Returns: {is_dependent, base_template_name}
std::pair<bool, std::string_view> isDependentTemplatePlaceholder(std::string_view type_name) {
	// First try TypeInfo-based detection (O(1), preferred)
	auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(type_name));
	if (type_it != getTypesByNameMap().end()) {
		const TypeInfo* type_info = type_it->second;
		if (type_info->isTemplateInstantiation()) {
			return {true, StringTable::getStringView(type_info->baseTemplateName())};
		}
	}

	return {false, {}};
}

// Split a qualified namespace string ("a::b::c") into components for mangling.
std::vector<std::string_view> splitQualifiedNamespace(std::string_view qualified_namespace) {
	std::vector<std::string_view> components;
	if (qualified_namespace.empty()) {
		return components;
	}
	size_t start = 0;
	while (true) {
		size_t pos = qualified_namespace.find("::", start);
		if (pos == std::string_view::npos) {
			components.push_back(qualified_namespace.substr(start));
			break;
		}
		components.push_back(qualified_namespace.substr(start, pos - start));
		start = pos + 2;
	}
	return components;
}

// Re-parse an alias target from the current token position and capture the base
// template-id as unevaluated AST nodes for deferred alias materialization.
// - out_target_template_name receives the qualified template name on success.
//   A leading global `::` is skipped because registry lookups normalize names
//   without that prefix.
// - out_target_template_arg_nodes receives the parsed template argument AST nodes.
// - consume_dependent_member_suffix controls whether trailing dependent members
//   like `::type` are consumed after the base template-id is captured.
// Returns true only when a full template-id was captured successfully.
bool Parser::parseDeferredAliasTargetTemplateId(
	StringHandle& out_target_template_name,
	TemplateAstNodeVector& out_target_template_arg_nodes,
	TemplateVector<DeferredAliasMemberTemplateSegment, 4>& out_target_member_template_segments,
	bool consume_dependent_member_suffix) {
	out_target_template_name = StringHandle{};
	out_target_template_arg_nodes.clear();
	out_target_member_template_segments.clear();

	SaveHandle start_pos = save_token_position();
	StringBuilder target_name_builder;
	auto restore_on_failure = [&]() {
		restore_token_position(start_pos);
		discard_saved_token(start_pos);
		target_name_builder.reset();
		out_target_template_name = StringHandle{};
		out_target_template_arg_nodes.clear();
		out_target_member_template_segments.clear();
		return false;
	};

	parse_cv_qualifiers();
	skip_noop_gnu_qualifiers();
	if (peek() == "typename"_tok) {
		advance();
		parse_cv_qualifiers();
		skip_noop_gnu_qualifiers();
	}

	// Accept either `Name<...>` or `::qualified::Name<...>` spellings here.
	// A leading `::` is validated again below because it must still be followed
	// by an identifier for this to form a template-id we can capture.
	if (!(peek().is_identifier() || peek() == "::"_tok)) {
		return restore_on_failure();
	}

	if (peek() == "::"_tok) {
		advance();
	}
	if (!peek().is_identifier()) {
		return restore_on_failure();
	}

	target_name_builder.append(peek_info().value());
	advance();

	while (peek() == "::"_tok) {
		advance();
		if (peek() == "template"_tok) {
			advance();
		}
		if (!peek().is_identifier()) {
			break;
		}
		target_name_builder.append("::"sv).append(peek_info().value());
		advance();
	}

	if (peek() != "<"_tok) {
		return restore_on_failure();
	}

	out_target_template_name = StringTable::getOrInternStringHandle(target_name_builder.commit());
	auto parsed_template_args = parse_explicit_template_arguments(&out_target_template_arg_nodes);
	if (!parsed_template_args.has_value()) {
		return restore_on_failure();
	}

	if (consume_dependent_member_suffix) {
		while (peek() == "::"_tok) {
			advance();
			DeferredAliasMemberTemplateSegment segment;
			if (peek() == "template"_tok) {
				advance();
			}
			if (peek_info().type() != Token::Type::Identifier) {
				break;
			}
			StringHandle member_name = peek_info().handle();
			advance();
			segment.name = member_name;
			if (peek() == "<"_tok) {
				TemplateAstNodeVector member_arg_nodes;
				auto member_args = parse_explicit_template_arguments(&member_arg_nodes);
				if (!member_args.has_value()) {
					return restore_on_failure();
				}
				segment.has_template_arguments = true;
				segment.template_args = std::move(member_arg_nodes);
			}
			out_target_member_template_segments.push_back(std::move(segment));
		}
	}

	discard_saved_token(start_pos);
	return true;
}

// Deduce and append a best-effort argument type for function-call overload
// resolution. When arg_types_out is null, this becomes a no-op so the same
// argument-collection path can be reused for calls that do not need type data.
// Collect a concrete type for each function-call argument. Returns false when
// any argument cannot be typed well enough for normal template instantiation.
bool Parser::tryCollectFunctionCallArgTypes(
	const ChunkedVector<ASTNode>& arguments,
	std::vector<TypeSpecifierNode>& arg_types_out) {
	arg_types_out.clear();
	arg_types_out.reserve(arguments.size());
	for (const ASTNode& argument : arguments) {
		size_t previous_count = arg_types_out.size();
		appendFunctionCallArgType(argument, &arg_types_out);
		if (arg_types_out.size() == previous_count ||
			arg_types_out.back().category() == TypeCategory::Invalid) {
			return false;
		}
	}
	return true;
}

bool Parser::tryCollectPointOfInstantiationFunctionCallArgTypes(
	const ChunkedVector<ASTNode>& arguments,
	std::vector<TypeSpecifierNode>& arg_types_out) {
	arg_types_out.clear();
	arg_types_out.reserve(arguments.size());
	for (const ASTNode& argument : arguments) {
		const size_t previous_count = arg_types_out.size();
		appendFunctionCallArgType(argument, &arg_types_out);
		if (arg_types_out.size() != previous_count + 1 ||
			arg_types_out.back().category() == TypeCategory::Invalid) {
			if (!isAddressOfQualifiedIdentifierExpression(argument)) {
				arg_types_out.clear();
				return false;
			}
			if (arg_types_out.size() == previous_count) {
				arg_types_out.emplace_back(
					TypeCategory::Invalid,
					TypeQualifier::None,
					0,
					Token{},
					CVQualifier::None);
			}
		}
	}
	return true;
}

std::optional<FunctionCallDefinitionLookupRecord>
Parser::tryBuildCurrentFunctionCallDefinitionLookupRecord(
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl,
	bool ordinary_lookup_included,
	bool argument_dependent_lookup_included) {
	return tryBuildFunctionCallDefinitionLookupRecord(
		current_template_definition_lookup_context_,
		callee_token,
		arg_types,
		has_deferred_template_call_args,
		func_decl,
		ordinary_lookup_included,
		argument_dependent_lookup_included);
}

std::optional<ASTNode> Parser::tryInstantiateFunctionTemplateFromArgTypes(
	std::string_view qualified_name,
	std::string_view simple_name,
	std::span<const TypeSpecifierNode> arg_types) {
	if (arg_types.empty()) {
		return std::nullopt;
	}

	if (!qualified_name.empty()) {
		if (std::optional<ASTNode> instantiated =
				try_instantiate_template(qualified_name, arg_types);
			instantiated.has_value()) {
			return instantiated;
		}
	}
	if (!simple_name.empty() && simple_name != qualified_name) {
		if (std::optional<ASTNode> instantiated =
				try_instantiate_template(simple_name, arg_types);
			instantiated.has_value()) {
			return instantiated;
		}
	}
	return std::nullopt;
}

// Try ordinary function-template deduction from the call argument types. The
// final branch still handles old placeholder constructor-wrapper nodes that
// predate structured expression typing.
std::optional<ASTNode> Parser::tryInstantiateTemplateFromCallArguments(
	std::string_view qualified_name,
	std::string_view simple_name,
	const ChunkedVector<ASTNode>& arguments) {
	std::vector<TypeSpecifierNode> arg_types;
	if (tryCollectFunctionCallArgTypes(arguments, arg_types)) {
		if (std::optional<ASTNode> instantiated =
				tryInstantiateFunctionTemplateFromArgTypes(
					qualified_name,
					simple_name,
					arg_types);
			instantiated.has_value()) {
			return instantiated;
		}
	}

	std::vector<TemplateTypeArg> deduced_template_args =
		TemplateInstantiationHelper::deduceTemplateArgsFromCall(arguments);
	if (deduced_template_args.empty()) {
		return std::nullopt;
	}

	const std::string_view primary_name = !qualified_name.empty() ? qualified_name : simple_name;
	return TemplateInstantiationHelper::tryInstantiateTemplateFunction(
		*this,
		primary_name,
		simple_name,
		deduced_template_args);
}

void Parser::appendFunctionCallArgType(const ASTNode& arg_node, std::vector<TypeSpecifierNode>* arg_types_out) {
	if (arg_types_out == nullptr || !arg_node.is<ExpressionNode>()) {
		return;
	}

	if (std::optional<TypeSpecifierNode> expression_type = get_expression_type(arg_node)) {
		arg_types_out->push_back(*expression_type);
		return;
	}

	const auto& expr = arg_node.as<ExpressionNode>();
	TypeSpecifierNode arg_type(TypeCategory::Int, TypeQualifier::None, get_type_size_bits(TypeCategory::Int), Token(), CVQualifier::None);

	std::visit([&](const auto& inner) {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, BoolLiteralNode>) {
			arg_type = TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, get_type_size_bits(TypeCategory::Bool), Token(), CVQualifier::None);
		} else if constexpr (std::is_same_v<T, NumericLiteralNode>) {
			arg_type = TypeSpecifierNode(inner.type(), TypeQualifier::None, get_type_size_bits(inner.type()), Token(), CVQualifier::None);
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			arg_type = TypeSpecifierNode(TypeCategory::Char, TypeQualifier::None, get_type_size_bits(TypeCategory::Char), Token(), CVQualifier::None);
		} else if constexpr (std::is_same_v<T, IdentifierNode>) {
			auto id_type = lookup_symbol(StringTable::getOrInternStringHandle(inner.name()));
			if (id_type.has_value()) {
				if (const DeclarationNode* decl = get_decl_from_symbol(*id_type)) {
					if (decl->type_node().template is<TypeSpecifierNode>()) {
						arg_type = decl->type_node().template as<TypeSpecifierNode>();
						return;
					}
				}
			}
			arg_type = TypeSpecifierNode(TypeCategory::Invalid, TypeQualifier::None, 0, Token(), CVQualifier::None);
		} else if constexpr (std::is_same_v<T, StaticCastNode> ||
							 std::is_same_v<T, ConstCastNode> ||
							 std::is_same_v<T, ReinterpretCastNode> ||
							 std::is_same_v<T, DynamicCastNode>) {
			// The target type of a cast is directly available and exact.
			arg_type = inner.target_type();
		} else if constexpr (std::is_same_v<T, CallExprNode>) {
			auto should_prefer_parser_return_type_hint =
				[](const TypeSpecifierNode& current,
				   const TypeSpecifierNode& candidate) {
					if (current.type() == TypeCategory::Auto ||
						current.type() == TypeCategory::DeclTypeAuto ||
						current.type() == TypeCategory::Template) {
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
					if (current.array_dimensions().empty() &&
						!candidate.array_dimensions().empty()) {
						return true;
					}
					return false;
				};

			std::optional<TypeSpecifierNode> direct_return_type;
			if (const FunctionDeclarationNode* func_decl = inner.callee().function_declaration_or_null()) {
				const ASTNode& ret_node = func_decl->decl_node().type_node();
				if (ret_node.template is<TypeSpecifierNode>()) {
					const TypeSpecifierNode& return_type = ret_node.template as<TypeSpecifierNode>();
					if (return_type.type() != TypeCategory::Auto &&
						return_type.type() != TypeCategory::DeclTypeAuto) {
						direct_return_type = FlashCpp::ParserFunctionTypeHelpers::projectProjectablePointeeArrayReturnType(return_type);
					}
				}
			}
			if (inner.has_parser_return_type_hint()) {
				if (!direct_return_type.has_value() ||
					should_prefer_parser_return_type_hint(
						*direct_return_type,
						*inner.parser_return_type_hint())) {
					arg_type = FlashCpp::ParserFunctionTypeHelpers::projectProjectablePointeeArrayReturnType(*inner.parser_return_type_hint());
					return;
				}
			}
			if (direct_return_type.has_value()) {
				arg_type = *direct_return_type;
				return;
			}
			if (auto indirect_return_type =
					FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
						inner.callee().declaration().type_specifier_node(),
						inner.called_from());
				indirect_return_type.has_value()) {
				arg_type = *indirect_return_type;
				return;
			}
			arg_type = TypeSpecifierNode(TypeCategory::Invalid, TypeQualifier::None, 0, Token(), CVQualifier::None);
		} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
			arg_type = inner.type_node();
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			// For logical-not, deduce Bool; for arithmetic/bitwise unary ops, recurse on the
			// operand; for dereferencing or address-of, fall through to the Invalid default.
			if (inner.op() == "!") {
				arg_type = TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, get_type_size_bits(TypeCategory::Bool), Token(), CVQualifier::None);
			} else if (inner.op() != "*" && inner.op() != "&") {
				// For +, -, ~, prefix ++/--, post ++/--, the result type matches the operand.
				std::vector<TypeSpecifierNode> operand_types;
				appendFunctionCallArgType(inner.get_operand(), &operand_types);
				if (!operand_types.empty()) {
					arg_type = operand_types.front();
					return;
				}
				arg_type = TypeSpecifierNode(TypeCategory::Invalid, TypeQualifier::None, 0, Token(), CVQualifier::None);
			} else {
				arg_type = TypeSpecifierNode(TypeCategory::Invalid, TypeQualifier::None, 0, Token(), CVQualifier::None);
			}
		}
	},
			   expr);

	arg_types_out->push_back(arg_type);
}

// Helper function to find all local variable declarations in an AST node
void findLocalVariableDeclarations(const ASTNode& node, std::unordered_set<StringHandle>& var_names) {
	RebindStaticMemberAst::visitAST(node, [&var_names](const ASTNode& current) {
		if (!current.is<VariableDeclarationNode>()) {
			return;
		}

		const auto& decl = current.as<VariableDeclarationNode>().declaration();
		var_names.insert(decl.identifier_token().handle());
	});
}

// Helper function to find capture candidates and detect implicit [this] usage in lambdas
void collectLambdaCaptureCandidates(const ASTNode& node,
									std::unordered_set<StringHandle>& capture_candidates,
									bool& uses_implicit_this_capture) {
	auto collect_identifier = [&](const IdentifierNode& identifier) {
		if (identifier.name() == "this"sv || identifier.binding() == IdentifierBinding::NonStaticMember) {
			uses_implicit_this_capture = true;
			return;
		}
		if (identifier.binding() == IdentifierBinding::Local ||
			identifier.binding() == IdentifierBinding::Unresolved) {
			capture_candidates.insert(identifier.nameHandle());
		}
	};
	auto collect_call_implicit_this = [&](const CallExprNode& call) {
		if (!call.has_receiver()) {
			if (const FunctionDeclarationNode* func_decl = call.callee().function_declaration_or_null();
				func_decl && !func_decl->is_static() && !func_decl->parent_struct_name().empty()) {
				uses_implicit_this_capture = true;
			}
		}
	};
	auto visit_expression_children = [&](const ASTNode& expression) {
		ExpressionStructure::visitExpressionChildren(
			expression,
			[&](ExpressionStructure::ExpressionChildRole, const ASTNode& child) {
				collectLambdaCaptureCandidates(child, capture_candidates, uses_implicit_this_capture);
			});
	};

	if (node.is<IdentifierNode>()) {
		collect_identifier(node.as<IdentifierNode>());
		return;
	} else if (node.is<ExpressionNode>()) {
		const auto& expr = node.as<ExpressionNode>();
		if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
			collect_identifier(*identifier);
			return;
		}
		if (std::holds_alternative<LambdaExpressionNode>(expr)) {
			return; // Don't descend into nested lambdas.
		}
		if (const auto* call = std::get_if<CallExprNode>(&expr)) {
			collect_call_implicit_this(*call);
		}
		visit_expression_children(node);
		return;
	} else if (node.is<LambdaExpressionNode>()) {
		return; // Don't descend into nested lambdas.
	} else if (node.is<CallExprNode>()) {
		collect_call_implicit_this(node.as<CallExprNode>());
		visit_expression_children(node);
		return;
	} else if (ExpressionStructure::visitExpressionChildren(
					 node,
					 [&](ExpressionStructure::ExpressionChildRole, const ASTNode& child) {
						 collectLambdaCaptureCandidates(child, capture_candidates, uses_implicit_this_capture);
					 })) {
		return;
	} else if (node.is<ReturnStatementNode>()) {
		const auto& ret = node.as<ReturnStatementNode>();
		if (ret.expression().has_value()) {
			collectLambdaCaptureCandidates(*ret.expression(), capture_candidates, uses_implicit_this_capture);
		}
	} else if (node.is<BlockNode>()) {
		const auto& block = node.as<BlockNode>();
		const auto& stmts = block.get_statements();
		for (size_t i = 0; i < stmts.size(); ++i) {
			collectLambdaCaptureCandidates(stmts[i], capture_candidates, uses_implicit_this_capture);
		}
	} else if (node.is<IfStatementNode>()) {
		const auto& if_stmt = node.as<IfStatementNode>();
		collectLambdaCaptureCandidates(if_stmt.get_condition(), capture_candidates, uses_implicit_this_capture);
		collectLambdaCaptureCandidates(if_stmt.get_then_statement(), capture_candidates, uses_implicit_this_capture);
		if (if_stmt.get_else_statement().has_value()) {
			collectLambdaCaptureCandidates(*if_stmt.get_else_statement(), capture_candidates, uses_implicit_this_capture);
		}
	} else if (node.is<WhileStatementNode>()) {
		const auto& while_stmt = node.as<WhileStatementNode>();
		collectLambdaCaptureCandidates(while_stmt.get_condition(), capture_candidates, uses_implicit_this_capture);
		collectLambdaCaptureCandidates(while_stmt.get_body_statement(), capture_candidates, uses_implicit_this_capture);
	} else if (node.is<DoWhileStatementNode>()) {
		const auto& do_while = node.as<DoWhileStatementNode>();
		collectLambdaCaptureCandidates(do_while.get_body_statement(), capture_candidates, uses_implicit_this_capture);
		collectLambdaCaptureCandidates(do_while.get_condition(), capture_candidates, uses_implicit_this_capture);
	} else if (node.is<ForStatementNode>()) {
		const auto& for_stmt = node.as<ForStatementNode>();
		if (for_stmt.get_init_statement().has_value()) {
			collectLambdaCaptureCandidates(*for_stmt.get_init_statement(), capture_candidates, uses_implicit_this_capture);
		}
		if (for_stmt.get_condition().has_value()) {
			collectLambdaCaptureCandidates(*for_stmt.get_condition(), capture_candidates, uses_implicit_this_capture);
		}
		if (for_stmt.get_update_expression().has_value()) {
			collectLambdaCaptureCandidates(*for_stmt.get_update_expression(), capture_candidates, uses_implicit_this_capture);
		}
		collectLambdaCaptureCandidates(for_stmt.get_body_statement(), capture_candidates, uses_implicit_this_capture);
	} else if (node.is<MemberAccessNode>()) {
		const auto& member = node.as<MemberAccessNode>();
		collectLambdaCaptureCandidates(member.object(), capture_candidates, uses_implicit_this_capture);
	} else if (node.is<ArraySubscriptNode>()) {
		const auto& subscript = node.as<ArraySubscriptNode>();
		collectLambdaCaptureCandidates(subscript.array_expr(), capture_candidates, uses_implicit_this_capture);
		collectLambdaCaptureCandidates(subscript.index_expr(), capture_candidates, uses_implicit_this_capture);
	} else if (node.is<VariableDeclarationNode>()) {
		const auto& var_decl = node.as<VariableDeclarationNode>();
		if (var_decl.initializer().has_value()) {
			collectLambdaCaptureCandidates(*var_decl.initializer(), capture_candidates, uses_implicit_this_capture);
		}
	}
}

Parser::Parser(Lexer& lexer, CompileContext& context, SemanticAnalysis& semantic_analysis)
	: lexer_(lexer), context_(context), current_token_(lexer_.next_token()), semantic_analysis_(semantic_analysis) {
	semantic_analysis_.attachParser(*this);
	initialize_native_types();
	ast_nodes_.reserve(default_ast_tree_size_);
	if (FrontendContext* frontend = FrontendContext::active()) {
		frontend->bindParserPublicationJournal(*this);
	}
}

Parser::~Parser() {
	if (publication_journal_context_ != nullptr) {
		publication_journal_context_->unbindParserPublicationJournal(*this);
	}
}

std::size_t Parser::saveParserCursor() {
	if (active_parser_local_checkpoint_count_ != 0) {
		throw InternalError("Parser: cannot open frontend publication while a parser checkpoint is active");
	}
	const size_t handle = save_token_position();
	FrontendPublicationCheckpoint checkpoint{};
	checkpoint.token_handle = handle;
	checkpoint.member_function_context_count = member_function_context_stack_.size();
	checkpoint.struct_parsing_context_count = struct_parsing_context_stack_.size();
	checkpoint.current_function = current_function_;
	checkpoint.linkage = current_linkage_;
	checkpoint.direct_linkage_specification_declaration = direct_linkage_specification_declaration_;
	checkpoint.class_template_pack_stack_count = class_template_pack_stack_.size();
	checkpoint.lambda_capture_stack_count = lambda_capture_stack_.size();
	checkpoint.calling_convention = last_calling_convention_;
	if (!member_function_context_stack_.empty()) {
		const MemberFunctionContext& context = member_function_context_stack_.back();
		checkpoint.member_function_context_top_name = context.struct_name;
		checkpoint.member_function_context_top_type_index = context.struct_type_index;
		checkpoint.member_function_context_top_struct_node = context.struct_node;
	}
	if (!struct_parsing_context_stack_.empty()) {
		const StructParsingContext& context = struct_parsing_context_stack_.back();
		checkpoint.struct_parsing_context_top_name = context.struct_name;
		checkpoint.struct_parsing_context_top_struct_node = context.struct_node;
		checkpoint.struct_parsing_context_top_namespace = context.namespace_handle;
	}
	try {
		checkpoint.pending_explicit_template_args = pending_explicit_template_args_;
		if (!class_template_pack_stack_.empty()) {
			checkpoint.class_template_pack_stack_top = class_template_pack_stack_.back();
		}
		if (!lambda_capture_stack_.empty()) {
			checkpoint.lambda_capture_stack_top = lambda_capture_stack_.back();
		}
		checkpoint.required_default_replay_segment = next_required_default_arg_replay_segment_++;
		frontend_publication_checkpoints_.push_back(std::move(checkpoint));
	} catch (...) {
		discard_saved_token(handle);
		throw;
	}
	--active_parser_local_checkpoint_count_;
	return handle;
}

namespace {
// Replay requests outlive the transaction whose AST and type rows rollback
// truncates, so saved copies must not retain pointers into that discarded state.
void sanitizeTypeSpecifierForRequiredDefaultReplay(TypeSpecifierNode& type_spec) {
	type_spec.clear_injected_class_declaration();
	type_spec.clear_member_object_pointee();
	for (size_t index = 0; index < type_spec.specialization_arg_count(); ++index) {
		if (type_spec.specialization_arg_is_type(index)) {
			sanitizeTypeSpecifierForRequiredDefaultReplay(type_spec.specialization_arg_type(index));
		}
	}
}

TemplateParameterNode cloneTemplateParameterForRequiredDefaultReplay(const TemplateParameterNode& param) {
	TemplateParameterNode clone = [&]() {
		switch (param.kind()) {
			case TemplateParameterKind::Type:
				return TemplateParameterNode(param.nameHandle(), param.token());
			case TemplateParameterKind::NonType: {
				TypeSpecifierNode type_spec = param.type_specifier_node();
				sanitizeTypeSpecifierForRequiredDefaultReplay(type_spec);
				return TemplateParameterNode(param.nameHandle(), type_spec, param.token());
			}
			case TemplateParameterKind::Template: {
				std::vector<TemplateParameterNode> nested;
				nested.reserve(param.nested_parameters().size());
				for (const TemplateParameterNode& nested_param : param.nested_parameters()) {
					nested.push_back(cloneTemplateParameterForRequiredDefaultReplay(nested_param));
				}
				return TemplateParameterNode(param.nameHandle(), std::move(nested), param.token());
			}
		}
		return TemplateParameterNode(param.nameHandle(), param.token());
	}();
	if (param.has_concept_constraint()) {
		clone.set_concept_constraint(param.concept_constraint());
	}
	if (param.has_concept_args()) {
		const std::span<const ASTNode> concept_args = param.concept_args();
		clone.set_concept_args(std::vector<ASTNode>(concept_args.begin(), concept_args.end()));
	}
	if (param.has_default()) {
		clone.set_default_value(ASTNode{});
	}
	if (param.has_default_value_position()) {
		clone.set_default_value_position(param.default_value_position());
	}
	if (param.is_variadic()) {
		clone.set_variadic(true);
	}
	clone.set_registered_type_index(param.registered_type_index());
	return clone;
}

TemplateTypeArg cloneTemplateTypeArgForRequiredDefaultReplay(const TemplateTypeArg& arg) {
	TemplateTypeArg copy = arg;
	copy.dependent_expr.reset();
	copy.injected_class_declaration = nullptr;
	copy.class_value_binding = {};
	if (copy.has_typed_value_identity) {
		const FlashCpp::NonTypeValueIdentity* identity = copy.typedValueIdentity();
		if (identity == nullptr) {
			copy.has_typed_value_identity = false;
			copy.typed_value_identity_handle.reset();
		} else {
			FlashCpp::NonTypeValueIdentity clean = *identity;
			clean.dependent_expression.reset();
			copy.setTypedValueIdentity(clean);
		}
	}
	return copy;
}
} // namespace

size_t Parser::requiredDefaultArgReplayMark() const {
	return pending_required_default_arg_replays_.size();
}

uint64_t Parser::currentRequiredDefaultArgReplaySegment() const {
	if (frontend_publication_checkpoints_.empty()) {
		return 0;
	}
	return frontend_publication_checkpoints_.back().required_default_replay_segment;
}

void Parser::recordRequiredDefaultArgPublication(const TemplateParameterNode& param, std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args, NamespaceHandle source_namespace) {
	size_t param_index = template_params.size();
	for (size_t index = 0; index < template_params.size(); ++index) {
		if (&template_params[index] == &param) {
			param_index = index;
			break;
		}
	}
	if (param_index == template_params.size()) {
		throw InternalError("Parser: required default argument parameter is outside its template parameter list");
	}
	RequiredDefaultArgReplay replay;
	replay.param_index = param_index;
	replay.replay_segment = currentRequiredDefaultArgReplaySegment();
	replay.template_params.reserve(template_params.size());
	for (const TemplateParameterNode& template_param : template_params) {
		replay.template_params.push_back(cloneTemplateParameterForRequiredDefaultReplay(template_param));
	}
	replay.template_args.reserve(template_args.size());
	for (const TemplateTypeArg& template_arg : template_args) {
		replay.template_args.push_back(cloneTemplateTypeArgForRequiredDefaultReplay(template_arg));
	}
	replay.source_namespace = source_namespace;
	replay.candidate_owner = active_required_default_candidate_;
	pending_required_default_arg_replays_.push_back(std::move(replay));
}

void Parser::discardRequiredDefaultArgReplaysForOwner(const void* owner) {
	if (owner == nullptr) {
		return;
	}
	const uint64_t replay_segment = currentRequiredDefaultArgReplaySegment();
	if (replay_segment == 0) {
		return;
	}
	auto& replays = pending_required_default_arg_replays_;
	const size_t write_index = static_cast<size_t>(std::remove_if(replays.begin(), replays.end(),
		[owner, replay_segment](const RequiredDefaultArgReplay& replay) {
			return replay.candidate_owner == owner && replay.replay_segment == replay_segment;
		}) - replays.begin());
	replays.resize(write_index);
}

void Parser::completeRequiredDefaultArgTransaction(size_t mark, bool committed, bool allow_replay) {
	FrontendContext* context = frontendContext();
	if (mark >= pending_required_default_arg_replays_.size()) {
		return;
	}
	if (!committed) {
		for (size_t index = mark; index < pending_required_default_arg_replays_.size(); ++index) {
			pending_required_default_arg_replays_[index].needs_replay = true;
		}
	}
	if (context != nullptr && context->hasOpenPublicationTransaction()) {
		return;
	}
	if (!allow_replay) {
		return;
	}
	std::vector<RequiredDefaultArgReplay> replays;
	for (size_t index = mark; index < pending_required_default_arg_replays_.size(); ++index) {
		RequiredDefaultArgReplay& replay = pending_required_default_arg_replays_[index];
		if (replay.needs_replay) {
			replays.push_back(std::move(replay));
		}
	}
	pending_required_default_arg_replays_.resize(mark);
	for (size_t replay_index = 0; replay_index < replays.size(); ++replay_index) {
		RequiredDefaultArgReplay& replay = replays[replay_index];
		if (replay.param_index >= replay.template_params.size() || replay.template_args.size() < replay.param_index) {
			throw InternalError("Parser: required default argument replay index is out of range");
		}
		TemplateParameterVector params(std::span<const TemplateParameterNode>(replay.template_params.data(), replay.template_params.size()));
		TemplateArgumentVector args;
		args.reserve(replay.template_args.size());
		for (const TemplateTypeArg& arg : replay.template_args) {
			args.push_back(arg);
		}
		FlashCpp::ScopedState guard_force_reparse(force_reparse_required_default_arg_);
		force_reparse_required_default_arg_ = true;
		if (!tryAppendDefaultTemplateArg(params[replay.param_index], std::span<const TemplateParameterNode>(params.data(), params.size()), args,
			replay.source_namespace)) {
			throw InternalError("Parser: required default argument publication replay failed");
		}
		// Later defaults recorded their prefix arguments while earlier defaults
		// pointed at now-rolled-back types. Refresh that prefix from the replayed
		// arguments before reparsing the next default in the same owner chain.
		for (size_t other_index = replay_index + 1; other_index < replays.size(); ++other_index) {
			RequiredDefaultArgReplay& other = replays[other_index];
			if (other.candidate_owner != replay.candidate_owner || other.source_namespace != replay.source_namespace ||
				other.param_index <= replay.param_index || other.template_args.size() < replay.param_index) {
				continue;
			}
			bool prefix_matches = true;
			for (size_t prefix_index = 0; prefix_index < replay.param_index; ++prefix_index) {
				if (!(other.template_args[prefix_index] == replay.template_args[prefix_index])) {
					prefix_matches = false;
					break;
				}
			}
			if (!prefix_matches) {
				continue;
			}
			const size_t update_end = std::min(args.size(), other.template_args.size());
			for (size_t update_index = replay.param_index; update_index < update_end; ++update_index) {
				other.template_args[update_index] = args[update_index];
			}
		}
	}
}

void Parser::drainRequiredDefaultArgReplays() {
	if (draining_required_default_arg_replays_ || frontendPublicationTransactionOpen()) {
		return;
	}
	FrontendContext* context = frontendContext();
	if (context != nullptr && context->hasOpenPublicationTransaction()) {
		return;
	}
	if (pending_required_default_arg_replays_.empty()) {
		return;
	}
	FlashCpp::ScopedState guard_draining(draining_required_default_arg_replays_);
	draining_required_default_arg_replays_ = true;
	completeRequiredDefaultArgTransaction(0, false, true);
}

void Parser::validateParserPublicationCheckpoint(std::size_t handle) const {
	if (handle >= saved_tokens_.size() || !saved_tokens_[handle].has_value() || frontend_publication_checkpoints_.empty() ||
		frontend_publication_checkpoints_.back().token_handle != handle) {
		throw InternalError("Parser: publication checkpoint is not active or is out of order");
	}
	if (active_parser_local_checkpoint_count_ != 0) {
		throw InternalError("Parser: publication checkpoint closed with a parser checkpoint still active");
	}
}

void Parser::commitParserPublicationDeferredFrontRoots(std::size_t handle, bool outermost) {
	validateParserPublicationCheckpoint(handle);
	FrontendPublicationCheckpoint& checkpoint = frontend_publication_checkpoints_.back();
	if (checkpoint.deferred_front_roots.empty()) {
		return;
	}
	if (!outermost) {
		FrontendPublicationCheckpoint& parent = frontend_publication_checkpoints_[frontend_publication_checkpoints_.size() - 2];
		parent.deferred_front_roots.insert(parent.deferred_front_roots.end(), checkpoint.deferred_front_roots.begin(), checkpoint.deferred_front_roots.end());
		checkpoint.deferred_front_roots.clear();
		return;
	}
	assertTopLevelNodeTrackingSynchronized();
	for (const ASTNode& root : checkpoint.deferred_front_roots) {
		ast_nodes_.insert(ast_nodes_.begin(), root);
		ast_node_is_instantiated_.insert(ast_node_is_instantiated_.begin(), 1);
	}
	checkpoint.deferred_front_roots.clear();
}

void Parser::validateParserPublicationContexts(std::size_t handle, bool rollback) const {
	validateParserPublicationCheckpoint(handle);
	const FrontendPublicationCheckpoint& checkpoint = frontend_publication_checkpoints_.back();
	if (member_function_context_stack_.size() < checkpoint.member_function_context_count ||
		struct_parsing_context_stack_.size() < checkpoint.struct_parsing_context_count) {
		throw InternalError("Parser: context stacks moved before their publication checkpoint");
	}
	if (checkpoint.member_function_context_count != 0) {
		const MemberFunctionContext& top = member_function_context_stack_[checkpoint.member_function_context_count - 1];
		if (top.struct_name != checkpoint.member_function_context_top_name ||
			top.struct_type_index != checkpoint.member_function_context_top_type_index ||
			top.struct_node != checkpoint.member_function_context_top_struct_node) {
			throw InternalError("Parser: member function context prefix changed during publication");
		}
	}
	if (checkpoint.struct_parsing_context_count != 0) {
		const StructParsingContext& top = struct_parsing_context_stack_[checkpoint.struct_parsing_context_count - 1];
		if (top.struct_name != checkpoint.struct_parsing_context_top_name ||
			top.struct_node != checkpoint.struct_parsing_context_top_struct_node ||
			top.namespace_handle != checkpoint.struct_parsing_context_top_namespace) {
			throw InternalError("Parser: struct parsing context prefix changed during publication");
		}
	}
	if (class_template_pack_stack_.size() < checkpoint.class_template_pack_stack_count ||
		lambda_capture_stack_.size() < checkpoint.lambda_capture_stack_count) {
		throw InternalError("Parser: parser artifact stacks moved before their publication checkpoint");
	}
	if (checkpoint.class_template_pack_stack_count != 0) {
		const std::vector<ClassTemplatePackInfo>& top = class_template_pack_stack_[checkpoint.class_template_pack_stack_count - 1];
		if (top.size() != checkpoint.class_template_pack_stack_top.size()) {
			throw InternalError("Parser: class template pack prefix changed during publication");
		}
		for (size_t index = 0; index < top.size(); ++index) {
			if (top[index].pack_name != checkpoint.class_template_pack_stack_top[index].pack_name ||
				top[index].pack_size != checkpoint.class_template_pack_stack_top[index].pack_size) {
				throw InternalError("Parser: class template pack prefix changed during publication");
			}
		}
	}
	if (checkpoint.lambda_capture_stack_count != 0) {
		if (!checkpoint.lambda_capture_stack_top.has_value() ||
			lambda_capture_stack_[checkpoint.lambda_capture_stack_count - 1] != *checkpoint.lambda_capture_stack_top) {
			throw InternalError("Parser: lambda capture prefix changed during publication");
		}
	}
	if (!rollback) {
		const bool pending_args_match = pending_explicit_template_args_.has_value() ==
			checkpoint.pending_explicit_template_args.has_value() &&
			(!pending_explicit_template_args_.has_value() ||
				pending_explicit_template_args_->size() == checkpoint.pending_explicit_template_args->size());
		if (member_function_context_stack_.size() != checkpoint.member_function_context_count ||
			struct_parsing_context_stack_.size() != checkpoint.struct_parsing_context_count ||
			class_template_pack_stack_.size() != checkpoint.class_template_pack_stack_count ||
			lambda_capture_stack_.size() != checkpoint.lambda_capture_stack_count || current_function_ != checkpoint.current_function ||
			current_linkage_ != checkpoint.linkage ||
			direct_linkage_specification_declaration_ != checkpoint.direct_linkage_specification_declaration ||
			last_calling_convention_ != checkpoint.calling_convention ||
			!pending_args_match) {
			throw InternalError("Parser: parse context changed before publication commit");
		}
	}
}

void Parser::restoreParserCursor(std::size_t handle) {
	if (handle >= saved_tokens_.size() || !saved_tokens_[handle].has_value()) {
		restore_lexer_position_only(handle);
		return;
	}
	const SavedToken& saved = *saved_tokens_[handle];
	const TokenPosition position = lexer_.save_token_position();
	const bool position_matches = position.cursor_ == saved.lexer_position_.cursor_ && position.line_ == saved.lexer_position_.line_ &&
		position.column_ == saved.lexer_position_.column_ && position.current_file_index_ == saved.lexer_position_.current_file_index_;
	const auto tokenMatches = [](const Token& current, const Token& previous) {
		return current.type() == previous.type() && current.value() == previous.value() && current.handle() == previous.handle() &&
			current.line() == previous.line() && current.column() == previous.column() && current.file_index() == previous.file_index() &&
			current.kind() == previous.kind();
	};
	// A failed speculative probe can leave the lexer and token state untouched. Restoring an
	// already-matching checkpoint would count as a replay without changing any state.
	if (position_matches && tokenMatches(current_token_, saved.current_token_) && tokenMatches(injected_token_, saved.injected_token_)) {
		return;
	}
	restore_lexer_position_only(handle);
}

void Parser::validateParserPublicationRollback(std::size_t handle) const {
	validateParserPublicationContexts(handle, true);
	const SavedToken& saved = *saved_tokens_[handle];
	const size_t drained_root_count = frontend_publication_checkpoints_.back().drained_pending_roots.size();
	assertTopLevelNodeTrackingSynchronized();
	if (saved.ast_nodes_size_ > ast_nodes_.size() || saved.pending_semantic_roots_size_ > pending_semantic_roots_.size() + drained_root_count ||
		saved.ast_discarded_nodes_size_ > ast_discarded_nodes_.size()) {
		throw InternalError("Parser: root publication collections moved before their checkpoint");
	}
	for (size_t index = saved.ast_nodes_size_; index < ast_nodes_.size(); ++index) {
		if (ast_node_is_instantiated_[index] != 0) {
			const void* key = ast_nodes_[index].raw_pointer();
			if (key == nullptr || instantiated_node_keys_.find(key) == instantiated_node_keys_.end()) {
				throw InternalError("Parser: appended instantiated root is missing its publication key");
			}
		}
	}
	for (size_t index = saved.pending_semantic_roots_size_; index < pending_semantic_roots_.size(); ++index) {
		const void* key = pending_semantic_roots_[index].raw_pointer();
		if (key == nullptr || pending_semantic_root_keys_.find(key) == pending_semantic_root_keys_.end()) {
			throw InternalError("Parser: appended semantic root is missing its publication key");
		}
	}
}

void Parser::rollbackParserPublication(std::size_t handle) {
	validateParserPublicationRollback(handle);
	FrontendPublicationCheckpoint& checkpoint = frontend_publication_checkpoints_.back();
	const SavedToken& saved = *saved_tokens_[handle];
	std::vector<const void*> discarded_deferred_keys;
	discarded_deferred_keys.reserve(checkpoint.deferred_front_roots.size());
	for (const ASTNode& deferred_root : checkpoint.deferred_front_roots) {
		if (const void* key = deferred_root.raw_pointer()) {
			if (instantiated_node_keys_.erase(key) != 1) {
				throw InternalError("Parser: deferred front root publication key disappeared before rollback");
			}
			discarded_deferred_keys.push_back(key);
		}
	}
	checkpoint.deferred_front_roots.clear();
	std::vector<ASTNode> restored_drained_roots;
	restored_drained_roots.reserve(checkpoint.drained_pending_roots.size());
	for (const ASTNode& drained_root : checkpoint.drained_pending_roots) {
		const void* key = drained_root.raw_pointer();
		if (key != nullptr && std::find(discarded_deferred_keys.begin(), discarded_deferred_keys.end(), key) != discarded_deferred_keys.end()) {
			continue;
		}
		restored_drained_roots.push_back(drained_root);
	}
	pending_semantic_roots_.insert(pending_semantic_roots_.begin(), restored_drained_roots.begin(), restored_drained_roots.end());
	while (pending_semantic_roots_.size() > saved.pending_semantic_roots_size_) {
		pending_semantic_roots_.pop_back();
	}
	// A drained root may have been re-enqueued during the transaction, so rebuild
	// the dedup keys from the restored queue instead of incrementally erasing them.
	pending_semantic_root_keys_.clear();
	for (const ASTNode& root : pending_semantic_roots_) {
		if (const void* key = root.raw_pointer()) {
			pending_semantic_root_keys_.insert(key);
		}
	}
	while (ast_nodes_.size() > saved.ast_nodes_size_) {
		const size_t index = ast_nodes_.size() - 1;
		if (ast_node_is_instantiated_[index] != 0) {
			const void* key = ast_nodes_[index].raw_pointer();
			if (instantiated_node_keys_.erase(key) != 1) {
				throw InternalError("Parser: instantiated root publication key disappeared before rollback");
			}
		}
		ast_nodes_.pop_back();
		ast_node_is_instantiated_.pop_back();
	}
	ast_discarded_nodes_.resize(saved.ast_discarded_nodes_size_);
	while (member_function_context_stack_.size() > checkpoint.member_function_context_count) {
		member_function_context_stack_.pop_back();
	}
	while (struct_parsing_context_stack_.size() > checkpoint.struct_parsing_context_count) {
		struct_parsing_context_stack_.pop_back();
	}
	while (class_template_pack_stack_.size() > checkpoint.class_template_pack_stack_count) {
		class_template_pack_stack_.pop_back();
	}
	while (lambda_capture_stack_.size() > checkpoint.lambda_capture_stack_count) {
		lambda_capture_stack_.pop_back();
	}
	current_function_ = checkpoint.current_function;
	current_linkage_ = checkpoint.linkage;
	direct_linkage_specification_declaration_ = checkpoint.direct_linkage_specification_declaration;
	last_calling_convention_ = checkpoint.calling_convention;
	pending_explicit_template_args_ = std::move(checkpoint.pending_explicit_template_args);
}

void Parser::discardParserCursor(std::size_t handle) {
	validateParserPublicationCheckpoint(handle);
	discard_saved_token(handle);
	std::vector<ASTNode> drained = std::move(frontend_publication_checkpoints_.back().drained_pending_roots);
	frontend_publication_checkpoints_.pop_back();
	if (!frontend_publication_checkpoints_.empty() && !drained.empty()) {
		std::vector<ASTNode>& parent_drained = frontend_publication_checkpoints_.back().drained_pending_roots;
		parent_drained.insert(parent_drained.end(), drained.begin(), drained.end());
	}
}

bool Parser::frontendPublicationTransactionOpen() const {
	return !frontend_publication_checkpoints_.empty();
}

void Parser::requireNoOpenFrontendPublicationTransaction(std::string_view operation) const {
	if (frontendPublicationTransactionOpen()) {
		throw InternalError(std::string(StringBuilder().append("Parser: ").append(operation)
			.append(" is not supported during frontend root publication").commit()));
	}
}

void Parser::requireTopLevelRootEraseSupported(size_t index) const {
	if (!frontendPublicationTransactionOpen()) {
		return;
	}
	if (frontend_publication_checkpoints_.empty()) {
		throw InternalError("Parser: frontend transaction is missing its root checkpoint");
	}
	const size_t handle = frontend_publication_checkpoints_.back().token_handle;
	if (handle >= saved_tokens_.size() || !saved_tokens_[handle].has_value()) {
		throw InternalError("Parser: frontend root checkpoint is not active");
	}
	if (index < saved_tokens_[handle]->ast_nodes_size_) {
		throw InternalError("Parser: cannot erase a pre-existing root during frontend publication");
	}
}

void Parser::attachTemplateEngine(TemplateEngine& engine) {
	templateEngine_ = &engine;
	engine.attach(*this);
}

TemplateEngine& Parser::templateEngine() {
	if (templateEngine_ == nullptr) {
		throw InternalError("TemplateEngine not attached to Parser");
	}
	return *templateEngine_;
}

const TemplateEngine& Parser::templateEngine() const {
	if (templateEngine_ == nullptr) {
		throw InternalError("TemplateEngine not attached to Parser");
	}
	return *templateEngine_;
}

void Parser::normalizePendingSemanticRoots() {
	semantic_analysis_.parserSemanticServices().normalizePendingSemanticRoots();
}

int Parser::getStructTypeSizeBits(TypeIndex type_index) const {
	if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
		if (type_info->hasStoredSize()) {
			return type_info->sizeInBits().value;
		}
	}

	return 0;
}

Parser::ScopedTokenPosition::ScopedTokenPosition(class Parser& parser, const std::source_location location)
	: parser_(parser), saved_handle_(parser.save_token_position()), location_(location) {}

Parser::ScopedTokenPosition::~ScopedTokenPosition() {
	if (!discarded_) {
		parser_.restore_token_position(saved_handle_);
	}
}

ParseResult Parser::ScopedTokenPosition::success(ASTNode node) {
	discarded_ = true;
	parser_.discard_saved_token(saved_handle_);
	return ParseResult::success(node);
}

ParseResult Parser::ScopedTokenPosition::error(std::string_view error_message) {
	discarded_ = true;
	parser_.discard_saved_token(saved_handle_);
	return ParseResult::error(std::string(error_message),
							  parser_.peek_info());
}

ParseResult Parser::ScopedTokenPosition::propagate(ParseResult&& result) {
	// Sub-parser already handled position restoration (if needed)
	// Just discard our saved position and forward the result
	discarded_ = true;
	parser_.discard_saved_token(saved_handle_);
	return std::move(result);
}

ParseResult Parser::error(DiagnosticId id, const Token& token, std::string_view message) const {
	return ParseResult::error(
		context_.diagnostics(), lexer_, id, token, message, std::span<const DiagnosticArgument>{});
}

#if WITH_PARSER_RUNTIME_STATS
static size_t getTokenDeltaBucket(size_t delta) {
	if (delta == 0) return 0;
	if (delta == 1) return 1;
	if (delta == 2) return 2;
	if (delta <= 4) return 3;
	if (delta <= 9) return 4;
	if (delta <= 19) return 5;
	if (delta <= 49) return 6;
	return 7;
}

static size_t getLookaheadDepthBucket(size_t depth) {
	if (depth == 1) return 0;
	if (depth == 2) return 1;
	if (depth == 3) return 2;
	if (depth == 4) return 3;
	if (depth <= 9) return 4;
	return 5;
}
#endif

void Parser::setRuntimeStatsEnabled(bool enabled) {
#if WITH_PARSER_RUNTIME_STATS
	runtime_stats_enabled_ = enabled;
	if (enabled) {
		ast_nodes_baseline_ = gChunkedAnyStorage.size();
	}
#else
	(void)enabled;
#endif
}

void Parser::reserveSavedTokenStorage(size_t saved_token_capacity) {
	saved_tokens_.reserve(saved_token_capacity);
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		runtime_stats_.saved_token_capacity_peak = std::max(runtime_stats_.saved_token_capacity_peak, saved_tokens_.capacity());
		runtime_stats_.saved_token_reserved_bytes_peak = std::max(
			runtime_stats_.saved_token_reserved_bytes_peak,
			saved_tokens_.capacity() * sizeof(std::optional<SavedToken>));
	}
#endif
}

void Parser::printRuntimeStats() const {
#if WITH_PARSER_RUNTIME_STATS
	const auto& stats = runtime_stats_;
	size_t ast_nodes_allocated_total = gChunkedAnyStorage.size() - ast_nodes_baseline_;
	FLASH_LOG(General, Info, "Parser runtime stats:");
	FLASH_LOG(General, Info, "  Tokens advanced: ", stats.tokens_advanced);
	FLASH_LOG(General, Info, "  Lookahead peeks: ", stats.lookahead_peeks);
	FLASH_LOG(General, Info, "  Lookahead tokens consumed: ", stats.lookahead_tokens_consumed);
	FLASH_LOG(General, Info, "  AST node allocations (gChunkedAnyStorage slots): ", ast_nodes_allocated_total);
	FLASH_LOG(General, Info, "  Saved-token operations: save=", stats.save_count,
			  ", restore=", stats.restore_count,
			  ", restore-lexer-only=", stats.restore_lexer_only_count,
			  ", discard=", stats.discard_count,
			  ", missing=", stats.missing_restore_count);
	FLASH_LOG(General, Info, "  Saved-token storage: peak slots=", stats.saved_token_slots_peak,
			  ", peak capacity=", stats.saved_token_capacity_peak,
			  ", slot-bytes=", sizeof(std::optional<SavedToken>),
			  ", peak reserved-bytes=", stats.saved_token_reserved_bytes_peak,
			  ", capacity growths=", stats.saved_token_capacity_growths,
			  ", peak holes=", stats.saved_token_holes_peak,
			  ", peak unreleased saves=", stats.peak_active_saves,
			  ", unreleased at parse end=", stats.active_saves);
	FLASH_LOG(General, Info, "  Restore AST cleanup: scanned=", stats.restore_ast_nodes_scanned,
			  ", preserved=", stats.restore_ast_nodes_preserved,
			  ", discarded=", stats.restore_ast_nodes_discarded);
	FLASH_LOG(General, Info, "  Saved-token timing: save=", std::fixed, std::setprecision(3), stats.save_time_us / 1000.0,
			  " ms, restore=", stats.restore_time_us / 1000.0,
			  " ms, restore-lexer-only=", stats.restore_lexer_only_time_us / 1000.0,
			  " ms, discard=", stats.discard_time_us / 1000.0, " ms");
	FLASH_LOG(General, Info, "  Type-specifier-triggered template instantiations: ",
			  stats.type_specifier_triggered_template_instantiations);
	FLASH_LOG(General, Info, "  Class-template instantiation cache hits: ",
			  stats.class_template_instantiation_cache_hits);
	FLASH_LOG(General, Info, "  Expression context calls: normal=", stats.expression_context_normal_calls,
			  ", decltype=", stats.expression_context_decltype_calls,
			  ", template-arg=", stats.expression_context_template_arg_calls,
			  ", requires=", stats.expression_context_requires_clause_calls,
			  ", concept=", stats.expression_context_concept_definition_calls);
	FLASH_LOG(General, Info, "  Expression binary loop: iterations=", stats.expression_binary_loop_iterations,
			  ", operators-consumed=", stats.expression_binary_operators_consumed,
			  ", rhs-recursions=", stats.expression_rhs_recursive_calls,
			  ", ternary=", stats.expression_ternary_operators);
	FLASH_LOG(General, Info, "  Expression '<' disambiguation: checks=", stats.expression_template_disambiguation_checks,
			  ", success=", stats.expression_template_disambiguation_success,
			  ", break-after-template-args=", stats.expression_template_disambiguation_breaks);
	FLASH_LOG(General, Info, "  Unary C-style cast probes: probes=", stats.unary_c_style_cast_probes,
			  ", successes=", stats.unary_c_style_cast_successes,
			  ", backtracks=", stats.unary_c_style_cast_backtracks);
	{
		const auto& h = stats.restore_token_delta_hist;
		FLASH_LOG(General, Info, "  Restore token-delta histogram (tokens advanced between save and restore):");
		FLASH_LOG(General, Info, "    delta=0: ", h[0], "  delta=1: ", h[1], "  delta=2: ", h[2],
				  "  delta=3-4: ", h[3], "  delta=5-9: ", h[4],
				  "  delta=10-19: ", h[5], "  delta=20-49: ", h[6], "  delta=50+: ", h[7]);
	}
	{
		const auto& h = stats.lookahead_depth_hist;
		FLASH_LOG(General, Info, "  Lookahead depth histogram (peek_token(N) call distribution):");
		FLASH_LOG(General, Info, "    depth=1: ", h[0], "  depth=2: ", h[1], "  depth=3: ", h[2],
				  "  depth=4: ", h[3], "  depth=5-9: ", h[4], "  depth=10+: ", h[5]);
	}
	FLASH_LOG(General, Info, "  Parser phase breakdown (saves/restores/discards show backtrack volume):");
	double total_parse_loop_ms = 0.0;
	if (const auto& parse_loop_stat = stats.phase_stats[static_cast<size_t>(RuntimePhase::ParseLoop)];
		parse_loop_stat.inclusive_time_us > 0) {
		total_parse_loop_ms = parse_loop_stat.inclusive_time_us / 1000.0;
	}
	if (total_parse_loop_ms <= 0.0) {
		for (size_t i = 1; i < static_cast<size_t>(RuntimePhase::Count); ++i) {
			total_parse_loop_ms += stats.phase_stats[i].self_time_us / 1000.0;
		}
	}
	for (size_t i = 0; i < static_cast<size_t>(RuntimePhase::Count); ++i) {
		const auto phase = static_cast<RuntimePhase>(i);
		const auto& phase_stat = stats.phase_stats[i];
		if (phase_stat.calls == 0) {
			continue;
		}
		double inclusive_ms = phase_stat.inclusive_time_us / 1000.0;
		double self_ms = phase_stat.self_time_us / 1000.0;
		double inclusive_pct = total_parse_loop_ms > 0.0
			? (inclusive_ms * 100.0 / total_parse_loop_ms)
			: 0.0;
		double self_pct = total_parse_loop_ms > 0.0
			? (self_ms * 100.0 / total_parse_loop_ms)
			: 0.0;
		FLASH_LOG(General, Info, "    ", runtimePhaseName(phase),
				  ": calls=", phase_stat.calls,
				  ", inclusive=", std::fixed, std::setprecision(3), inclusive_ms, " ms",
				  " (", std::setprecision(2), inclusive_pct, "%)",
				  ", self=", std::setprecision(3), self_ms, " ms",
				  " (", self_pct, "%)",
				  ", saves=", phase_stat.saves,
				  ", restores=", phase_stat.restores,
				  ", discards=", phase_stat.discards,
				  ", ast-allocs=", phase_stat.ast_nodes_allocated);
	}
#endif
}

Token Parser::consume_token() {
	Token token = current_token_;

	// Phase 5: Check if we have an injected token (from >> splitting)
	if (injected_token_.type() != Token::Type::Uninitialized) {
		// Use injected token as the next current_token_
		current_token_ = injected_token_;
		injected_token_ = Token{};  // reset to Uninitialized
		if (FLASH_LOG_ENABLED(Parser, Debug)) {
			FLASH_LOG_FORMAT(Parser, Debug, "consume_token: Consumed token='{}', next token from injected='{}'",
							 std::string(token.value()),
							 std::string(current_token_.value()));
		}
	} else {
		// Normal path: get next token from lexer
		Token next = lexer_.next_token();
		if (FLASH_LOG_ENABLED(Parser, Debug)) {
			FLASH_LOG_FORMAT(Parser, Debug, "consume_token: Consumed token='{}', next token from lexer='{}'",
							 std::string(token.value()),
							 std::string(next.value()));
		}
		current_token_ = next;
	}
	return token;
}

Token Parser::peek_token() {
	// Return current token — EndOfFile is a valid token (not nullopt)
	return current_token_;
}

Token Parser::peek_token(size_t lookahead) {
	if (lookahead == 0) {
		return peek_token();	 // Peek at current token
	}
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.lookahead_peeks;
		runtime_stats_.lookahead_tokens_consumed += lookahead;
		size_t bucket = getLookaheadDepthBucket(lookahead);
		++runtime_stats_.lookahead_depth_hist[bucket];
	}
#endif

	// Save current position
	SaveHandle saved_handle = save_token_position();

	// Consume tokens to reach the lookahead position
	for (size_t i = 0; i < lookahead; ++i) {
		consume_token();
	}

	// Peek at the token at lookahead position
	Token result = peek_token();

	// Restore original position
	restore_lexer_position_only(saved_handle);

	// Discard the saved position as we're done with it
	discard_saved_token(saved_handle);

	return result;
}

// Phase 5: Split >> token into two > tokens for nested templates
// This is needed for C++20 maximal munch rules: Foo<Bar<int>> should parse as Foo<Bar<int> >
void Parser::split_right_shift_token() {
	if (current_token_.kind() != ">>"_tok) {
		FLASH_LOG(Parser, Error, "split_right_shift_token called but current token is not >>");
		return;
	}

	FLASH_LOG(Parser, Debug, "Splitting >> token into two > tokens for nested template");

	// Create two synthetic > tokens
	// We use static storage for the ">" string since string_view needs valid memory
	static const std::string_view gt_str = ">";

	Token first_gt(Token::Type::Operator, gt_str,
				   current_token_.line(),
				   current_token_.column(),
				   current_token_.file_index());

	Token second_gt(Token::Type::Operator, gt_str,
					current_token_.line(),
					current_token_.column() + 1,	 // Second > is one character after first
					current_token_.file_index());

	// Replace current >> with first >
	current_token_ = first_gt;

	// Inject second > to be consumed next
	injected_token_ = second_gt;
}

// ---- New TokenKind-based API (Phase 0) ----

// Static EOF token returned by peek_info() when at end of input
static const Token eof_token_sentinel(Token::Type::EndOfFile, ""sv, 0, 0, 0);

TokenKind Parser::peek() const {
	return current_token_.kind();
}

bool Parser::isAtTemplateArgumentTerminator() const {
	const TokenKind kind = peek();
	return kind == ">"_tok || kind == ">>"_tok || kind == ","_tok || kind == "..."_tok;
}

TokenKind Parser::peek(size_t lookahead) {
	if (lookahead == 0) {
		return peek();
	}
	return peek_token(lookahead).kind();
}

const Token& Parser::peek_info() const {
	return current_token_;
}

Token Parser::peek_info(size_t lookahead) {
	if (lookahead == 0) {
		return peek_info();
	}
	return peek_token(lookahead);
}

Token Parser::advance() {
	Token result = current_token_;
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.tokens_advanced;
	}
#endif

	// Phase 5: Check if we have an injected token (from >> splitting)
	if (injected_token_.type() != Token::Type::Uninitialized) {
		current_token_ = injected_token_;
		injected_token_ = Token{};  // reset to Uninitialized
	} else {
		current_token_ = lexer_.next_token();
	}
	return result;
}

bool Parser::consume(TokenKind kind) {
	if (peek() == kind) {
		advance();
		return true;
	}
	return false;
}

Token Parser::expect(TokenKind kind) {
	if (peek() == kind) {
		return advance();
	}
	// Emit diagnostic — find the spelling for the expected kind
	std::string_view expected_spelling = "?";
	for (const auto& entry : all_fixed_tokens) {
		if (entry.kind == kind) {
			expected_spelling = entry.spelling;
			break;
		}
	}
	const Token& cur = peek_info();
	FLASH_LOG(Parser, Error, "Expected '", expected_spelling, "' but got '", cur.value(),
			  "' at line ", cur.line(), " column ", cur.column());
	return eof_token_sentinel;
}

Parser::SaveHandle Parser::save_token_position() {
	if (active_parser_local_checkpoint_count_ == SIZE_MAX) {
		throw InternalError("Parser: too many active token checkpoints");
	}
#if WITH_PARSER_RUNTIME_STATS
	std::chrono::high_resolution_clock::time_point start;
	if (runtime_stats_enabled_) {
		start = std::chrono::high_resolution_clock::now();
	}
#endif
	// Generate unique handle using static incrementing counter
	// This prevents collisions even when multiple saves happen at the same cursor position
	SaveHandle handle = next_save_handle_++;

	// Save current parser state (including injected token for >> splitting)
	TokenPosition lexer_pos = lexer_.save_token_position();
#if WITH_PARSER_RUNTIME_STATS
	size_t capacity_before = saved_tokens_.capacity();
#endif
	if (saved_tokens_.size() <= handle) {
		saved_tokens_.resize(handle + 1);
	}
	const size_t deferred_front_root_count = frontend_publication_checkpoints_.empty()
		? SIZE_MAX
		: frontend_publication_checkpoints_.back().deferred_front_roots.size();
	const size_t deferred_front_root_checkpoint_handle = frontend_publication_checkpoints_.empty()
		? SIZE_MAX
		: frontend_publication_checkpoints_.back().token_handle;
	saved_tokens_[handle] = SavedToken{current_token_, injected_token_, ast_nodes_.size(), pending_semantic_roots_.size(),
		ast_discarded_nodes_.size(), deferred_front_root_count, deferred_front_root_checkpoint_handle, lexer_pos};
	++active_parser_local_checkpoint_count_;
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.save_count;
		++runtime_stats_.active_saves;
		runtime_stats_.peak_active_saves = std::max(runtime_stats_.peak_active_saves, runtime_stats_.active_saves);
		runtime_stats_.saved_token_slots_peak = std::max(runtime_stats_.saved_token_slots_peak, saved_tokens_.size());
		if (saved_tokens_.capacity() != capacity_before) {
			++runtime_stats_.saved_token_capacity_growths;
		}
		runtime_stats_.saved_token_capacity_peak = std::max(runtime_stats_.saved_token_capacity_peak, saved_tokens_.capacity());
		runtime_stats_.saved_token_reserved_bytes_peak = std::max(
			runtime_stats_.saved_token_reserved_bytes_peak,
			saved_tokens_.capacity() * sizeof(std::optional<SavedToken>));
		size_t holes = saved_tokens_.size() - runtime_stats_.active_saves;
		runtime_stats_.saved_token_holes_peak = std::max(runtime_stats_.saved_token_holes_peak, holes);
		saved_tokens_[handle]->tokens_advanced_at_save_ = runtime_stats_.tokens_advanced;
		if (!runtime_phase_stack_.empty()) {
			++runtime_stats_.phase_stats[static_cast<size_t>(runtime_phase_stack_.back().phase)].saves;
		}
		auto end = std::chrono::high_resolution_clock::now();
		runtime_stats_.save_time_us += std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
	}
#endif

	if (FLASH_LOG_ENABLED(Parser, Debug)) {
		FLASH_LOG_FORMAT(Parser, Debug, "save_token_position: handle={}, token={}",
						 static_cast<unsigned long>(handle), std::string(current_token_.value()));
	}

	return handle;
}

void Parser::restore_token_position(SaveHandle handle, [[maybe_unused]] const std::source_location location) {
	recordTokenReplay();
#if WITH_PARSER_RUNTIME_STATS
	std::chrono::high_resolution_clock::time_point start;
	if (runtime_stats_enabled_) {
		start = std::chrono::high_resolution_clock::now();
	}
#endif
	if (handle >= saved_tokens_.size() || !saved_tokens_[handle].has_value()) {
		// Handle not found - this shouldn't happen in correct usage
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.missing_restore_count;
		}
#endif
		return;
	}

	const SavedToken& saved_token = *saved_tokens_[handle];
	assertTopLevelNodeTrackingSynchronized();
	if (FLASH_LOG_ENABLED(Parser, Debug)) {
		std::string saved_tok = std::string(saved_token.current_token_.value());
		std::string current_tok = std::string(current_token_.value());

		FLASH_LOG_FORMAT(Parser, Debug, "restore_token_position: handle={}, saved token={}, current={}",
						 static_cast<unsigned long>(handle), saved_tok, current_tok);
	}

	lexer_.restore_token_position(saved_token.lexer_position_);
	current_token_ = saved_token.current_token_;

	// Phase 5: Restore injected token state from save point
	// If the save was made before a >> split, injected_token_ will be Uninitialized (clearing it).
	// If the save was made after a >> split, injected_token_ will contain the second >.
	injected_token_ = saved_token.injected_token_;

	// Process AST nodes that were added after the saved position.
	// We need to:
	// 1. Keep FunctionDeclarationNode and StructDeclarationNode in ast_nodes_ - they may be
	//    template instantiations registered in gTemplateRegistry.instantiations_ cache
	// 2. Move other nodes to ast_discarded_nodes_ to keep them alive (prevent memory corruption)
	//    but not pollute the AST tree
	//
	// This can happen when parsing expressions like `(all(1,1,1) ? 1 : TypeIndex{})`:
	// 1. Parser tries fold expression patterns, saving position
	// 2. Parser parses `all(1,1,1)`, which instantiates the template
	// 3. Parser finds it's not a fold expression, restores position
	// 4. Template instantiation must be kept in ast_nodes_ for code generation
	size_t new_size = saved_token.ast_nodes_size_;
	// Safety check: don't iterate past the current vector size
	if (new_size > ast_nodes_.size()) {
		// This shouldn't happen, but if it does, just skip the cleanup
		return;
	}

	auto cleanupAstNodesAfterRestore = [&, this]() {
		// Iterate from the end to avoid invalidating iterators when removing elements
		for (size_t i = ast_nodes_.size(); i > new_size;) {
			--i;
			ASTNode& node = ast_nodes_[i];
			if (node.is<FunctionDeclarationNode>() || node.is<StructDeclarationNode>()) {
				// Keep function and struct declarations - they may be template instantiations
				// or struct definitions that are already registered in the symbol table
				// Leave this node in place
				#if WITH_PARSER_RUNTIME_STATS
					++runtime_stats_.restore_ast_nodes_preserved;
				#endif
			} else {
				// Move this node to discarded list to keep it alive, then remove from ast_nodes_
				ast_discarded_nodes_.push_back(std::move(node));
				eraseTopLevelNodeAt(i);
				#if WITH_PARSER_RUNTIME_STATS
					++runtime_stats_.restore_ast_nodes_discarded;
				#endif
			}
		}
	};

	[[maybe_unused]]size_t scanned_nodes = ast_nodes_.size() - new_size;
	cleanupAstNodesAfterRestore();
	if (saved_token.deferred_front_root_count != SIZE_MAX && !frontend_publication_checkpoints_.empty() &&
		frontend_publication_checkpoints_.back().token_handle == saved_token.deferred_front_root_checkpoint_handle) {
		std::vector<ASTNode>& deferred = frontend_publication_checkpoints_.back().deferred_front_roots;
		while (deferred.size() > saved_token.deferred_front_root_count) {
			const ASTNode discarded_root = deferred.back();
			deferred.pop_back();
			if (const void* key = discarded_root.raw_pointer()) {
				if (instantiated_node_keys_.erase(key) != 1) {
					throw InternalError("Parser: deferred front root publication key disappeared before token restore");
				}
				for (size_t index = pending_semantic_roots_.size(); index > 0; --index) {
					if (pending_semantic_roots_[index - 1].raw_pointer() == key) {
						pending_semantic_roots_.erase(pending_semantic_roots_.begin() + static_cast<std::ptrdiff_t>(index - 1));
						pending_semantic_root_keys_.erase(key);
						break;
					}
				}
			}
		}
	}
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.restore_count;
		runtime_stats_.restore_ast_nodes_scanned += scanned_nodes;
		size_t delta = runtime_stats_.tokens_advanced - saved_token.tokens_advanced_at_save_;
		++runtime_stats_.restore_token_delta_hist[getTokenDeltaBucket(delta)];
		if (!runtime_phase_stack_.empty()) {
			++runtime_stats_.phase_stats[static_cast<size_t>(runtime_phase_stack_.back().phase)].restores;
		}
		auto end = std::chrono::high_resolution_clock::now();
		runtime_stats_.restore_time_us += std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
	}
#endif
}

void Parser::restore_lexer_position_only(Parser::SaveHandle handle) {
	recordTokenReplay();
#if WITH_PARSER_RUNTIME_STATS
	std::chrono::high_resolution_clock::time_point start;
	if (runtime_stats_enabled_) {
		start = std::chrono::high_resolution_clock::now();
	}
#endif
	// Restore lexer position and current token, but keep AST nodes
	if (handle >= saved_tokens_.size() || !saved_tokens_[handle].has_value()) {
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.missing_restore_count;
		}
#endif
		return;
	}

	const SavedToken& saved_token = *saved_tokens_[handle];
	lexer_.restore_token_position(saved_token.lexer_position_);
	current_token_ = saved_token.current_token_;
	injected_token_ = saved_token.injected_token_;
	// Don't erase AST nodes - they were intentionally created during re-parsing
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.restore_lexer_only_count;
		size_t delta = runtime_stats_.tokens_advanced - saved_token.tokens_advanced_at_save_;
		++runtime_stats_.restore_token_delta_hist[getTokenDeltaBucket(delta)];
		if (!runtime_phase_stack_.empty()) {
			++runtime_stats_.phase_stats[static_cast<size_t>(runtime_phase_stack_.back().phase)].restores;
		}
		auto end = std::chrono::high_resolution_clock::now();
		runtime_stats_.restore_lexer_only_time_us += std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
	}
#endif
}

void Parser::restoreAndDiscardTokenPosition(SaveHandle handle) {
	restore_token_position(handle);
	discard_saved_token(handle);
}

void Parser::discard_saved_token(SaveHandle handle) {
#if WITH_PARSER_RUNTIME_STATS
	std::chrono::high_resolution_clock::time_point start;
	if (runtime_stats_enabled_) {
		start = std::chrono::high_resolution_clock::now();
	}
#endif
	if (handle < saved_tokens_.size() && saved_tokens_[handle].has_value()) {
		const bool is_frontend_publication_checkpoint =
			!frontend_publication_checkpoints_.empty() && frontend_publication_checkpoints_.back().token_handle == handle;
		if (!is_frontend_publication_checkpoint) {
			if (active_parser_local_checkpoint_count_ == 0) {
				throw InternalError("Parser: local checkpoint count is inconsistent");
			}
			--active_parser_local_checkpoint_count_;
		}
		saved_tokens_[handle].reset();
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			--runtime_stats_.active_saves;
			size_t holes = saved_tokens_.size() - runtime_stats_.active_saves;
			runtime_stats_.saved_token_holes_peak = std::max(runtime_stats_.saved_token_holes_peak, holes);
		}
#endif
	}
#if WITH_PARSER_RUNTIME_STATS
	if (runtime_stats_enabled_) {
		++runtime_stats_.discard_count;
		if (!runtime_phase_stack_.empty()) {
			++runtime_stats_.phase_stats[static_cast<size_t>(runtime_phase_stack_.back().phase)].discards;
		}
		auto end = std::chrono::high_resolution_clock::now();
		runtime_stats_.discard_time_us += std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
	}
#endif
}

void Parser::skip_balanced_braces() {
	skip_balanced_delimiters("{"_tok, "}"_tok);
}

void Parser::skip_balanced_parens() {
	skip_balanced_delimiters("("_tok, ")"_tok);
}

// Skip one or more catch clauses: ('catch' '(' ... ')' '{' ... '}')+
void Parser::skip_catch_clauses() {
	while (peek() == "catch"_tok) {
		advance();  // consume 'catch'
		skip_balanced_parens();	// skip '(' exception-declaration ')'
		skip_balanced_braces();	// skip catch body
	}
}

// Skip a complete function body, which is either:
//   '{' ... '}'  (normal block)
//   'try' '{' ... '}' ('catch' '(' ... ')' '{' ... '}')+
void Parser::skip_function_body() {
	if (peek() == "{"_tok) {
		skip_balanced_braces();
	} else if (peek() == "try"_tok) {
		advance();  // consume 'try'
		skip_balanced_braces();	// skip the try body
		skip_catch_clauses();
	}
}

void Parser::skip_balanced_delimiters(TokenKind open, TokenKind close) {
	if (peek() != open) {
		return;
	}

	size_t depth = 0;
	while (!peek().is_eof()) {
		auto kind = peek();
		if (kind == open) {
			depth++;
		} else if (kind == close) {
			depth--;
			if (depth == 0) {
				advance();
				return;
			}
		}
		advance();
	}
}

void Parser::skip_template_arguments() {
	// Expect the current token to be '<'
	if (peek() != "<"_tok) {
		return;
	}

	int angle_depth = 0;
	size_t token_count = 0;
	const size_t MAX_TOKENS = 10000;	 // Safety limit to prevent infinite loops

	while (!peek().is_eof() && token_count < MAX_TOKENS) {
		if (peek() == ">>"_tok && angle_depth == 1) {
			split_right_shift_token();
		}
		update_angle_depth(peek(), angle_depth);
		advance();

		if (angle_depth == 0) {
			// We've consumed the closing '>' or '>>'
			break;
		}

		token_count++;
	}
}

void Parser::skip_qualified_name_parts() {
	// Consume namespace-qualified name parts (::identifier pairs).
	// For callers that need the full qualified name, use consume_qualified_name_suffix() instead.
	// Lookahead before consuming '::' to avoid leaving the parser in an inconsistent state
	// if '::' is not followed by a valid identifier (e.g., "std::{").
	while (peek() == "::"_tok && (peek(1).is_identifier() || peek(1).is_keyword())) {
		advance(); // consume '::'
		advance(); // consume the qualified name part
	}
}

std::string_view Parser::consume_qualified_name_suffix(std::string_view base_name) {
	// Consume ::identifier pairs and build the full qualified name.
	// Given "std" already consumed, if peek() is "::", consumes "::optional"
	// and returns "std::optional" (interned via StringBuilder).
	// If no "::" follows, returns base_name unchanged (no allocation).
	// Lookahead before consuming '::' to avoid producing invalid names like "std::"
	// when '::' is not followed by a valid identifier (e.g., "std::{").
	if (peek() != "::"_tok || !(peek(1).is_identifier() || peek(1).is_keyword()))
		return base_name;

	StringBuilder builder;
	builder.append(base_name);
	while (peek() == "::"_tok && (peek(1).is_identifier() || peek(1).is_keyword())) {
		advance(); // consume '::'
		builder.append("::");
		builder.append(peek_info().value());
		advance(); // consume the qualified name part
	}
	return builder.commit();
}

StringHandle Parser::NestedNameSpecifierParse::ownerSpelling() const {
	if (segments.empty()) {
		return StringHandle{};
	}
	StringBuilder builder;
	for (size_t index = 0; index < segments.size(); ++index) {
		if (index != 0) {
			builder.append("::"sv);
		}
		builder.append(segments[index].name.view());
	}
	return StringTable::getOrInternStringHandle(builder.commit());
}

Parser::NestedNameSpecifierParse Parser::parseNestedNameSpecifier(std::optional<Token> already_consumed_head, NestedNameSyntaxNodes syntax_nodes) {
	NestedNameSpecifierParse parsed;
	// Consume the template-id arguments and the trailing `::` of an owner
	// segment. A terminal name keeps its `<...>` tokens unconsumed so the
	// function or variable parser still sees them; only a component that is
	// followed by `::` is a nested-name-specifier segment.
	auto consume_segment_suffix = [&](NestedNameSpecifierSegment& segment) {
		if (peek() == "<"_tok) {
			SaveHandle argument_start = save_token_position();
			std::vector<ASTNode> argument_syntax_nodes;
			std::optional<TemplateArgumentVector> arguments = syntax_nodes == NestedNameSyntaxNodes::Collect
				? parse_explicit_template_arguments(&argument_syntax_nodes)
				: parse_explicit_template_arguments();
			if (arguments.has_value() && peek() == "::"_tok) {
				segment.template_arguments = std::move(*arguments);
				segment.template_argument_syntax_nodes = std::move(argument_syntax_nodes);
				segment.has_template_arguments = true;
				discard_saved_token(argument_start);
				advance();
				return true;
			}
			restore_token_position(argument_start);
			discard_saved_token(argument_start);
			return false;
		}
		if (peek() == "::"_tok) {
			advance();
			return true;
		}
		return false;
	};
	// [expr.prim.id.qual]: `decltype-specifier ::` is one component of a
	// nested-name-specifier. The type it denotes supplies the component spelling
	// and, through the owner hook, the class identity. A dependent or otherwise
	// unresolved decltype type cannot name an owner here, so it is rejected
	// instead of guessed.
	auto consume_decltype_segment = [&](NestedNameSpecifierSegment& segment) {
		SaveHandle decltype_start = save_token_position();
		const Token decltype_token = peek_info();
		const ParseResult decltype_result = parse_decltype_specifier();
		if (decltype_result.is_error() || !decltype_result.node().has_value() || !decltype_result.node()->is<TypeSpecifierNode>()) {
			restore_token_position(decltype_start);
			discard_saved_token(decltype_start);
			return false;
		}
		const TypeSpecifierNode& spec = decltype_result.node()->as<TypeSpecifierNode>();
		const TypeInfo* type_info = tryGetTypeInfo(spec.type_index());
		if (spec.category() == TypeCategory::DeclTypeAuto || type_info == nullptr ||
			type_info->isDependentPlaceholder() || !type_info->name().isValid() || peek() != "::"_tok) {
			restore_token_position(decltype_start);
			discard_saved_token(decltype_start);
			return false;
		}
		segment.identifier = decltype_token;
		segment.name = type_info->name();
		segment.is_decltype_specifier = true;
		segment.decltype_specifier = *decltype_result.node();
		discard_saved_token(decltype_start);
		advance();
		return true;
	};

	NestedNameSpecifierSegment first;
	if (already_consumed_head.has_value()) {
		first.identifier = *already_consumed_head;
		first.name = first.identifier.handle();
		if (!consume_segment_suffix(first)) {
			parsed.terminal = first.identifier;
			parsed.has_terminal = true;
			return parsed;
		}
		parsed.segments.push_back(std::move(first));
	} else {
		if (peek() == "::"_tok) {
			parsed.has_leading_global = true;
			advance();
		}
		if (startsDecltypeSpecifier()) {
			if (!consume_decltype_segment(first)) {
				return parsed;
			}
			parsed.segments.push_back(std::move(first));
		} else {
			if (!peek().is_identifier()) {
				return parsed;
			}
			first.identifier = peek_info();
			first.name = first.identifier.handle();
			advance();
			if (!consume_segment_suffix(first)) {
				parsed.terminal = first.identifier;
				parsed.has_terminal = true;
				return parsed;
			}
			parsed.segments.push_back(std::move(first));
		}
	}

	while (true) {
		if (startsDecltypeSpecifier()) {
			NestedNameSpecifierSegment segment;
			if (!consume_decltype_segment(segment)) {
				return parsed;
			}
			parsed.segments.push_back(std::move(segment));
			continue;
		}
		bool has_template_keyword = false;
		if (peek() == "template"_tok) {
			has_template_keyword = true;
			advance();
		}
		if (!peek().is_identifier()) {
			return parsed;
		}
		NestedNameSpecifierSegment segment;
		segment.identifier = peek_info();
		segment.name = segment.identifier.handle();
		segment.has_template_keyword = has_template_keyword;
		advance();
		if (consume_segment_suffix(segment)) {
			parsed.segments.push_back(std::move(segment));
			continue;
		}
		parsed.terminal = segment.identifier;
		parsed.has_terminal = true;
		return parsed;
	}
}

bool Parser::startsDecltypeSpecifier() const {
	if (peek() == "decltype"_tok) {
		return true;
	}
	if (peek().is_eof()) {
		return false;
	}
	const std::string_view value = peek_info().value();
	return value == "__typeof__" || value == "__typeof";
}

StringHandle Parser::resolveNestedNameSpecifierOwner(const NestedNameSpecifierParse& parsed) {
	return resolveNestedNameSpecifierOwnerWithMaterialization(parsed, nullptr);
}

StringHandle Parser::resolveNestedNameSpecifierOwnerWithMaterialization(const NestedNameSpecifierParse& parsed,
	AliasTemplateMaterializationResult* last_materialization) {
	if (last_materialization != nullptr) {
		*last_materialization = {};
	}
	const bool has_template_id_segment = std::ranges::any_of(parsed.segments,
		[](const NestedNameSpecifierSegment& segment) { return segment.has_template_arguments; });
	if (!has_template_id_segment) {
		return parsed.ownerSpelling();
	}
	StringHandle owner{};
	for (size_t index = 0; index < parsed.segments.size(); ++index) {
		const NestedNameSpecifierSegment& segment = parsed.segments[index];
		StringHandle qualified_name = segment.name;
		if (owner.isValid()) {
			qualified_name = StringTable::getOrInternStringHandle(StringBuilder().append(owner).append("::"sv).append(segment.name).commit());
		}
		if (!segment.has_template_arguments) {
			owner = qualified_name;
			continue;
		}
		// An unqualified owner written inside a namespace still needs the
		// namespace-qualified fallback the out-of-line template lookup uses.
		// A leading `::` already names the global scope, so it must not be
		// re-qualified with the definition's current namespace.
		StringHandle fallback_name = qualified_name;
		if (!owner.isValid() && !parsed.has_leading_global) {
			NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
			if (!current_namespace.isGlobal()) {
				fallback_name = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, qualified_name);
			}
		}
		AliasTemplateMaterializationResult materialized = materializePrimaryTemplateOwnerForLookup(qualified_name.view(),
			fallback_name.view(), segment.template_arguments);
		StringHandle canonical_name = materialized.canonicalNameHandle();
		owner = canonical_name.isValid() ? canonical_name : qualified_name;
		if (last_materialization != nullptr && index + 1 == parsed.segments.size()) {
			*last_materialization = std::move(materialized);
		}
	}
	return owner;
}

void Parser::skip_constructor_member_initializer_list() {
	if (peek() != ":"_tok) {
		return;
	}
	advance(); // consume ':'

	while (!peek().is_eof()) {
		if (peek() == "typename"_tok) {
			advance();
		}
		while (!peek().is_eof() && peek() != "("_tok && peek() != "{"_tok && peek() != ";"_tok) {
			if (peek() == "<"_tok) {
				skip_template_arguments();
			} else if (peek() == "::"_tok) {
				advance();
			} else {
				advance();
			}
		}
		if (peek() == "("_tok) {
			skip_balanced_parens();
		} else if (peek() == "{"_tok) {
			skip_balanced_braces();
		} else {
			break;
		}
		if (peek() == ","_tok) {
			advance();
		} else {
			break;
		}
	}
}

void Parser::skip_member_declaration_to_semicolon() {
	// Skip tokens until we reach ';' at top level, or an unmatched '}'
	// Handles nested parentheses, angle brackets, and braces
	int paren_depth = 0;
	int angle_depth = 0;
	int brace_depth = 0;

	while (!peek().is_eof()) {
		auto kind = peek();

		if (kind == "("_tok) {
			paren_depth++;
			advance();
		} else if (kind == ")"_tok) {
			paren_depth--;
			advance();
		} else if (kind == "<"_tok || kind == ">"_tok || kind == ">>"_tok) {
			update_angle_depth(kind, angle_depth);
			advance();
		} else if (kind == "{"_tok) {
			brace_depth++;
			advance();
		} else if (kind == "}"_tok) {
			if (brace_depth == 0) {
				break;  // Don't consume - this is end of struct
			}
			brace_depth--;
			advance();
		} else if (kind == ";"_tok && paren_depth == 0 && angle_depth == 0 && brace_depth == 0) {
			advance();
			break;
		} else {
			advance();
		}
	}
}

// Helper function to parse the contents of pack(...) after the opening '('
// Returns success and consumes the closing ')' on success
ParseResult Parser::parse_pragma_pack_inner() {
	// Check if it's empty: pack()
	if (consume(")"_tok)) {
		context_.setPackAlignment(0); // Reset to default
		return ParseResult::success();
	}

	// Check for push/pop/show: pack(push) or pack(pop) or pack(show)
	// Full syntax:
	//   pack(push [, identifier] [, n])
	//   pack(pop [, {identifier | n}])
	//   pack(show)
	if (peek().is_identifier()) {
		std::string_view pack_action = peek_info().value();

		// Handle pack(show)
		if (pack_action == "show") {
			advance(); // consume 'show'
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after pragma pack show", current_token_);
			}
			// Emit a warning showing the current pack alignment
			size_t current_align = context_.getCurrentPackAlignment();
			if (current_align == 0) {
				FLASH_LOG(Parser, Warning, "current pack alignment is default (natural alignment)");
			} else {
				FLASH_LOG(Parser, Warning, "current pack alignment is ", current_align);
			}
			return ParseResult::success();
		}

		if (pack_action == "push" || pack_action == "pop") {
			advance(); // consume 'push' or 'pop'

			// Check for optional parameters
			if (peek() == ","_tok) {
				advance(); // consume ','

				// First parameter could be identifier or number
				if (!peek().is_eof()) {
					// Check if it's an identifier (label name)
					if (peek().is_identifier()) {
						std::string_view identifier = peek_info().value();
						advance(); // consume the identifier

						// Check for second comma and alignment value
						if (peek() == ","_tok) {
							advance(); // consume second ','

							if (!peek().is_eof()) {
								if (peek().is_literal()) {
									std::string_view value_str = peek_info().value();
									size_t alignment = 0;
									auto result = std::from_chars(value_str.data(), value_str.data() + value_str.size(), alignment);
									if (result.ec == std::errc()) {
										if (pack_action == "push") {
											context_.pushPackAlignment(identifier, alignment);
										}
										advance(); // consume the number
									} else {
										advance(); // consume invalid number
										if (pack_action == "push") {
											context_.pushPackAlignment(identifier);
										} else {
											context_.popPackAlignment(identifier);
										}
									}
								} else if (peek().is_identifier()) {
									// Another identifier (macro) - treat as no alignment specified
									advance();
									if (pack_action == "push") {
										context_.pushPackAlignment(identifier);
									} else {
										context_.popPackAlignment(identifier);
									}
								}
							}
						} else {
							// Just identifier, no alignment
							if (pack_action == "push") {
								context_.pushPackAlignment(identifier);
							} else {
								context_.popPackAlignment(identifier);
							}
						}
					}
					// Check if it's a number directly (no identifier)
					else if (peek().is_literal()) {
						std::string_view value_str = peek_info().value();
						size_t alignment = 0;
						auto result = std::from_chars(value_str.data(), value_str.data() + value_str.size(), alignment);
						if (result.ec == std::errc()) {
							if (pack_action == "push") {
								context_.pushPackAlignment(alignment);
							}
							advance(); // consume the number
						} else {
							advance(); // consume invalid number
							if (pack_action == "push") {
								context_.pushPackAlignment();
							} else {
								context_.popPackAlignment();
							}
						}
					}
				}
			} else {
				// No parameters - simple push/pop
				if (pack_action == "push") {
					context_.pushPackAlignment();
				} else {
					context_.popPackAlignment();
				}
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after pragma pack push/pop", current_token_);
			}
			return ParseResult::success();
		}
	}

	// Try to parse a number: pack(N)
	if (peek().is_literal()) {
		std::string_view value_str = peek_info().value();
		size_t alignment = 0;
		auto result = std::from_chars(value_str.data(), value_str.data() + value_str.size(), alignment);
		if (result.ec == std::errc() &&
			(alignment == 0 || alignment == 1 || alignment == 2 ||
			 alignment == 4 || alignment == 8 || alignment == 16)) {
			context_.setPackAlignment(alignment);
			advance(); // consume the number
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after pack alignment value", current_token_);
			}
			return ParseResult::success();
		}
	}

	// If we get here, it's an unsupported pragma pack format
	return ParseResult::error("Unsupported pragma pack format", current_token_);
}

void Parser::register_builtin_functions() {
	// Register compiler builtin functions so they can be recognized as function calls
	// These will be handled as intrinsics in CodeGen

	// Create dummy tokens for builtin functions
	Token dummy_token(Token::Type::Identifier, ""sv, 0, 0, 0);

	// Helper lambda to register a builtin function with one parameter
	auto register_builtin = [&](std::string_view name, TypeCategory return_type, TypeCategory param_type) {
		// Create return type node
		Token type_token = dummy_token;
		auto return_type_node = emplace_node<TypeSpecifierNode>(return_type, TypeQualifier::None, 64, type_token, CVQualifier::None);

		// Create function name token
		Token func_token = dummy_token;
		func_token = Token(Token::Type::Identifier, name, 0, 0, 0);

		// Create declaration node for the function
		auto decl_node = emplace_node<DeclarationNode>(return_type_node, func_token);

		// Create function declaration node
		auto [func_decl_node, func_decl_ref] = emplace_node_ref<FunctionDeclarationNode>(decl_node.as<DeclarationNode>());

		// Create parameter
		Token param_token = dummy_token;
		auto param_type_node = emplace_node<TypeSpecifierNode>(param_type, TypeQualifier::None, 64, param_token, CVQualifier::None);
		auto param_decl = emplace_node<DeclarationNode>(param_type_node, param_token);
		func_decl_ref.add_parameter_node(param_decl);

		// Set extern "C" linkage
		func_decl_ref.set_linkage(Linkage::C);

		// Register in global symbol table
		gSymbolTable.insert(name, func_decl_node);
	};

	// Helper lambda to register a builtin function with two parameters
	auto register_two_param_builtin = [&](std::string_view name, TypeCategory return_type, TypeCategory param1_type, TypeCategory param2_type) {
		// Create return type node
		Token type_token = dummy_token;
		auto return_type_node = emplace_node<TypeSpecifierNode>(return_type, TypeQualifier::None, 64, type_token, CVQualifier::None);

		// Create function name token
		Token func_token = dummy_token;
		func_token = Token(Token::Type::Identifier, name, 0, 0, 0);

		// Create declaration node for the function
		auto decl_node = emplace_node<DeclarationNode>(return_type_node, func_token);

		// Create function declaration node
		auto [func_decl_node, func_decl_ref] = emplace_node_ref<FunctionDeclarationNode>(decl_node.as<DeclarationNode>());

		// Create first parameter
		Token param1_token = dummy_token;
		auto param1_type_node = emplace_node<TypeSpecifierNode>(param1_type, TypeQualifier::None, 64, param1_token, CVQualifier::None);
		auto param1_decl = emplace_node<DeclarationNode>(param1_type_node, param1_token);
		func_decl_ref.add_parameter_node(param1_decl);

		// Create second parameter
		Token param2_token = dummy_token;
		auto param2_type_node = emplace_node<TypeSpecifierNode>(param2_type, TypeQualifier::None, 64, param2_token, CVQualifier::None);
		auto param2_decl = emplace_node<DeclarationNode>(param2_type_node, param2_token);
		func_decl_ref.add_parameter_node(param2_decl);

		// Set extern "C" linkage
		func_decl_ref.set_linkage(Linkage::C);

		// Register in global symbol table
		gSymbolTable.insert(name, func_decl_node);
	};

	// Helper lambda to register a builtin function with no parameters
	auto register_no_param_builtin = [&](std::string_view name, TypeCategory return_type) {
		// Create return type node
		Token type_token = dummy_token;
		auto return_type_node = emplace_node<TypeSpecifierNode>(return_type, TypeQualifier::None, 64, type_token, CVQualifier::None);

		// Create function name token
		Token func_token = dummy_token;
		func_token = Token(Token::Type::Identifier, name, 0, 0, 0);

		// Create declaration node for the function
		auto decl_node = emplace_node<DeclarationNode>(return_type_node, func_token);

		// Create function declaration node
		auto [func_decl_node, func_decl_ref] = emplace_node_ref<FunctionDeclarationNode>(decl_node.as<DeclarationNode>());

		// Register in global symbol table
		gSymbolTable.insert(name, func_decl_node);
	};

	// Helper lambda to register a variadic builtin with one named parameter.
	// This is used for intrinsics like __va_start where the second source-level
	// argument is semantically special and should not compete as a fixed overload
	// against the platform header declaration `void __va_start(va_list*, ...)`.
	auto register_variadic_one_param_builtin = [&](std::string_view name, TypeCategory return_type, TypeCategory param1_type) {
		Token type_token = dummy_token;
		auto return_type_node = emplace_node<TypeSpecifierNode>(return_type, TypeQualifier::None, 64, type_token, CVQualifier::None);

		Token func_token = dummy_token;
		func_token = Token(Token::Type::Identifier, name, 0, 0, 0);

		auto decl_node = emplace_node<DeclarationNode>(return_type_node, func_token);
		auto [func_decl_node, func_decl_ref] = emplace_node_ref<FunctionDeclarationNode>(decl_node.as<DeclarationNode>());

		Token param1_token = dummy_token;
		auto param1_type_node = emplace_node<TypeSpecifierNode>(param1_type, TypeQualifier::None, 64, param1_token, CVQualifier::None);
		auto param1_decl = emplace_node<DeclarationNode>(param1_type_node, param1_token);
		func_decl_ref.add_parameter_node(param1_decl);
		func_decl_ref.set_linkage(Linkage::C);
		func_decl_ref.set_is_variadic(true);

		gSymbolTable.insert(name, func_decl_node);
	};

	// Register variadic argument intrinsics (support both __va_start and __builtin_va_start)
	// __builtin_va_start(ap, last_param) and __va_start(&ap, last_param) both take
	// two source-level arguments, but the second operand is the variadic anchor and
	// must not participate in fixed-arity overload ranking. Register them as one
	// named generic parameter plus ellipsis so a real header declaration like
	// `void __va_start(va_list*, ...)` cleanly outranks the fallback builtin.
	register_variadic_one_param_builtin("__builtin_va_start", TypeCategory::Void, TypeCategory::UnsignedLongLong);
	register_variadic_one_param_builtin("__va_start", TypeCategory::Void, TypeCategory::UnsignedLongLong);

	// __builtin_va_arg(va_list, type) - returns the specified type
	// For registration purposes, we use int as the return type (will be overridden in codegen)
	// The second parameter is the type identifier, but we just register it as int for parsing
	register_two_param_builtin("__builtin_va_arg", TypeCategory::Int, TypeCategory::UnsignedLongLong, TypeCategory::Int);

	// __builtin_bit_cast(type, value) has a type operand followed by an expression.
	// The parser records the concrete type operand on the call; the dummy signature
	// only makes the intrinsic available to ordinary call infrastructure.
	register_two_param_builtin("__builtin_bit_cast", TypeCategory::Int, TypeCategory::Int, TypeCategory::Int);

	// Register integer abs builtins
	register_builtin("__builtin_labs", TypeCategory::Long, TypeCategory::Long);
	register_builtin("__builtin_llabs", TypeCategory::LongLong, TypeCategory::LongLong);

	register_builtin("__builtin_clz", TypeCategory::Int, TypeCategory::Int);
	register_builtin("__builtin_clzl", TypeCategory::Int, TypeCategory::Long);
	register_builtin("__builtin_clzll", TypeCategory::Int, TypeCategory::LongLong);
	register_builtin("__builtin_ctz", TypeCategory::Int, TypeCategory::Int);
	register_builtin("__builtin_ctzl", TypeCategory::Int, TypeCategory::Long);
	register_builtin("__builtin_ctzll", TypeCategory::Int, TypeCategory::LongLong);
	register_builtin("__builtin_popcount", TypeCategory::Int, TypeCategory::Int);
	register_builtin("__builtin_popcountl", TypeCategory::Int, TypeCategory::Long);
	register_builtin("__builtin_popcountll", TypeCategory::Int, TypeCategory::LongLong);
	register_builtin("__builtin_ffs", TypeCategory::Int, TypeCategory::Int);
	register_builtin("__builtin_ffsl", TypeCategory::Int, TypeCategory::Long);
	register_builtin("__builtin_ffsll", TypeCategory::Int, TypeCategory::LongLong);

	// Register floating point abs builtins
	register_builtin("__builtin_fabs", TypeCategory::Double, TypeCategory::Double);
	register_builtin("__builtin_fabsf", TypeCategory::Float, TypeCategory::Float);
	register_builtin("__builtin_fabsl", TypeCategory::LongDouble, TypeCategory::LongDouble);

	// Floating infinity / NaN builtins used by <limits> (MSVC numeric_limits specializations).
	// GCC also accepts the double-underscore spellings.
	register_no_param_builtin("__builtin_huge_valf", TypeCategory::Float);
	register_no_param_builtin("__builtin_huge_valf__", TypeCategory::Float);
	register_no_param_builtin("__builtin_huge_val", TypeCategory::Double);
	register_no_param_builtin("__builtin_huge_val__", TypeCategory::Double);
	register_no_param_builtin("__builtin_huge_vall", TypeCategory::LongDouble);
	register_no_param_builtin("__builtin_huge_vall__", TypeCategory::LongDouble);

	// Register optimization hint intrinsics
	// __builtin_unreachable() - marks unreachable code paths
	register_no_param_builtin("__builtin_unreachable", TypeCategory::Void);

	// __builtin_assume(condition) - assumes condition is true for optimization
	register_builtin("__builtin_assume", TypeCategory::Void, TypeCategory::Bool);

	// __builtin_expect(expr, expected) - branch prediction hint, returns expr
	// Using LongLong to match typical usage pattern
	register_two_param_builtin("__builtin_expect", TypeCategory::LongLong, TypeCategory::LongLong, TypeCategory::LongLong);

	// __builtin_launder(ptr) - optimization barrier for pointers
	// Using UnsignedLongLong (pointer-sized) for the parameter and return type
	register_builtin("__builtin_launder", TypeCategory::UnsignedLongLong, TypeCategory::UnsignedLongLong);

	// Helper to register an extern "C" function builtin with an arbitrary signature.
	auto register_extern_c_builtin = [&](std::string_view name, const ASTNode& return_type, std::initializer_list<ASTNode> params) {
		auto decl = emplace_node<DeclarationNode>(return_type, Token(Token::Type::Identifier, name, 0, 0, 0));
		auto [fn, fn_ref] = emplace_node_ref<FunctionDeclarationNode>(decl.as<DeclarationNode>());
		for (const auto& param_type : params) {
			fn_ref.add_parameter_node(emplace_node<DeclarationNode>(param_type, dummy_token));
		}
		fn_ref.set_linkage(Linkage::C);
		gSymbolTable.insert(name, fn);
	};

	auto make_builtin_type = [&](TypeCategory base_type, CVQualifier cv, int pointer_depth) {
		auto [t, t_ref] = emplace_node_ref<TypeSpecifierNode>(nativeTypeIndex(base_type), TypeQualifier::None, get_type_size_bits(base_type), dummy_token, cv);
		for (int i = 0; i < pointer_depth; ++i) {
			t_ref.add_pointer_level();
		}
		return t;
	};

	// size_t is 64-bit on all supported platforms, but the underlying type differs:
	// LLP64 (Windows): unsigned long long (unsigned long is 32-bit)
	// LP64  (Linux):    unsigned long      (unsigned long is 64-bit)
	const TypeCategory size_t_base = context_.isLLP64() ? TypeCategory::UnsignedLongLong : TypeCategory::UnsignedLong;
	const ASTNode void_type = make_builtin_type(TypeCategory::Void, CVQualifier::None, 0);
	const ASTNode bool_type = make_builtin_type(TypeCategory::Bool, CVQualifier::None, 0);
	const ASTNode int_type = make_builtin_type(TypeCategory::Int, CVQualifier::None, 0);
	// Keep these in the shared builtin-registration scope so math builtins and
	// later _Interlocked*/__iso_volatile* intrinsics use identical TypeSpecifier
	// nodes for long and long long signatures.
	const ASTNode long_type = make_builtin_type(TypeCategory::Long, CVQualifier::None, 0);
	const ASTNode long_long_type = make_builtin_type(TypeCategory::LongLong, CVQualifier::None, 0);
	const ASTNode float_type = make_builtin_type(TypeCategory::Float, CVQualifier::None, 0);
	const ASTNode double_type = make_builtin_type(TypeCategory::Double, CVQualifier::None, 0);
	const ASTNode long_double_type = make_builtin_type(TypeCategory::LongDouble, CVQualifier::None, 0);
	const ASTNode const_char_ptr = make_builtin_type(TypeCategory::Char, CVQualifier::Const, 1);
	// __builtin_nan* / __builtin_nans* take a const char* tag payload (used by <limits>).
	auto register_nan_builtin = [&](std::string_view name, const ASTNode& return_type) {
		register_extern_c_builtin(name, return_type, {const_char_ptr});
	};
	register_nan_builtin("__builtin_nanf", float_type);
	register_nan_builtin("__builtin_nanf__", float_type);
	register_nan_builtin("__builtin_nan", double_type);
	register_nan_builtin("__builtin_nan__", double_type);
	register_nan_builtin("__builtin_nanl", long_double_type);
	register_nan_builtin("__builtin_nanl__", long_double_type);
	register_nan_builtin("__builtin_nansf", float_type);
	register_nan_builtin("__builtin_nansf__", float_type);
	register_nan_builtin("__builtin_nans", double_type);
	register_nan_builtin("__builtin_nans__", double_type);
	register_nan_builtin("__builtin_nansl", long_double_type);
	register_nan_builtin("__builtin_nansl__", long_double_type);
	const ASTNode unsigned_short_type = make_builtin_type(TypeCategory::UnsignedShort, CVQualifier::None, 0);
	const ASTNode unsigned_int_type = make_builtin_type(TypeCategory::UnsignedInt, CVQualifier::None, 0);
	const ASTNode unsigned_long_long_type = make_builtin_type(TypeCategory::UnsignedLongLong, CVQualifier::None, 0);
	const ASTNode int_ptr = make_builtin_type(TypeCategory::Int, CVQualifier::None, 1);
	const ASTNode float_ptr = make_builtin_type(TypeCategory::Float, CVQualifier::None, 1);
	const ASTNode double_ptr = make_builtin_type(TypeCategory::Double, CVQualifier::None, 1);
	const ASTNode long_double_ptr = make_builtin_type(TypeCategory::LongDouble, CVQualifier::None, 1);
	const ASTNode void_ptr = make_builtin_type(TypeCategory::Void, CVQualifier::None, 1);
	const ASTNode const_void_ptr = make_builtin_type(TypeCategory::Void, CVQualifier::Const, 1);
	const ASTNode volatile_void_ptr = make_builtin_type(TypeCategory::Void, CVQualifier::Volatile, 1);
	const ASTNode const_volatile_void_ptr = make_builtin_type(TypeCategory::Void, CVQualifier::ConstVolatile, 1);
	const ASTNode size_t_type = make_builtin_type(size_t_base, CVQualifier::None, 0);
	// These __atomic* builtins are type-generic in GCC/Clang. We currently register
	// them with a wide integer placeholder for value positions so phase-1 lookup and
	// most unqualified builtin-name binding succeed in libstdc++ headers. Pointer-
	// typed operations still need proper generic signature modeling, which is why
	// <atomic>/<latch> now fail later on __atomic_add_fetch rather than at name lookup.
	const ASTNode generic_atomic_value_type = unsigned_long_long_type;

	// __builtin_strlen(const char*) - returns length of string
	register_extern_c_builtin(
		"__builtin_strlen",
		size_t_type,
		{make_builtin_type(TypeCategory::Char, CVQualifier::Const, 1)});
	register_extern_c_builtin(
		"__builtin_memcmp",
		int_type,
		{
			const_void_ptr,
			const_void_ptr,
			size_t_type
		});
	register_extern_c_builtin(
		"__builtin_memcpy",
		void_ptr,
		{
			void_ptr,
			const_void_ptr,
			size_t_type
		});
	// __builtin_alloca(size_t) — allocates on the current stack frame, returns void*.
	// libstdc++'s <bits/locale_facets.h> / <bits/locale_facets_nonio.tcc> uses it
	// through helpers like `__builtin_alloca_with_align` via template bodies, so the
	// unqualified name must be visible at name-lookup time to satisfy the
	// non-dependent-name rule.
	register_extern_c_builtin("__builtin_alloca", void_ptr, {size_t_type});
	register_extern_c_builtin("__builtin_alloca_with_align", void_ptr, {size_t_type, size_t_type});
	register_extern_c_builtin("__atomic_store", void_type, {volatile_void_ptr, const_void_ptr, int_type});
	register_extern_c_builtin("__atomic_store_n", void_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_load", void_type, {const_volatile_void_ptr, void_ptr, int_type});
	register_extern_c_builtin("__atomic_load_n", generic_atomic_value_type, {const_volatile_void_ptr, int_type});
	register_extern_c_builtin("__atomic_exchange", void_type, {volatile_void_ptr, const_void_ptr, void_ptr, int_type});
	register_extern_c_builtin("__atomic_exchange_n", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin(
		"__atomic_compare_exchange",
		bool_type,
		{volatile_void_ptr, void_ptr, const_void_ptr, bool_type, int_type, int_type});
	register_extern_c_builtin(
		"__atomic_compare_exchange_n",
		bool_type,
		{volatile_void_ptr, void_ptr, generic_atomic_value_type, bool_type, int_type, int_type});
	register_extern_c_builtin("__atomic_fetch_add", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_fetch_sub", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_fetch_and", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_fetch_or", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_fetch_xor", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_add_fetch", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_sub_fetch", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_and_fetch", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_or_fetch", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_xor_fetch", generic_atomic_value_type, {volatile_void_ptr, generic_atomic_value_type, int_type});
	register_extern_c_builtin("__atomic_is_lock_free", bool_type, {size_t_type, const_volatile_void_ptr});
	register_extern_c_builtin("__atomic_always_lock_free", bool_type, {size_t_type, const_volatile_void_ptr});
	register_extern_c_builtin("__atomic_test_and_set", bool_type, {volatile_void_ptr, int_type});
	register_extern_c_builtin("__atomic_clear", void_type, {volatile_void_ptr, int_type});
	register_extern_c_builtin("__atomic_thread_fence", void_type, {int_type});
	register_extern_c_builtin("__atomic_signal_fence", void_type, {int_type});
	register_extern_c_builtin("__builtin_bswap16", unsigned_short_type, {unsigned_short_type});
	register_extern_c_builtin("__builtin_bswap32", unsigned_int_type, {unsigned_int_type});
	register_extern_c_builtin("__builtin_bswap64", unsigned_long_long_type, {unsigned_long_long_type});
	register_extern_c_builtin("__builtin_ia32_pause", void_type, {});

	auto register_binary_float_builtins = [&](std::initializer_list<std::string_view> names, const ASTNode& type) {
		for (std::string_view name : names) {
			register_extern_c_builtin(name, type, {type, type});
		}
	};
	auto register_int_predicate_builtins = [&](std::initializer_list<std::string_view> names, const ASTNode& type) {
		for (std::string_view name : names) {
			register_extern_c_builtin(name, int_type, {type});
		}
	};
	auto register_int_binary_predicate_builtins = [&](std::initializer_list<std::string_view> names, const ASTNode& type) {
		for (std::string_view name : names) {
			register_extern_c_builtin(name, int_type, {type, type});
		}
	};
	auto register_all_float_predicate_builtins = [&](std::initializer_list<std::string_view> names) {
		register_int_predicate_builtins(names, float_type);
		register_int_predicate_builtins(names, double_type);
		register_int_predicate_builtins(names, long_double_type);
	};
	auto register_all_float_binary_predicate_builtins = [&](std::initializer_list<std::string_view> names) {
		register_int_binary_predicate_builtins(names, float_type);
		register_int_binary_predicate_builtins(names, double_type);
		register_int_binary_predicate_builtins(names, long_double_type);
	};
	auto register_fpclassify_builtins = [&]() {
		register_extern_c_builtin("__builtin_fpclassify", int_type, {int_type, int_type, int_type, int_type, int_type, float_type});
		register_extern_c_builtin("__builtin_fpclassify", int_type, {int_type, int_type, int_type, int_type, int_type, double_type});
		register_extern_c_builtin("__builtin_fpclassify", int_type, {int_type, int_type, int_type, int_type, int_type, long_double_type});
	};
	const std::initializer_list<std::string_view> unary_math_base = {
		"__builtin_acosf", "__builtin_acoshf", "__builtin_asinf", "__builtin_asinhf",
		"__builtin_atanf", "__builtin_atanhf", "__builtin_cbrtf", "__builtin_ceilf",
		"__builtin_cosf", "__builtin_coshf", "__builtin_erff", "__builtin_erfcf",
		"__builtin_expf", "__builtin_exp2f", "__builtin_expm1f", "__builtin_fabsf",
		"__builtin_floorf", "__builtin_lgammaf", "__builtin_logf", "__builtin_log10f",
		"__builtin_log1pf", "__builtin_log2f", "__builtin_logbf", "__builtin_nearbyintf",
		"__builtin_rintf", "__builtin_roundf", "__builtin_sinf", "__builtin_sinhf",
		"__builtin_sqrtf", "__builtin_tanf", "__builtin_tanhf", "__builtin_tgammaf",
		"__builtin_truncf"
	};
	for (std::string_view name : unary_math_base) {
		register_extern_c_builtin(name, float_type, {float_type});
	}
	// MSVC <cmath> uses compiler intrinsics (__ceilf, __floor, ...) when
	// _HAS_CMATH_INTRINSICS is set. These are the same operations as the
	// __builtin_* names already registered above.
	for (std::string_view name : {"__ceilf", "__floorf", "__roundf", "__truncf"}) {
		register_extern_c_builtin(name, float_type, {float_type});
	}
	for (std::string_view name : {"__ceil", "__floor", "__round", "__trunc"}) {
		register_extern_c_builtin(name, double_type, {double_type});
	}
	register_extern_c_builtin("__copysignf", float_type, {float_type, float_type});
	register_extern_c_builtin("__copysign", double_type, {double_type, double_type});
	for (std::string_view name : {
		"__builtin_acos", "__builtin_acosh", "__builtin_asin", "__builtin_asinh",
		"__builtin_atan", "__builtin_atanh", "__builtin_cbrt", "__builtin_ceil",
		"__builtin_cos", "__builtin_cosh", "__builtin_erf", "__builtin_erfc",
		"__builtin_exp", "__builtin_exp2", "__builtin_expm1", "__builtin_fabs",
		"__builtin_floor", "__builtin_lgamma", "__builtin_log", "__builtin_log10",
		"__builtin_log1p", "__builtin_log2", "__builtin_logb", "__builtin_nearbyint",
		"__builtin_rint", "__builtin_round", "__builtin_sin", "__builtin_sinh",
		"__builtin_sqrt", "__builtin_tan", "__builtin_tanh", "__builtin_tgamma",
		"__builtin_trunc"
	}) {
		register_extern_c_builtin(name, double_type, {double_type});
	}
	for (std::string_view name : {
		"__builtin_acosl", "__builtin_acoshl", "__builtin_asinl", "__builtin_asinhl",
		"__builtin_atanl", "__builtin_atanhl", "__builtin_cbrtl", "__builtin_ceill",
		"__builtin_cosl", "__builtin_coshl", "__builtin_erfl", "__builtin_erfcl",
		"__builtin_expl", "__builtin_exp2l", "__builtin_expm1l", "__builtin_fabsl",
		"__builtin_floorl", "__builtin_lgammal", "__builtin_logl", "__builtin_log10l",
		"__builtin_log1pl", "__builtin_log2l", "__builtin_logbl", "__builtin_nearbyintl",
		"__builtin_rintl", "__builtin_roundl", "__builtin_sinl", "__builtin_sinhl",
		"__builtin_sqrtl", "__builtin_tanl", "__builtin_tanhl", "__builtin_tgammal",
		"__builtin_truncl"
	}) {
		register_extern_c_builtin(name, long_double_type, {long_double_type});
	}
	register_binary_float_builtins({
		"__builtin_atan2f", "__builtin_copysignf", "__builtin_fdimf",
		"__builtin_fmaxf", "__builtin_fminf", "__builtin_fmodf",
		"__builtin_hypotf", "__builtin_nextafterf", "__builtin_powf",
		"__builtin_remainderf"
	}, float_type);
	register_binary_float_builtins({
		"__builtin_atan2", "__builtin_copysign", "__builtin_fdim",
		"__builtin_fmax", "__builtin_fmin", "__builtin_fmod",
		"__builtin_hypot", "__builtin_nextafter", "__builtin_pow",
		"__builtin_remainder"
	}, double_type);
	register_binary_float_builtins({
		"__builtin_atan2l", "__builtin_copysignl", "__builtin_fdiml",
		"__builtin_fmaxl", "__builtin_fminl", "__builtin_fmodl",
		"__builtin_hypotl", "__builtin_nextafterl", "__builtin_powl",
		"__builtin_remainderl"
	}, long_double_type);
	register_extern_c_builtin("__builtin_fmaf", float_type, {float_type, float_type, float_type});
	register_extern_c_builtin("__builtin_fma", double_type, {double_type, double_type, double_type});
	register_extern_c_builtin("__builtin_fmal", long_double_type, {long_double_type, long_double_type, long_double_type});
	register_extern_c_builtin("__builtin_ilogbf", int_type, {float_type});
	register_extern_c_builtin("__builtin_ilogb", int_type, {double_type});
	register_extern_c_builtin("__builtin_ilogbl", int_type, {long_double_type});
	register_extern_c_builtin("__builtin_lrintf", long_type, {float_type});
	register_extern_c_builtin("__builtin_lrint", long_type, {double_type});
	register_extern_c_builtin("__builtin_lrintl", long_type, {long_double_type});
	register_extern_c_builtin("__builtin_lroundf", long_type, {float_type});
	register_extern_c_builtin("__builtin_lround", long_type, {double_type});
	register_extern_c_builtin("__builtin_lroundl", long_type, {long_double_type});
	register_extern_c_builtin("__builtin_llrintf", long_long_type, {float_type});
	register_extern_c_builtin("__builtin_llrint", long_long_type, {double_type});
	register_extern_c_builtin("__builtin_llrintl", long_long_type, {long_double_type});
	register_extern_c_builtin("__builtin_llroundf", long_long_type, {float_type});
	register_extern_c_builtin("__builtin_llround", long_long_type, {double_type});
	register_extern_c_builtin("__builtin_llroundl", long_long_type, {long_double_type});
	register_extern_c_builtin("__builtin_nexttowardf", float_type, {float_type, long_double_type});
	register_extern_c_builtin("__builtin_nexttoward", double_type, {double_type, long_double_type});
	register_extern_c_builtin("__builtin_nexttowardl", long_double_type, {long_double_type, long_double_type});
	register_extern_c_builtin("__builtin_scalblnf", float_type, {float_type, long_type});
	register_extern_c_builtin("__builtin_scalbln", double_type, {double_type, long_type});
	register_extern_c_builtin("__builtin_scalblnl", long_double_type, {long_double_type, long_type});
	register_extern_c_builtin("__builtin_scalbnf", float_type, {float_type, int_type});
	register_extern_c_builtin("__builtin_scalbn", double_type, {double_type, int_type});
	register_extern_c_builtin("__builtin_scalbnl", long_double_type, {long_double_type, int_type});
	register_extern_c_builtin("__builtin_frexpf", float_type, {float_type, int_ptr});
	register_extern_c_builtin("__builtin_frexp", double_type, {double_type, int_ptr});
	register_extern_c_builtin("__builtin_frexpl", long_double_type, {long_double_type, int_ptr});
	register_extern_c_builtin("__builtin_ldexpf", float_type, {float_type, int_type});
	register_extern_c_builtin("__builtin_ldexp", double_type, {double_type, int_type});
	register_extern_c_builtin("__builtin_ldexpl", long_double_type, {long_double_type, int_type});
	register_extern_c_builtin("__builtin_modff", float_type, {float_type, float_ptr});
	register_extern_c_builtin("__builtin_modf", double_type, {double_type, double_ptr});
	register_extern_c_builtin("__builtin_modfl", long_double_type, {long_double_type, long_double_ptr});
	register_extern_c_builtin("__builtin_remquof", float_type, {float_type, float_type, int_ptr});
	register_extern_c_builtin("__builtin_remquo", double_type, {double_type, double_type, int_ptr});
	register_extern_c_builtin("__builtin_remquol", long_double_type, {long_double_type, long_double_type, int_ptr});
	register_extern_c_builtin("__builtin_powif", float_type, {float_type, int_type});
	register_extern_c_builtin("__builtin_powi", double_type, {double_type, int_type});
	register_extern_c_builtin("__builtin_powil", long_double_type, {long_double_type, int_type});
	register_all_float_predicate_builtins({"__builtin_isfinite", "__builtin_isinf", "__builtin_isnan", "__builtin_isnormal", "__builtin_signbit"});
	register_all_float_binary_predicate_builtins({"__builtin_isgreater", "__builtin_isgreaterequal", "__builtin_isless", "__builtin_islessequal", "__builtin_islessgreater", "__builtin_isunordered"});
	register_fpclassify_builtins();

	// MSVC atomic headers rely on several barrier/interlocked intrinsics via macros
	// (for example _Compiler_barrier() -> _ReadWriteBarrier()).
	// Registering them here keeps semantic lookup stable even when intrin wrappers
	// are skipped by preprocessing or architecture guards.
	const ASTNode volatile_long_ptr = make_builtin_type(TypeCategory::Long, CVQualifier::Volatile, 1);
	const ASTNode const_volatile_short_ptr = make_builtin_type(TypeCategory::Short, CVQualifier::ConstVolatile, 1);
	const ASTNode const_volatile_int_ptr = make_builtin_type(TypeCategory::Int, CVQualifier::ConstVolatile, 1);
	const ASTNode const_volatile_long_long_ptr = make_builtin_type(TypeCategory::LongLong, CVQualifier::ConstVolatile, 1);
	const ASTNode const_volatile_char_ptr = make_builtin_type(TypeCategory::Char, CVQualifier::ConstVolatile, 1);
	const ASTNode volatile_short_ptr = make_builtin_type(TypeCategory::Short, CVQualifier::Volatile, 1);
	const ASTNode volatile_int_ptr = make_builtin_type(TypeCategory::Int, CVQualifier::Volatile, 1);
	const ASTNode volatile_long_long_ptr = make_builtin_type(TypeCategory::LongLong, CVQualifier::Volatile, 1);
	const ASTNode volatile_char_ptr = make_builtin_type(TypeCategory::Char, CVQualifier::Volatile, 1);
	const ASTNode short_type = make_builtin_type(TypeCategory::Short, CVQualifier::None, 0);
	const ASTNode char_type = make_builtin_type(TypeCategory::Char, CVQualifier::None, 0);
	const ASTNode long_long_ptr = make_builtin_type(TypeCategory::LongLong, CVQualifier::None, 1);
	const ASTNode unsigned_long_long_ptr = make_builtin_type(TypeCategory::UnsignedLongLong, CVQualifier::None, 1);
	const ASTNode unsigned_char_type = make_builtin_type(TypeCategory::UnsignedChar, CVQualifier::None, 0);
	register_extern_c_builtin("_ReadWriteBarrier", void_type, {});
	register_extern_c_builtin("_mm_pause", void_type, {});
	register_extern_c_builtin("_Memory_barrier", void_type, {});
	register_extern_c_builtin("_Memory_load_acquire_barrier", void_type, {});
	register_extern_c_builtin("_addcarry_u64", unsigned_char_type, {unsigned_char_type, unsigned_long_long_type, unsigned_long_long_type, unsigned_long_long_ptr});
	register_extern_c_builtin("_subborrow_u64", unsigned_char_type, {unsigned_char_type, unsigned_long_long_type, unsigned_long_long_type, unsigned_long_long_ptr});
	register_extern_c_builtin("_umul128", unsigned_long_long_type, {unsigned_long_long_type, unsigned_long_long_type, unsigned_long_long_ptr});
	register_extern_c_builtin("_udiv128", unsigned_long_long_type, {unsigned_long_long_type, unsigned_long_long_type, unsigned_long_long_type, unsigned_long_long_ptr});
	register_extern_c_builtin("_InterlockedIncrement", long_type, {volatile_long_ptr});
	register_extern_c_builtin("_InterlockedExchange", long_type, {volatile_long_ptr, long_type});
	register_extern_c_builtin("_InterlockedCompareExchange128", unsigned_char_type, {volatile_long_long_ptr, long_long_type, long_long_type, long_long_ptr});
	register_extern_c_builtin("_InterlockedCompareExchange128_nf", unsigned_char_type, {volatile_long_long_ptr, long_long_type, long_long_type, long_long_ptr});
	register_extern_c_builtin("__iso_volatile_load8", char_type, {const_volatile_char_ptr});
	register_extern_c_builtin("__iso_volatile_load16", short_type, {const_volatile_short_ptr});
	register_extern_c_builtin("__iso_volatile_load32", int_type, {const_volatile_int_ptr});
	register_extern_c_builtin("__iso_volatile_load64", long_long_type, {const_volatile_long_long_ptr});
	register_extern_c_builtin("__iso_volatile_store8", void_type, {volatile_char_ptr, char_type});
	register_extern_c_builtin("__iso_volatile_store16", void_type, {volatile_short_ptr, short_type});
	register_extern_c_builtin("__iso_volatile_store32", void_type, {volatile_int_ptr, int_type});
	register_extern_c_builtin("__iso_volatile_store64", void_type, {volatile_long_long_ptr, long_long_type});
	register_extern_c_builtin("__iso_volatile_store8", void_type, {const_volatile_char_ptr, char_type});
	register_extern_c_builtin("__iso_volatile_store16", void_type, {const_volatile_short_ptr, short_type});
	register_extern_c_builtin("__iso_volatile_store32", void_type, {const_volatile_int_ptr, int_type});
	register_extern_c_builtin("__iso_volatile_store64", void_type, {const_volatile_long_long_ptr, long_long_type});

	// Wide-character memory/string functions needed by char_traits<wchar_t>.
	// These are declared in <wchar.h>/<cwchar> but char_traits.h may use them
	// before those headers are explicitly included.
	const ASTNode wchar_t_ptr = make_builtin_type(TypeCategory::WChar, CVQualifier::None, 1);
	const ASTNode const_wchar_t_ptr = make_builtin_type(TypeCategory::WChar, CVQualifier::Const, 1);

	register_extern_c_builtin(
		"wmemcmp",
		make_builtin_type(TypeCategory::Int, CVQualifier::None, 0),
		{const_wchar_t_ptr, const_wchar_t_ptr, size_t_type});
	register_extern_c_builtin(
		"wmemchr",
		wchar_t_ptr,
		{wchar_t_ptr, make_builtin_type(TypeCategory::WChar, CVQualifier::None, 0), size_t_type});
	register_extern_c_builtin(
		"wmemchr",
		const_wchar_t_ptr,
		{const_wchar_t_ptr, make_builtin_type(TypeCategory::WChar, CVQualifier::None, 0), size_t_type});
	register_extern_c_builtin(
		"wmemcpy",
		wchar_t_ptr,
		{wchar_t_ptr, const_wchar_t_ptr, size_t_type});
	register_extern_c_builtin(
		"wmemmove",
		wchar_t_ptr,
		{wchar_t_ptr, const_wchar_t_ptr, size_t_type});
	register_extern_c_builtin(
		"wmemset",
		wchar_t_ptr,
		{wchar_t_ptr, make_builtin_type(TypeCategory::WChar, CVQualifier::None, 0), size_t_type});
	register_extern_c_builtin(
		"wcslen",
		size_t_type,
		{const_wchar_t_ptr});

	// Register std::terminate - no pre-computed mangled name, will be mangled with namespace context
	// Note: Forward declarations inside functions don't capture namespace context,
	// so we register it globally without explicit mangling
	register_no_param_builtin("terminate", TypeCategory::Void);
}
