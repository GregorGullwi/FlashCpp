#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "CanonicalTypeAdapter.h"
#include "DeclarationBuilder.h"
#include "FrontendContext.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "ParserTemplateClassShared.h"
#include "TemplateExpressionEquivalence.h"
#include "TemplateFunctionSignatureShape.h"
#include "TypeTraitEvaluator.h"

namespace {

// Canonical pattern TypeIds describe argument types but omit pack expansion
// markers, requires-clauses, and parameter concept constraints. Give each
// declaration a stable structural identity so valid partials that normalize to
// the same argument pattern do not share one parameter environment. A shape
// that cannot be identified fails closed instead of publishing a partial key.
bool appendConstraintArgumentIdentity(
	StringBuilder& identity,
	const ASTNode& argument,
	std::span<const TemplateParameterNode> parameters,
	TemplateDeclId primary) {
	if (argument.is<TypeSpecifierNode>()) {
		const TypeSpecifierNode& type = argument.as<TypeSpecifierNode>();
		const bool dependent = typeSpecStillUsesDependentPlaceholder(type) || type.has_template_parameter_identity() || type.has_template_parameter_decl();
		FrontendContext& front_end = requireFrontendContext();
		const std::optional<TypeId> imported = tryImportCanonicalPartialTypePattern(
			front_end.canonicalTypes(), front_end.scratchArena(), primary, parameters, type, dependent);
		if (!imported.has_value()) {
			return false;
		}
		identity.append("T").append(static_cast<int64_t>(imported->value));
		return true;
	}
	if (const IdentifierNode* identifier = tryGetIdentifier(argument)) {
		for (size_t index = 0; index < parameters.size(); ++index) {
			if (parameters[index].name() == identifier->name()) {
				identity.append("param").append(static_cast<int64_t>(index));
				return true;
			}
		}
		identity.append(identifier->name());
		return true;
	}
	if (const QualifiedIdentifierNode* qualified = tryGetNode<QualifiedIdentifierNode>(argument)) {
		identity.append(qualified->name());
		return true;
	}
	try {
		identity.append(static_cast<int64_t>(FlashCpp::hashDependentExpressionIdentity(argument)));
		return true;
	} catch (const InternalError&) {
		return false;
	}
}

std::optional<StringHandle> partialPatternDeclarationIdentity(
	std::span<const TemplateParameterNode> parameters,
	std::span<const TemplateTypeArg> arguments,
	const ASTNode* requires_clause,
	TemplateDeclId primary) {
	bool has_constraint = false;
	for (const TemplateParameterNode& parameter : parameters) {
		if (parameter.has_concept_constraint()) {
			has_constraint = true;
			break;
		}
	}
	bool has_pack_argument = false;
	bool has_signature_pack = false;
	for (const TemplateTypeArg& argument : arguments) {
		has_pack_argument |= argument.is_pack;
		if (!argument.hasFunctionSignature()) continue;
		for (const FunctionType& parameter : argument.functionSignature().parameter_types()) {
			has_signature_pack |= parameter.is_pack_expansion && parameter.template_parameter_name.isValid();
		}
	}
	if (!has_constraint && !has_pack_argument && !has_signature_pack && requires_clause == nullptr) {
		return StringHandle{};
	}
	StringBuilder identity;
	identity.append("P").append(static_cast<int64_t>(parameters.size())).append(";");
	for (size_t index = 0; index < parameters.size(); ++index) {
		const TemplateParameterNode& parameter = parameters[index];
		identity.append(static_cast<int64_t>(index))
			.append(":")
			.append(static_cast<int64_t>(parameter.kind()))
			.append(parameter.is_variadic() ? "V:" : "N:");
		if (!parameter.has_concept_constraint()) {
			identity.append("U;");
			continue;
		}
		identity.append("C:").append(parameter.concept_constraint()).append("(");
		for (const ASTNode& argument : parameter.concept_args()) {
			if (!appendConstraintArgumentIdentity(identity, argument, parameters, primary)) {
				identity.reset();
				return std::nullopt;
			}
			identity.append(",");
		}
		identity.append(");");
	}
	identity.append("A").append(static_cast<int64_t>(arguments.size())).append(";");
	for (const TemplateTypeArg& argument : arguments) {
		identity.append(argument.is_pack ? "P;" : "S;");
	}
	// [temp.variadic]/1: a callable's parameter pack is part of the pattern's
	// identity even though the canonical Function node holds one placeholder.
	for (size_t argument_index = 0; argument_index < arguments.size(); ++argument_index) {
		if (!arguments[argument_index].hasFunctionSignature()) continue;
		bool emitted = false;
		for (const FunctionType& parameter : arguments[argument_index].functionSignature().parameter_types()) {
			if (!parameter.is_pack_expansion || !parameter.template_parameter_name.isValid()) continue;
			size_t parameter_index = parameters.size();
			for (size_t candidate = 0; candidate < parameters.size(); ++candidate) {
				if (parameters[candidate].nameHandle() == parameter.template_parameter_name) {
					parameter_index = candidate;
					break;
				}
			}
			if (parameter_index == parameters.size() || !parameters[parameter_index].is_variadic()) {
				identity.reset();
				return std::nullopt;
			}
			if (!emitted) {
				identity.append("F").append(static_cast<int64_t>(argument_index)).append(":");
				emitted = true;
			}
			identity.append(static_cast<int64_t>(parameter_index)).append(",");
		}
		if (emitted) {
			identity.append(";");
		}
	}
	if (requires_clause != nullptr) {
		if (!requires_clause->is<RequiresClauseNode>()) {
			identity.reset();
			return std::nullopt;
		}
		const ASTNode& constraint_expr = requires_clause->as<RequiresClauseNode>().constraint_expr();
		try {
			identity.append("R").append(static_cast<int64_t>(FlashCpp::hashDependentExpressionIdentity(constraint_expr))).append(";");
		} catch (const InternalError&) {
			identity.reset();
			return std::nullopt;
		}
	}
	return StringTable::getOrInternStringHandle(identity);
}

// Publish TemplateDeclId for a primary member class template when its immediate
// enclosing class has a published EntityId, or is itself a published class
// template. A member class template nested directly in another member class
// template composes the same owner chain one level deeper: the enclosing
// pattern's published TemplateDeclId owns the child. Named nested classes in a
// primary class-template pattern publish EntityIds under their enclosing
// TemplateDeclId, so their direct member templates use the nested class
// identity. Spelling is a lookup key only and is never TypeId identity.
std::optional<TemplateDeclId> tryPublishMemberPrimaryClassTemplate(
	StructDeclarationNode& enclosing,
	StructDeclarationNode& member,
	StringHandle simple_name,
	TemplateDeclId enclosing_template_decl) {
	if (!simple_name.isValid()) {
		return std::nullopt;
	}
	OwnerId owner{};
	if (enclosing.has_entity_id()) {
		owner = ownerIdFromClassEntity(enclosing.entity_id());
	} else if (enclosing.has_template_decl_id() &&
		enclosing.template_decl_id() == enclosing_template_decl) {
		owner = ownerIdFromTemplateDecl(enclosing_template_decl);
	}
	if (!owner) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const TemplateDeclId template_decl =
		front_end.templateDecls().publishPrimaryClassTemplate(owner, simple_name);
	member.set_template_decl_id(template_decl);
	return template_decl;
}

// Mirror unscoped enum enumerators declared in a class template into the same
// member stores used by static data members. C++ makes those enumerators visible
// through class qualification (for example `trait<T>::__value`), and libstdc++
// uses that pattern in trait defaults such as `__promote<T, trait<T>::__value>`.
// `struct_ref` is the template AST shape that will be replayed during
// instantiation; `struct_info`, when non-null, is the currently-owned type-info
// object for immediate semantic lookup. It is null only for callers that parse
// and register a reusable AST pattern before a concrete StructTypeInfo exists.
void addUnscopedEnumEnumeratorsAsStaticMembers(
	StructDeclarationNode& struct_ref,
	StructTypeInfo* struct_info,
	const EnumDeclarationNode& enum_decl,
	AccessSpecifier access) {
	if (enum_decl.is_scoped()) {
		return;
	}

	const TypeInfo* enum_type = tryGetTypeInfo(enum_decl.type_index());
	const EnumTypeInfo* enum_info = enum_type ? enum_type->getEnumInfo() : nullptr;
	if (!enum_info) {
		return;
	}

	const size_t enum_size = toSizeT(enum_info->sizeInBytes());
	// Enum alignment follows the underlying integral type size in the current
	// layout model, matching how nested enum TypeInfo reports its storage size.
	const size_t enum_alignment = enum_size;
	for (const ASTNode& enumerator_node : enum_decl.enumerators()) {
		if (!enumerator_node.is<EnumeratorNode>()) {
			continue;
		}

		const EnumeratorNode& enumerator = enumerator_node.as<EnumeratorNode>();
		const StringHandle enumerator_name = enumerator.name_token().handle();
		const TypeIndex enum_type_index = enum_decl.type_index();
		std::optional<ASTNode> initializer = enumerator.value();

		struct_ref.addStaticMember(
			enumerator_name,
			enum_type_index,
			enum_size,
			enum_alignment,
			access,
			initializer,
			CVQualifier::None,
			ReferenceQualifier::None,
			/* ptr_depth */ 0,
			/* is_array */ false,
			/* array_dimensions */ std::span<const size_t>{},
			/* declaration */ std::nullopt,
			/* initializer_position */ std::nullopt,
			/* is_constexpr */ true);
		if (struct_info != nullptr) {
			struct_info->addStaticMember(
				enumerator_name,
				enum_type_index,
				enum_size,
				enum_alignment,
				access,
				initializer,
				CVQualifier::None,
				ReferenceQualifier::None,
				/* ptr_depth */ 0,
				/* is_array */ false,
				/* array_dimensions */ std::span<const size_t>{},
				/* declaration */ std::nullopt,
				/* initializer_position */ std::nullopt,
				/* is_constexpr */ true);
		}
	}
}

} // namespace

// Resolve the owner chain of a qualified member template spelling to the
// published owner of its primary. A non-template class owns members through
// its EntityId. An instantiated class-template specialization points at its
// primary pattern, whose published TemplateDeclId owns direct members. The
// owner spelling is a type-system lookup key only; every miss returns nullopt
// and callers fall back to the registry lookup fail-closed. Shared by class-,
// alias-, and variable-template identity-chain resolution and the instance-key
// stems.
std::optional<OwnerId> Parser::resolveOwnerChainClassOwner(std::string_view owner_chain) {
	const TypeInfo* owner_type_info = findTypeByName(
		StringTable::getOrInternStringHandle(owner_chain));
	if (owner_type_info != nullptr && owner_type_info->isStruct()) {
		const StructTypeInfo* owner_struct = owner_type_info->getStructInfo();
		if (owner_struct == nullptr || owner_struct->declaration_node == nullptr) {
			return std::nullopt;
		}
		const StructDeclarationNode& owner_declaration =
			*owner_struct->declaration_node;
		if (owner_declaration.has_entity_id()) {
			return ownerIdFromClassEntity(owner_declaration.entity_id());
		}
		const StructDeclarationNode* primary_pattern =
			owner_declaration.injected_class_pattern_declaration();
		if (primary_pattern != nullptr && primary_pattern->has_template_decl_id() &&
			!primary_pattern->is_nested()) {
			return ownerIdFromTemplateDecl(primary_pattern->template_decl_id());
		}
	}

	// Primary class templates have no TypeInfo until a specialization is
	// materialized. Their registered pattern is a spelling lookup key only; the
	// published TemplateDeclId is the owner identity for direct members.
	const std::optional<ASTNode> owner_pattern =
		gTemplateRegistry.lookupTemplate(owner_chain);
	if (!owner_pattern.has_value() ||
		!owner_pattern->is<TemplateClassDeclarationNode>()) {
		return std::nullopt;
	}
	const TemplateClassDeclarationNode& primary =
		owner_pattern->as<TemplateClassDeclarationNode>();
	if (!primary.has_template_decl_id() || primary.class_decl_node().is_nested()) {
		return std::nullopt;
	}
	return ownerIdFromTemplateDecl(primary.template_decl_id());
}

void Parser::synthesize_implicit_copy_constructor_if_needed(
	StructTypeInfo& struct_info,
	TypeIndex self_type_index,
	const TypeInfo& self_type_info,
	StringHandle instantiated_name) {
	// Instantiated members are registered by now, so a cloned defaulted copy
	// must be rechecked against the substituted subobjects: the pattern itself
	// can carry a dependent member whose copy deletion was undecidable there.
	markDefaultedCopyConstructorsDeleted(struct_info);
	if (!struct_info.hasAnyConstructor()) {
		return;
	}
	(void)synthesizeImplicitCopyConstructor(struct_info, self_type_index, self_type_info, instantiated_name);
}

void Parser::createImplicitCopyAssignmentOperator(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
	TypeIndex self_type_index, int size_in_bits, StringHandle qualified_struct_name, const Token& name_token) {
	ASTNode return_type_node = emplace_node<TypeSpecifierNode>(self_type_index.withCategory(TypeCategory::Struct), size_in_bits, name_token,
		CVQualifier::None, ReferenceQualifier::LValueReference);
	Token operator_name_token(Token::Type::Identifier, "operator="sv, name_token.line(), name_token.column(), name_token.file_index());
	ASTNode operator_decl_node = emplace_node<DeclarationNode>(return_type_node, operator_name_token);
	ASTNode func_node = emplace_node<FunctionDeclarationNode>(operator_decl_node.as<DeclarationNode>(), qualified_struct_name);
	FunctionDeclarationNode& func_ref = func_node.as<FunctionDeclarationNode>();
	func_ref.set_access_owner_type_index(self_type_index.withCategory(TypeCategory::Struct));
	func_ref.set_namespace_handle(struct_info.namespace_handle);
	ASTNode param_type_node = emplace_node<TypeSpecifierNode>(self_type_index.withCategory(TypeCategory::Struct), size_in_bits, name_token,
		CVQualifier::Const, ReferenceQualifier::LValueReference);
	Token param_token(Token::Type::Identifier, "other"sv, 0, 0, 0);
	func_ref.add_parameter_node(emplace_node<DeclarationNode>(param_type_node, param_token));
	func_ref.set_definition(emplace_node<BlockNode>());
	finalize_function_after_definition(func_ref);
	func_ref.set_is_implicit(true);
	struct_info.addOperatorOverload(OverloadableOperator::CopyAssign, func_node, AccessSpecifier::Public);
	if (struct_ref) {
		struct_ref->add_operator_overload(OverloadableOperator::CopyAssign, func_node, AccessSpecifier::Public);
	}
}

void Parser::createImplicitMoveAssignmentOperator(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
	TypeIndex self_type_index, int size_in_bits, StringHandle qualified_struct_name, const Token& name_token) {
	ASTNode return_type_node = emplace_node<TypeSpecifierNode>(self_type_index.withCategory(TypeCategory::Struct), size_in_bits, name_token,
		CVQualifier::None, ReferenceQualifier::LValueReference);
	Token operator_name_token(Token::Type::Identifier, "operator="sv, name_token.line(), name_token.column(), name_token.file_index());
	ASTNode operator_decl_node = emplace_node<DeclarationNode>(return_type_node, operator_name_token);
	ASTNode func_node = emplace_node<FunctionDeclarationNode>(operator_decl_node.as<DeclarationNode>(), qualified_struct_name);
	FunctionDeclarationNode& func_ref = func_node.as<FunctionDeclarationNode>();
	func_ref.set_access_owner_type_index(self_type_index.withCategory(TypeCategory::Struct));
	func_ref.set_namespace_handle(struct_info.namespace_handle);
	ASTNode param_type_node = emplace_node<TypeSpecifierNode>(self_type_index.withCategory(TypeCategory::Struct), size_in_bits, name_token,
		CVQualifier::None, ReferenceQualifier::RValueReference);
	Token param_token(Token::Type::Identifier, "other"sv, 0, 0, 0);
	func_ref.add_parameter_node(emplace_node<DeclarationNode>(param_type_node, param_token));
	func_ref.set_definition(emplace_node<BlockNode>());
	finalize_function_after_definition(func_ref);
	func_ref.set_is_implicit(true);
	struct_info.addOperatorOverload(OverloadableOperator::MoveAssign, func_node, AccessSpecifier::Public);
	if (struct_ref) {
		struct_ref->add_operator_overload(OverloadableOperator::MoveAssign, func_node, AccessSpecifier::Public);
	}
}

bool Parser::synthesize_implicit_assignment_operators_if_needed(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
	TypeIndex self_type_index, const TypeInfo& self_type_info, StringHandle instantiated_name) {
	if (struct_info.findCopyAssignmentOperator(true) || struct_info.findMoveAssignmentOperator(true) || struct_info.isCopyAssignmentDeleted() ||
		struct_info.isMoveAssignmentDeleted()) {
		return false;
	}
	TypeIndex effective_type_index = self_type_index;
	if (!effective_type_index.is_valid()) {
		effective_type_index = self_type_info.registeredTypeIndex();
	}
	if (!effective_type_index.is_valid()) {
		return false;
	}
	int size_in_bits = static_cast<int>(struct_info.sizeInBits().value);
	if (size_in_bits == 0 && self_type_info.hasStoredSize()) {
		size_in_bits = static_cast<int>(self_type_info.sizeInBits().value);
	}
	if (size_in_bits == 0) {
		size_in_bits = get_type_size_bits(TypeCategory::FunctionPointer);
	}
	const bool has_user_copy_assign = struct_info.findCopyAssignmentOperator(false) != nullptr;
	const bool has_user_move_assign = struct_info.findMoveAssignmentOperator(false) != nullptr;
	const bool has_user_copy_ctor = struct_info.findCopyConstructor(false) != nullptr;
	const bool has_user_move_ctor = struct_info.findMoveConstructor(false) != nullptr;
	const bool has_user_destructor = struct_info.hasUserDefinedDestructor();
	const Token name_token(Token::Type::Identifier, StringTable::getStringView(instantiated_name), 0, 0, 0);
	bool added_assignment = false;
	if (!has_user_copy_assign && !has_user_move_assign && !has_user_move_ctor && !has_user_destructor) {
		createImplicitCopyAssignmentOperator(struct_info, struct_ref, effective_type_index, size_in_bits, instantiated_name, name_token);
		added_assignment = true;
	}
	if (!has_user_copy_ctor && !has_user_move_ctor && !has_user_copy_assign && !has_user_move_assign && !has_user_destructor) {
		createImplicitMoveAssignmentOperator(struct_info, struct_ref, effective_type_index, size_in_bits, instantiated_name, name_token);
		added_assignment = true;
	}
	return added_assignment;
}

ParseResult Parser::parse_bitfield_width(std::optional<size_t>& out_width, std::optional<ASTNode>* out_expr) {
	if (peek() != ":"_tok) {
		return ParseResult::success();
	}

	advance(); // consume ':'
	auto width_result = parse_expression(4, ExpressionContext::Normal); // Stop before assignment operators.
	if (width_result.is_error()) {
		return width_result;
	}
	if (width_result.node().has_value()) {
		ConstExpr::EvaluationContext ctx(gSymbolTable, *this);
		auto eval_result = ConstExpr::Evaluator::evaluate(*width_result.node(), ctx);
		if (!eval_result.success() || eval_result.as_int() < 0) {
			// If caller wants deferred evaluation and the expression is not a plain literal,
			// defer it (e.g., template non-type parameter).
			if (out_expr != nullptr) {
				*out_expr = *width_result.node();
				return ParseResult::success();
			}
			return ParseResult::error("Bitfield width must be a non-negative integral constant expression", peek_info());
		}
		out_width = static_cast<size_t>(eval_result.as_int());
	}
	return ParseResult::success();
}

bool Parser::instantiateNamedMemberExplicitInstantiation(
	std::string_view owner_name,
	std::string_view member_name,
	std::span<const TemplateTypeArg> owner_template_args,
	std::span<const TypeSpecifierNode> param_types) {
	std::string_view canonical_owner = owner_name;
	if (std::optional<ASTNode> instantiated =
			instantiateLazyMemberForCanonicalOwner(canonical_owner, member_name, owner_template_args);
		instantiated.has_value()) {
		if (!instantiated->is<FunctionDeclarationNode>() || param_types.empty()) {
			return true;
		}
		const FunctionDeclarationNode& func = instantiated->as<FunctionDeclarationNode>();
		return func.parameter_nodes().size() == param_types.size();
	}

	std::string_view instantiated_name = canonical_owner;
	if (!owner_template_args.empty()) {
		auto instance = try_instantiate_class_template(owner_name, owner_template_args, false);
		if (instantiated_name.empty() && instance.name().isValid()) {
			instantiated_name = instance.name().view();
		}
	}
	if (instantiated_name.empty() && !owner_template_args.empty()) {
		instantiated_name = get_instantiated_class_name(owner_name, owner_template_args);
	}
	if (instantiated_name.empty()) {
		instantiated_name = owner_name;
	}

	auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return false;
	}
	StructTypeInfo* struct_info = type_it->second->getStructInfo();
	if (struct_info == nullptr) {
		return false;
	}
	StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);
	for (const StructMemberFunction& member : struct_info->member_functions) {
		if (member.name != member_handle) {
			continue;
		}
		if (member.function_decl.is<FunctionDeclarationNode>() && !param_types.empty()) {
			const FunctionDeclarationNode& func = member.function_decl.as<FunctionDeclarationNode>();
			if (func.parameter_nodes().size() != param_types.size()) {
				continue;
			}
		}
		return true;
	}
	return false;
}

ParseResult Parser::parse_explicit_function_or_member_instantiation(bool is_extern) {
	ParseResult type_result = parse_type_specifier();
	if (type_result.is_error()) {
		return type_result;
	}
	if (!type_result.node().has_value() || !type_result.node()->is<TypeSpecifierNode>()) {
		return ParseResult::error("Expected return type in explicit instantiation", peek_info());
	}
	TypeSpecifierNode return_type = type_result.node()->as<TypeSpecifierNode>();
	consume_pointer_ref_modifiers(return_type);

	struct NameComponent {
		Token name;
		std::optional<TemplateArgumentVector> template_args;
	};
	std::vector<NameComponent> components;
	if (peek().is_eof() || peek_info().type() != Token::Type::Identifier) {
		return ParseResult::error("Expected identifier in explicit instantiation", peek_info());
	}

	while (true) {
		Token name_token = peek_info();
		advance();
		std::optional<TemplateArgumentVector> template_args;
		if (peek() == "<"_tok) {
			template_args = parse_explicit_template_arguments();
			if (!template_args.has_value()) {
				return ParseResult::error(
					"Failed to parse template arguments in explicit instantiation",
					current_token_);
			}
		}
		components.push_back({name_token, std::move(template_args)});
		if (peek() != "::"_tok) {
			break;
		}
		advance();
		if (peek().is_eof() || peek_info().type() != Token::Type::Identifier) {
			return ParseResult::error("Expected identifier after '::' in explicit instantiation", peek_info());
		}
	}

	if (peek() != "("_tok) {
		return ParseResult::error("Expected '(' after explicit instantiation name", peek_info());
	}
	FlashCpp::ParsedParameterList params;
	ParseResult param_result = parse_parameter_list(params, CallingConvention::Default);
	if (param_result.is_error()) {
		return param_result;
	}

	FlashCpp::MemberQualifiers member_quals;
	skip_function_trailing_specifiers(member_quals);
	if (!consume(";"_tok)) {
		return ParseResult::error("Expected ';' after explicit template instantiation", current_token_);
	}

	if (is_extern) {
		FLASH_LOG(Templates, Trace, "Extern template function declaration (suppresses implicit instantiation)");
		return ParseResult::success();
	}

	std::vector<TypeSpecifierNode> param_types;
	param_types.reserve(params.parameters.size());
	for (const ASTNode& param : params.parameters) {
		if (!param.is<DeclarationNode>()) {
			continue;
		}
		param_types.push_back(param.as<DeclarationNode>().type_specifier_node());
	}

	const NameComponent& last = components.back();
	auto instantiate_free_function = [&](std::string_view function_name) -> bool {
		std::optional<ASTNode> instantiated;
		// Prefer the call-compatible instantiation when a parameter list is
		// present so `bump(40)` and `template int bump<int>(int);` share one
		// symbol. The explicit-args materialization path uses a different
		// identifier token (`bump$...`) that ordinary calls do not.
		if (!param_types.empty()) {
			instantiated = try_instantiate_template(function_name, param_types);
		}
		if (!instantiated.has_value() && last.template_args.has_value()) {
			instantiated = try_instantiate_template_explicit(
				function_name,
				*last.template_args,
				param_types);
		}
		return instantiated.has_value();
	};

	if (components.size() == 1) {
		if (!instantiate_free_function(last.name.value())) {
			const std::string message = std::string(StringBuilder()
				.append("Could not explicitly instantiate function template '")
				.append(last.name.value())
				.append("'")
				.commit());
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::ExplicitInstantiationMissingPrimaryTemplate,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(last.name),
				message,
				{});
		}
		return ParseResult::success();
	}

	bool owner_is_class_template = false;
	for (size_t i = 0; i + 1 < components.size(); ++i) {
		if (components[i].template_args.has_value()) {
			owner_is_class_template = true;
			break;
		}
	}

	if (owner_is_class_template) {
		StringBuilder owner_builder;
		std::optional<TemplateArgumentVector> owner_args;
		for (size_t i = 0; i + 1 < components.size(); ++i) {
			if (i != 0) {
				owner_builder.append("::");
			}
			owner_builder.append(components[i].name.value());
			if (components[i].template_args.has_value()) {
				owner_args = components[i].template_args;
			}
		}
		StringHandle owner_handle = StringTable::getOrInternStringHandle(owner_builder.commit());
		std::string_view owner_name = StringTable::getStringView(owner_handle);
		bool instantiated_member = false;
		if (last.template_args.has_value()) {
			if (try_instantiate_member_function_template_explicit(owner_name, last.name.value(), *last.template_args, std::nullopt).has_value()) {
				instantiated_member = true;
			}
		}
		if (!instantiated_member && owner_args.has_value()) {
			instantiated_member = instantiateNamedMemberExplicitInstantiation(
				owner_name,
				last.name.value(),
				*owner_args,
				param_types);
		}
		if (!instantiated_member) {
			const std::string message = std::string(StringBuilder()
				.append("Could not explicitly instantiate member '")
				.append(last.name.value())
				.append("'")
				.commit());
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::ExplicitInstantiationMissingPrimaryTemplate,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(last.name),
				message,
				{});
		}
		return ParseResult::success();
	}

	StringBuilder qualified_name_builder;
	for (size_t i = 0; i < components.size(); ++i) {
		if (i != 0) {
			qualified_name_builder.append("::");
		}
		qualified_name_builder.append(components[i].name.value());
	}
	StringHandle qualified_handle = StringTable::getOrInternStringHandle(qualified_name_builder.commit());
	if (!instantiate_free_function(StringTable::getStringView(qualified_handle))) {
		const std::string message = std::string(StringBuilder()
			.append("Could not explicitly instantiate function template '")
			.append(StringTable::getStringView(qualified_handle))
			.append("'")
			.commit());
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::ExplicitInstantiationMissingPrimaryTemplate,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(last.name),
			message,
			{});
	}
	return ParseResult::success();
}

// Parse template declaration: template<typename T> ...
// Also handles explicit template instantiation: template void Func<int>(); or template class Container<int>;
ParseResult Parser::parse_template_declaration() {
	return parse_template_declaration_impl(ExternTemplateDeclarationKind::Normal);
}

ParseResult Parser::parse_extern_template_declaration() {
	return parse_template_declaration_impl(ExternTemplateDeclarationKind::Extern);
}

ParseResult Parser::parse_template_declaration_impl(ExternTemplateDeclarationKind declaration_kind) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(TemplateDeclaration);
#endif
	ScopedTokenPosition saved_position(*this);

	// Consume 'template' keyword
	if (!consume("template"_tok)) {
		return ParseResult::error("Expected 'template' keyword", peek_info());
	}

	// Check if this is an explicit template instantiation (no '<' after 'template')
	// Syntax: template class Container<int>;           // Explicit instantiation definition
	//         extern template class Container<int>;    // Explicit instantiation declaration
	//         template void Container<int>::set(int);  // Explicit member function instantiation
	if (peek() != "<"_tok) {
		// Check if this is an extern declaration (suppresses implicit instantiation)
		bool is_extern = declaration_kind == ExternTemplateDeclarationKind::Extern;
		if (peek() == "extern"_tok) {
			if (is_extern) {
				return ParseResult::error("Unexpected duplicate 'extern' before template declaration", peek_info());
			}
			is_extern = true;
			advance(); // consume 'extern'

			// Re-check that we still have 'template'
			if (peek() != "template"_tok) {
				return ParseResult::error("Expected 'template' after 'extern'", current_token_);
			}
			advance(); // consume second 'template'
		}

		// Now peek at what type of explicit instantiation this is
		if (peek().is_eof()) {
			return ParseResult::error("Unexpected end after 'template' keyword", current_token_);
		}

		std::string_view next_token = peek_info().value();

		// Handle: template class/struct Name<Args>;
		if (next_token == "class" || next_token == "struct") {
			advance(); // consume 'class' or 'struct'

			// Parse the template name and arguments
			if (peek().is_eof()) {
				return ParseResult::error("Expected template name after 'template class'", current_token_);
			}

			Token name_token = peek_info();
			advance(); // consume template name

			// Handle namespace-qualified names (e.g., __cxx11::numpunct)
			while (peek() == "::"_tok) {
				advance(); // consume '::'
				if (peek().is_eof()) {
					return ParseResult::error("Expected identifier after '::'", current_token_);
				}
				name_token = peek_info();
				advance(); // consume next identifier
			}

			// Parse template arguments: Name<Args>
			std::optional<TemplateArgumentVector> template_args;
			if (peek() == "<"_tok) {
				template_args = parse_explicit_template_arguments();
				if (!template_args.has_value()) {
					return ParseResult::error("Failed to parse template arguments in explicit instantiation", current_token_);
				}
			}

			// Expect ';'
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after explicit template instantiation", current_token_);
			}

			// For explicit instantiation DEFINITION (not extern), force instantiation even in lazy mode
			if (!is_extern && template_args.has_value()) {
				FLASH_LOG(Templates, Debug, "Explicit template instantiation: ", name_token.value());

				// Try to instantiate the class template with force_eager=true
				auto instantiated = try_instantiate_class_template(name_token.value(), *template_args, true);
				if (instantiated.declaration) {
					registerAndNormalizeLateMaterializedTopLevelNode(*instantiated.declaration);
				} else if (instantiated.typeInfo() == nullptr) {
					const std::string message = "Could not explicitly instantiate template '" + std::string(name_token.value()) + "'";
					throw makeStructuredCompileError(
						context_.diagnostics(),
						DiagnosticId::ExplicitInstantiationNonClassTemplate,
						DiagnosticSeverity::Error,
						SourceLocation::fromToken(name_token),
						message,
						{});
				}
			} else if (is_extern) {
				// extern template - suppresses implicit instantiation
				// For now, we just note it (could be used to optimize away redundant instantiations)
				FLASH_LOG(Templates, Trace, "Extern template declaration (suppresses implicit instantiation): ", name_token.value());
			}

			return saved_position.success();
		}

		// template void foo<int>();
		// template void Container<int>::set(int);
		return saved_position.propagate(parse_explicit_function_or_member_instantiation(is_extern));
	}

	// Expect '<' to start template parameter list
	// Note: '<' is an operator, not a punctuator
	advance(); // consume '<'

	// Check if this is a template specialization (template<>)
	bool is_specialization = false;
	if (peek() == ">"_tok) {
		is_specialization = true;
		advance(); // consume '>'
	}

	// Parse template parameter list (unless it's a specialization)
	TemplateParameterVector template_param_nodes;
	TemplateParameterMetadata template_param_metadata;
	if (!is_specialization) {
		auto param_list_result = parse_template_parameter_list(template_param_nodes);
		if (param_list_result.is_error()) {
			return param_list_result;
		}

		// Expect '>' to end template parameter list
		// Note: '>' is an operator, not a punctuator
		if (peek() != ">"_tok) {
			return ParseResult::error("Expected '>' after template parameter list", current_token_);
		}
		advance(); // consume '>'
	}

	// Check if this is a nested template specialization (for template member functions of template classes)
	// Pattern: template<> template<> ReturnType ClassName<Args>::FunctionName<Args>(...)
	if (is_specialization && peek() == "template"_tok) {

		// Recursively parse the inner template<>
		// This handles: template<> template<> int Processor<int>::process<SmallStruct>(...)
		auto inner_result = parse_template_declaration();
		if (inner_result.is_error()) {
			return inner_result;
		}

		// The inner parse_template_declaration handles the rest, so we're done
		return saved_position.success();
	}

	// Now parse what comes after the template parameter list
	// We support function templates and class templates

	// Add template parameters to the type system temporarily using RAII scope guard (Phase 6)
	// This allows them to be used in the function body or class members
	FlashCpp::TemplateParameterScope template_scope;
	template_param_metadata = registerTemplateParametersInScope(template_param_nodes, template_scope);
	const TemplateParamNameVector& template_param_names = template_param_metadata.names;

	// Set the flag to enable fold expression parsing if we have parameter packs
	bool saved_has_packs = has_parameter_packs_;
	has_parameter_packs_ = template_param_metadata.has_packs;

	// Set template parameter context EARLY, before any code that might call parse_type_specifier()
	// This includes variable template detection below which needs to recognize template params
	// like _Int in return types: typename tuple_element<_Int, pair<_Tp1, _Tp2>>::type&
	setCurrentTemplateParameters(
		template_param_metadata.names,
		template_param_metadata.kinds,
		template_param_metadata.non_type_categories);
	FlashCpp::TemplateDepthGuard guard_template_depth(parsing_template_depth_);

	// Check if this is a nested template (member function template of a class template)
	// Pattern: template<typename T> template<typename U> ReturnType Class<T>::method(U u) { ... }
	// At this point, outer template params are registered, so the inner parse can see them.
	if (peek() == "template"_tok) {
		// Helper to clean up template state before early returns from this block.
		// parsing_template_depth_, current_template_param_names_, and has_parameter_packs_
		// were set above and would normally be cleaned up at end-of-function (~line 3805).
		auto cleanup_template_state = [this, saved_has_packs]() {
			clearCurrentTemplateParameters();
			has_parameter_packs_ = saved_has_packs;
		};

		auto inner_saved = save_token_position();
		advance(); // consume inner 'template'
		if (peek() == "<"_tok) {
			advance(); // consume '<'

			// Parse inner template parameters
			TemplateParameterVector inner_template_params;
			auto inner_param_result = parse_template_parameter_list(inner_template_params);
			if (inner_param_result.is_error()) {
				// Fallback: skip the rest (for standard headers that use unsupported features)
				restore_token_position(inner_saved);
				advance(); // re-consume 'template'
				skip_template_arguments();
				while (!peek().is_eof()) {
					if (peek() == "{"_tok) {
						skip_balanced_braces();
						cleanup_template_state();
						return saved_position.success();
					} else if (peek() == ";"_tok) {
						advance();
						cleanup_template_state();
						return saved_position.success();
					} else if (peek() == "("_tok) {
						skip_balanced_parens();
					} else {
						advance();
					}
				}
				cleanup_template_state();
				return saved_position.success();
			}

			if (peek() != ">"_tok) {
				// Failed to parse inner template params - restore and fall through to skip
				restore_token_position(inner_saved);
				advance(); // re-consume 'template'
				skip_template_arguments();
				while (!peek().is_eof()) {
					if (peek() == "{"_tok) {
						skip_balanced_braces();
						cleanup_template_state();
						return saved_position.success();
					} else if (peek() == ";"_tok) {
						advance();
						cleanup_template_state();
						return saved_position.success();
					} else if (peek() == "("_tok) {
						skip_balanced_parens();
					} else {
						advance();
					}
				}
				cleanup_template_state();
				return saved_position.success();
			}
			advance(); // consume '>'

			// The second head can belong to the member class or to the function ([temp.mem]).
			const Token nested_head_requires_token = peek_info();
			const bool has_nested_head_requires = peek() == "requires"_tok;
			const auto [nested_head_has_requires_clause, nested_head_requires_clause] = parse_trailing_requires_clause_for_identity();
			if (has_nested_head_requires && !nested_head_requires_clause.has_value()) {
				diagnoseMalformedRequiresClause(nested_head_requires_token, {});
			}
			const bool function_has_own_template_head = (peek() == "template"_tok);
			FlashCpp::TemplateParameterScope inner_template_scope;
			TemplateParameterMetadata inner_template_param_metadata = registerTemplateParametersInScope(inner_template_params, inner_template_scope);
			const TemplateParamNameVector& inner_template_param_names = inner_template_param_metadata.names;
			discard_saved_token(inner_saved);

			TemplateParameterMetadata declarator_metadata = template_param_metadata;
			auto append_declarator_metadata = [&](const TemplateParameterMetadata& head) {
				declarator_metadata.names.insert(declarator_metadata.names.end(), head.names.begin(), head.names.end());
				declarator_metadata.kinds.insert(declarator_metadata.kinds.end(), head.kinds.begin(), head.kinds.end());
				declarator_metadata.non_type_categories.insert(declarator_metadata.non_type_categories.end(),
					head.non_type_categories.begin(), head.non_type_categories.end());
				setCurrentTemplateParameters(declarator_metadata.names, declarator_metadata.kinds, declarator_metadata.non_type_categories);
			};
			append_declarator_metadata(inner_template_param_metadata);

			TemplateParameterVector function_template_params;
			TemplateParameterMetadata function_template_param_metadata;
			FlashCpp::TemplateParameterScope function_template_scope;
			bool function_head_has_requires_clause = nested_head_has_requires_clause;
			std::optional<ASTNode> function_head_requires_clause = nested_head_requires_clause;
			if (function_has_own_template_head) {
				advance(); // consume 'template'
				if (peek() != "<"_tok) {
					cleanup_template_state();
					return ParseResult::error("Expected '<' after member function template keyword", current_token_);
				}
				advance();
				auto function_head_result = parse_template_parameter_list(function_template_params);
				if (function_head_result.is_error()) {
					cleanup_template_state();
					return function_head_result;
				}
				if (peek() != ">"_tok) {
					cleanup_template_state();
					return ParseResult::error("Expected '>' after member function template head", current_token_);
				}
				advance();
				function_template_param_metadata = registerTemplateParametersInScope(function_template_params, function_template_scope);
				has_parameter_packs_ |= inner_template_param_metadata.has_packs || function_template_param_metadata.has_packs;
				append_declarator_metadata(function_template_param_metadata);
				auto [has_requires_clause, requires_clause] = parse_trailing_requires_clause_for_identity();
				function_head_has_requires_clause = has_requires_clause;
				function_head_requires_clause = std::move(requires_clause);
			}

			// Static data member definitions are re-parsed from the declarator.
			SaveHandle nested_declaration_start = save_token_position();

			// Manually parse the nested template out-of-line definition.
			// We skip to find: ReturnType ClassName<Args>::FunctionName(params) { body }
			// and extract the class name, function name, and body position.
			// We DON'T call try_parse_out_of_line_template_member because its save/restore
			// logic conflicts with the nested template parameter scope.
			std::string_view nested_class_name;
			std::string nested_qualified_class_name;
			Token nested_func_name_token;
			bool found_nested_def = false;
			bool attempted_static_member_definition = false;
			// Set when a qualified component after the first class carries template
			// arguments (e.g. Owner<T>::Box<U>::value), which means the inner
			// template head belongs to that member class template, not the function.
			bool saw_member_class_template_arguments = false;
			bool member_class_head_names_primary_parameters = false;
			// True when the discovered class head is exactly the out-of-line
			// definition's own template parameter list in order (`C<T>` or
			// `C<Ts...>`). A partial-specialization head (`C<T*>`, `C<T&>`,
			// `C<const T>`, `C<T::type>`) names the primary template family but
			// redeclares a different owner's member, so identity resolution must
			// decline rather than match the primary's declaration.
			bool nested_class_head_names_primary_parameters = false;

			// Check for a primary class head: every argument is the corresponding
			// declared parameter, optionally expanded once when that parameter is
			// a pack. A qualified, pointer, reference, cv, concrete, or expression
			// argument declines so the caller fails closed. The identifier still
			// serves only as a lookup key into the parsed head, never as identity.
			auto classHeadNamesPrimaryParameters = [&](const TemplateParameterVector& parameters, const TemplateParamNameVector& names) {
				SaveHandle arguments_start = save_token_position();
				bool matches = true;
				size_t index = 0;
				advance(); // consume '<'
				while (!peek().is_eof()) {
					if (peek() == ">"_tok) {
						advance();
						break;
					}
					if (!peek().is_identifier() || index >= names.size() || index >= parameters.size() ||
						StringTable::getStringView(names[index]) != peek_info().value()) {
						matches = false;
						break;
					}
					const bool parameter_is_pack = parameters[index].is_variadic();
					++index;
					advance();
					if (peek() == "..."_tok) {
						// `Ts...` denotes the whole pack and must be the final
						// argument; a partial argument cannot stand for it.
						if (!parameter_is_pack || index != names.size()) {
							matches = false;
							break;
						}
						advance();
						if (peek() != ">"_tok) {
							matches = false;
							break;
						}
						advance();
						break;
					}
					if (parameter_is_pack) {
						matches = false;
						break;
					}
					if (peek() == ","_tok) {
						advance();
						continue;
					}
					if (peek() == ">"_tok) {
						advance();
						break;
					}
					matches = false;
					break;
				}
				matches = matches && index == names.size();
				restore_lexer_position_only(arguments_start);
				discard_saved_token(arguments_start);
				return matches;
			};

			// Skip return type and everything up to ClassName<...>::FunctionName(
			// Strategy: scan tokens looking for the pattern: identifier < ... > :: identifier
			// We take the LAST such match before '(' to avoid misidentifying qualified
			// return types (e.g. typename Container<T>::value_type) as the class::function pattern.
			{
				auto appendQualifiedComponent = [](std::string& qualified_name, std::string_view component) {
					if (!qualified_name.empty()) {
						qualified_name += "::";
					}
					qualified_name += component;
				};

				std::string qualified_prefix;
				while (!peek().is_eof() && !attempted_static_member_definition) {
					if (peek().is_identifier()) {
						Token current_ident = peek_info();
						advance();

						if (peek() == "::"_tok) {
							appendQualifiedComponent(qualified_prefix, current_ident.value());
							advance(); // consume '::'
							continue;
						}

						if (peek() == "<"_tok) {
							Token class_token = current_ident;
							const bool class_head_names_primary_parameters = classHeadNamesPrimaryParameters(template_param_nodes, template_param_names);
							skip_template_arguments();
							if (peek() == "::"_tok) {
								std::string owner_name = qualified_prefix;
								appendQualifiedComponent(owner_name, class_token.value());
								size_t member_class_head_count = 0;
								bool member_class_head_matches = false;
								advance(); // consume '::'

								while (!peek().is_eof()) {
									// A `template` disambiguator may separate the nested owner
									// from a dependent member class template name:
									// Outer<T>::template Inner<U>::name.
									if (peek() == "template"_tok) {
										advance();
									}
									if (peek_info().value() == "operator") {
										nested_class_name = class_token.value();
										nested_qualified_class_name = owner_name;
										Token operator_keyword = peek_info();
										advance(); // consume 'operator'
										// Consume the operator symbol(s) and build the full name
										std::string_view full_op_name;
										if (peek() == "("_tok) {
											advance(); // consume '('
											if (peek() == ")"_tok) {
												advance(); // consume ')' -> operator()
											}
											static const std::string op_call = "operator()";
											full_op_name = op_call;
										} else if (peek() == "["_tok) {
											advance(); // consume '['
											if (peek() == "]"_tok) {
												advance(); // consume ']' -> operator[]
											}
											static const std::string op_subscript = "operator[]";
											full_op_name = op_subscript;
										} else if (peek().is_operator() || peek().is_punctuator()) {
											// Build "operator+" etc.
											static std::unordered_map<std::string_view, std::string> op_names;
											auto sym = peek_info().value();
											auto it = op_names.find(sym);
											if (it == op_names.end()) {
												it = op_names.emplace(sym, "operator" + std::string(sym)).first;
											}
											full_op_name = it->second;
											advance(); // consume single-char operator
										} else {
											static const std::string op_default = "operator";
											full_op_name = op_default;
										}
										// Create a token with the full operator name
										nested_func_name_token = Token(Token::Type::Identifier, full_op_name,
																   operator_keyword.line(), operator_keyword.column(),
																   operator_keyword.file_index());
										nested_class_head_names_primary_parameters = class_head_names_primary_parameters;
										found_nested_def = true;
										break;
									}

									if (!peek().is_identifier()) {
										break;
									}

									Token candidate_token = peek_info();
									advance();
									const bool candidate_had_template_args = (peek() == "<"_tok);
									bool candidate_head_matches = false;
									if (candidate_had_template_args) {
										candidate_head_matches = function_has_own_template_head && classHeadNamesPrimaryParameters(inner_template_params, inner_template_param_names);
										skip_template_arguments();
									}

									if (peek() == "::"_tok) {
										if (candidate_had_template_args) {
											++member_class_head_count;
											member_class_head_matches = candidate_head_matches;
										} else {
											member_class_head_matches = false;
										}
										appendQualifiedComponent(owner_name, candidate_token.value());
										nested_class_name = candidate_token.value();
										advance(); // consume '::'
										continue;
									}

									// A static data member definition ends the
									// nested-name-specifier at this terminal. Re-parse the
									// whole declaration from the start of the return type
									// through the shared out-of-line member path so the
									// initializer is registered for instantiation.
									if (peek() == "="_tok || peek() == "["_tok || peek() == ";"_tok || peek() == "{"_tok) {
										restore_token_position(nested_declaration_start);
										std::optional<bool> static_definition = try_parse_out_of_line_template_member(template_param_nodes, template_param_names, inner_template_params,
											inner_template_param_names, std::optional<ASTNode>{});
										discard_saved_token(nested_declaration_start);
										if (static_definition.has_value()) {
											cleanup_template_state();
											return saved_position.success();
										}
										attempted_static_member_definition = true;
										break;
									}

									nested_class_name = class_token.value();
									nested_qualified_class_name = owner_name;
									nested_func_name_token = candidate_token;
									nested_class_head_names_primary_parameters = class_head_names_primary_parameters;
									found_nested_def = true;
									break;
								}

								// If '(' follows, this is the actual definition - stop
								if (found_nested_def && peek() == "("_tok) {
									saw_member_class_template_arguments = member_class_head_count != 0;
									member_class_head_names_primary_parameters = member_class_head_count == 1 && member_class_head_matches;
									break;
								}

								// Otherwise, this was a qualified return type - keep scanning
								qualified_prefix.clear();
								continue;
							}
						}

						qualified_prefix.clear();
					} else if (peek() == "("_tok || peek() == "{"_tok || peek() == ";"_tok) {
						break;
					} else {
						if (peek() != "::"_tok) {
							qualified_prefix.clear();
						}
						advance();
					}
				}
			}

			if (found_nested_def && peek() == "("_tok) {
				// Create a stub function declaration for registration. The
				// redeclaration signature comparison also reads the return type, so
				// recover the real spelling from the declaration start instead of
				// publishing every out-of-line member as returning void. Constructors
				// have no return type before the class name and keep the void stub;
				// operators do have one and must recover it like ordinary members.
				SaveHandle parameter_list_start = save_token_position();
				ASTNode return_type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Void, TypeQualifier::None, 0, nested_func_name_token, CVQualifier::None);
				const std::string_view nested_member_name = nested_func_name_token.value();
				if (nested_member_name != nested_class_name) {
					restore_lexer_position_only(nested_declaration_start);
					FlashCpp::DeclarationSpecifiers nested_return_specs = parse_declaration_specifiers();
					ParseResult nested_return_result;
					{
						FlashCpp::ScopedState implicit_typename_guard(parsing_implicit_typename_context_);
						parsing_implicit_typename_context_ = true;
						nested_return_result = parse_type_specifier();
					}
					if (nested_return_result.node().has_value() && nested_return_result.node()->is<TypeSpecifierNode>()) {
						ASTNode parsed_return_type = *nested_return_result.node();
						TypeSpecifierNode& parsed_specifier = parsed_return_type.as<TypeSpecifierNode>();
						parsed_specifier.add_cv_qualifier(nested_return_specs.cv_qualifier);
						consume_pointer_ref_modifiers(parsed_specifier);
						return_type_node = parsed_return_type;
					}
					restore_lexer_position_only(parameter_list_start);
				}
				discard_saved_token(parameter_list_start);
				auto [func_decl_node, func_decl_ref] = emplace_node_ref<DeclarationNode>(return_type_node, nested_func_name_token);
				auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(func_decl_ref, nested_func_name_token.value());

				// Parse parameter list so delayed constructor/member matching can compare signatures.
				FlashCpp::ParsedParameterList nested_params;
				auto nested_param_result = parse_parameter_list(nested_params);
				if (nested_param_result.is_error()) {
					discard_saved_token(nested_declaration_start);
					cleanup_template_state();
					return saved_position.success();
				}
				for (const auto& param : nested_params.parameters) {
					func_ref.add_parameter_node(param);
				}
				func_ref.set_is_variadic(nested_params.is_variadic);
				// Skip trailing specifiers
				FlashCpp::MemberQualifiers quals;
				skip_function_trailing_specifiers(quals);
				func_ref.set_is_const_member_function(quals.is_const());
				func_ref.set_is_volatile_member_function(quals.is_volatile());
				func_ref.set_function_reference_qualifier(quals.ref_qualifier);

				// Handle trailing return type: auto Class<T>::method(params) -> RetType
				if (peek() == "->"_tok) {
					advance(); // consume '->'
					auto trailing_type = parse_type_specifier();
					if (trailing_type.node().has_value() && trailing_type.node()->is<TypeSpecifierNode>()) {
						TypeSpecifierNode& trailing_ts = trailing_type.node()->as<TypeSpecifierNode>();
						consume_pointer_ref_modifiers(trailing_ts);
						if (function_has_own_template_head) {
							func_decl_ref.type_specifier_node() = trailing_ts;
						}
					}
				}

				// Parse the trailing requires clause so the definition can prove
				// constraint equivalence with the in-class declaration.
				const Token nested_trailing_requires_token = peek_info();
				const bool has_nested_trailing_requires = peek() == "requires"_tok;
				const auto [nested_trailing_has_requires_clause, nested_trailing_requires_clause] = parse_trailing_requires_clause_for_identity();
				if (has_nested_trailing_requires && !nested_trailing_requires_clause.has_value()) {
					diagnoseMalformedRequiresClause(nested_trailing_requires_token, {});
				}
				const bool nested_has_requires_clause = function_head_has_requires_clause || nested_trailing_has_requires_clause;
				const bool has_unparsed_requires_clause =
					(has_nested_head_requires && !nested_head_requires_clause.has_value()) ||
					(function_has_own_template_head && function_head_has_requires_clause && !function_head_requires_clause.has_value()) ||
					(has_nested_trailing_requires && !nested_trailing_requires_clause.has_value());
				std::optional<ASTNode> nested_requires_clause = mergeRequiresClauses(function_head_requires_clause, nested_trailing_requires_clause);
				if (has_unparsed_requires_clause) {
					nested_requires_clause.reset();
				}

				SaveHandle initializer_list_start{};
				bool has_initializer_list = false;
				// Handle constructor member initializer list: ClassName<T>::ClassName(...) : init1(x), init2(y) { }
				if (peek() == ":"_tok) {
					initializer_list_start = save_token_position();
					has_initializer_list = true;
					skip_constructor_member_initializer_list();
				}

				// Save the delayed-parse position right before the function body.
				// Constructors may have a member-initializer list, so capture this
				// only after skipping any leading ':' initializers.
				SaveHandle body_start = save_token_position();
				bool nested_is_defaulted = false;

				if (peek() == "{"_tok) {
					skip_balanced_braces();
				} else if (peek() == "="_tok) {
					std::string_view nested_class_simple_name =
						nested_qualified_class_name;
					if (const size_t separator =
							nested_class_simple_name.rfind("::");
						separator != std::string_view::npos) {
						nested_class_simple_name =
							nested_class_simple_name.substr(separator + 2);
					}
					advance(); // consume '='
					if (peek() == "default"_tok) {
						// Only special member functions and comparison operators
						// may be defaulted ([dcl.fct.def.default]/1).
						if (!isDefaultableMemberFunction(
								func_ref, nested_class_simple_name)) {
							throw makeStructuredCompileError(
								context_.diagnostics(),
								DiagnosticId::DefaultedFunctionNotSpecialMember,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(current_token_),
								"Only special member functions and comparison operators may be defaulted",
								{});
						}
						nested_is_defaulted = true;
						advance(); // consume 'default'
					} else if (peek() == "delete"_tok) {
						// An out-of-line member definition is never the first
						// declaration ([dcl.fct.def.delete]/1).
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

				OutOfLineMemberFunction out_of_line_member;
				const bool names_primary_class_heads =
					function_has_own_template_head && nested_class_head_names_primary_parameters && member_class_head_names_primary_parameters;
				std::optional<ASTNode> owner_template;
				const TemplateClassDeclarationNode* enclosing_class_template = nullptr;
				const NamespaceHandle definition_namespace = gSymbolTable.get_current_namespace_handle();
				const StringHandle spelled_owner = StringTable::getOrInternStringHandle(nested_qualified_class_name);
				StringHandle resolved_owner = spelled_owner;
				if (names_primary_class_heads) {
					const StringHandle enclosing_name = StringTable::getOrInternStringHandle(spelled_owner.view().substr(0, spelled_owner.view().rfind("::")));
					for (NamespaceHandle ns = definition_namespace; ns.isValid(); ns = gNamespaceRegistry.getParent(ns)) {
						const auto enclosing_template = gTemplateRegistry.lookupTemplate(gNamespaceRegistry.buildQualifiedIdentifier(ns, enclosing_name));
						if (enclosing_template.has_value() && enclosing_template->is<TemplateClassDeclarationNode>()) {
							const auto& enclosing = enclosing_template->as<TemplateClassDeclarationNode>();
							if (enclosing.has_template_decl_id() && templateParameterListsHaveMatchingShape(enclosing.template_parameters(), template_param_nodes)) {
								resolved_owner = gNamespaceRegistry.buildQualifiedIdentifier(ns, spelled_owner);
								owner_template = findClassTemplatePatternByIdentityChain(resolved_owner.view());
								enclosing_class_template = &enclosing;
							}
							break;
						}
						if (ns.isGlobal()) {
							break;
						}
					}
				} else if (!function_has_own_template_head) {
					owner_template = gTemplateRegistry.lookupTemplate(nested_qualified_class_name);
				}
				const TemplateClassDeclarationNode* pattern_owner_template = nullptr;
				if (owner_template.has_value() && owner_template->is<TemplateClassDeclarationNode>()) {
					const auto& owner = std::as_const(*owner_template).as<TemplateClassDeclarationNode>();
					if (!function_has_own_template_head || templateParameterListsHaveMatchingShape(owner.template_parameters(), inner_template_params)) {
						out_of_line_member.pattern_owner_struct_node = &owner.class_decl_node();
						pattern_owner_template = &owner;
					}
				}
				out_of_line_member.template_params = template_param_nodes;
				out_of_line_member.function_node = func_node;
				out_of_line_member.body_start = body_start;
				out_of_line_member.initializer_list_start = initializer_list_start;
				out_of_line_member.template_param_names = template_param_names;
				if (function_has_own_template_head) {
					out_of_line_member.template_params.insert(out_of_line_member.template_params.end(), inner_template_params.begin(), inner_template_params.end());
					out_of_line_member.template_param_names.insert(out_of_line_member.template_param_names.end(),
						inner_template_param_names.begin(), inner_template_param_names.end());
					out_of_line_member.inner_template_params = std::move(function_template_params);
					out_of_line_member.inner_template_param_names = std::move(function_template_param_metadata.names);
				} else {
					out_of_line_member.inner_template_params = inner_template_params;
					out_of_line_member.inner_template_param_names = inner_template_param_names;
				}
				out_of_line_member.requires_clause = nested_requires_clause;
				setOutOfLineMemberFunctionFlag(
					out_of_line_member.flags,
					OutOfLineMemberFunctionFlags::InnerParamsBelongToMemberClass,
					saw_member_class_template_arguments && !function_has_own_template_head);
				setOutOfLineMemberFunctionFlag(
					out_of_line_member.flags,
					OutOfLineMemberFunctionFlags::FunctionHasOwnTemplateHead,
					function_has_own_template_head);
				setOutOfLineMemberFunctionFlag(
					out_of_line_member.flags,
					OutOfLineMemberFunctionFlags::HasInitializerList,
					has_initializer_list);
				setOutOfLineMemberFunctionFlag(
					out_of_line_member.flags,
					OutOfLineMemberFunctionFlags::IsDefaulted,
					nested_is_defaulted);
				out_of_line_member.definition_lookup_context = buildDefinitionLookupContextFromToken(nested_func_name_token, spelled_owner);

				// [temp.mem] Each class head identifies an enclosing template; only the final
				// head supplies the member function's own parameters for redeclaration matching.
				const bool two_head_member_template =
					nested_class_head_names_primary_parameters && !saw_member_class_template_arguments && !function_has_own_template_head;
				// A requires-clause on the member class head constrains that class,
				// not the function template, and an operator declarator is an
				// ordinary member declarator. Neither changes which in-class
				// function template this definition redeclares.
				const bool three_head_member_template = names_primary_class_heads;
				const bool matching_two_head_class_parameters = two_head_member_template && pattern_owner_template != nullptr &&
					templateParameterListsHaveMatchingShape(pattern_owner_template->template_parameters(), template_param_nodes);
				const auto parameter_name = &TemplateParameterNode::nameHandle;
				const bool renamed_class_parameters = matching_two_head_class_parameters &&
					!std::ranges::equal(pattern_owner_template->template_parameters(), template_param_nodes, {}, parameter_name, parameter_name);
				const bool rebind_class_parameters = renamed_class_parameters && pattern_owner_template->has_template_decl_id();
				const bool has_merged_requires_clauses = function_head_has_requires_clause && nested_trailing_has_requires_clause;
				setOutOfLineMemberFunctionFlag(out_of_line_member.flags, OutOfLineMemberFunctionFlags::HasMergedRequiresClauses, has_merged_requires_clauses);
				const bool resolve_constrained_redeclaration = matching_two_head_class_parameters && !renamed_class_parameters &&
					nested_requires_clause.has_value();
				const bool require_canonical_signature = rebind_class_parameters || resolve_constrained_redeclaration;
				bool retain_body_parameters = false;
				if ((two_head_member_template || three_head_member_template) && !out_of_line_member.inner_template_params.empty()) {
					const bool bind_both_class_heads = three_head_member_template && pattern_owner_template != nullptr && enclosing_class_template != nullptr;
					if (rebind_class_parameters || bind_both_class_heads) {
						const auto& outer_template = bind_both_class_heads ? *enclosing_class_template : *pattern_owner_template;
						const TemplateDeclId outer_decl = outer_template.template_decl_id();
						// [temp.over.link] Class parameter references compare by their declaring
						// head and position, even when the definition exchanges their names.
						for (const StructMemberFunctionDecl& member : pattern_owner_template->class_decl_node().member_functions()) {
							ASTNode candidate = member.function_declaration;
							if (!candidate.is<TemplateFunctionDeclarationNode>()) {
								continue;
							}
							FunctionDeclarationNode& function = candidate.as<TemplateFunctionDeclarationNode>().function_decl_node();
							if (function.decl_node().identifier_token().handle() == nested_func_name_token.handle()) {
								stampFunctionSignatureTemplateParameters(outer_template.template_parameters(), function, outer_decl);
								if (bind_both_class_heads) {
									stampFunctionSignatureTemplateParameters(
										pattern_owner_template->template_parameters(), function, pattern_owner_template->template_decl_id());
								}
							}
						}
						stampFunctionSignatureTemplateParameters(template_param_nodes, func_ref, outer_decl);
						if (bind_both_class_heads) {
							stampFunctionSignatureTemplateParameters(inner_template_params, func_ref, pattern_owner_template->template_decl_id());
						}
					}
					const SignatureTypeMatchMode type_mode = require_canonical_signature
						? SignatureTypeMatchMode::RequireCanonicalIdentity : SignatureTypeMatchMode::AllowStructuralFallback;
					const TemplateFunctionDeclarationNode* declaration = resolveOutOfLineMemberTemplateDeclaration(
						out_of_line_member.pattern_owner_struct_node, nested_func_name_token.handle(), out_of_line_member.inner_template_params, func_ref,
						nested_has_requires_clause, out_of_line_member.requires_clause, type_mode);
					if (require_canonical_signature) {
						if (declaration != nullptr) {
							setOutOfLineMemberFunctionFlag(out_of_line_member.flags, OutOfLineMemberFunctionFlags::HasCanonicalRenamedClassSignature,
								rebind_class_parameters);
							setOutOfLineMemberFunctionFlag(out_of_line_member.flags, OutOfLineMemberFunctionFlags::HasCanonicalConstrainedSignature,
								resolve_constrained_redeclaration);
						} else {
							// Unpublished signature types still need the existing replay checks.
							declaration = resolveOutOfLineMemberTemplateDeclaration(
								out_of_line_member.pattern_owner_struct_node, nested_func_name_token.handle(), out_of_line_member.inner_template_params, func_ref,
								nested_has_requires_clause, out_of_line_member.requires_clause, SignatureTypeMatchMode::AllowStructuralFallback);
						}
					}
					if (declaration != nullptr) {
						out_of_line_member.template_decl_id = declaration->template_decl_id();
						retain_body_parameters = three_head_member_template || (matching_two_head_class_parameters &&
							(renamed_class_parameters ||
							 !std::ranges::equal(declaration->template_parameters(), inner_template_params, {}, parameter_name, parameter_name)));
					}
				}

				const StringHandle registered_owner = three_head_member_template && out_of_line_member.template_decl_id ? resolved_owner : spelled_owner;
				const QualifiedIdentifier owner_name = QualifiedIdentifier::fromQualifiedName(registered_owner, definition_namespace);
				gTemplateRegistry.registerOutOfLineMember(owner_name, out_of_line_member);
				if (retain_body_parameters) {
					// [temp.mem] The definition's template heads supply the body spellings.
					auto& body_parameters = out_of_line_member_template_body_parameters_[body_start];
					body_parameters.enclosing_parameter_names.assign(out_of_line_member.template_param_names.begin(), out_of_line_member.template_param_names.end());
					body_parameters.function_parameters.assign(out_of_line_member.inner_template_params.begin(), out_of_line_member.inner_template_params.end());
				}
				if (three_head_member_template && out_of_line_member.template_decl_id) {
					// Nested class replay uses the pattern's owner-relative registry key.
					// The pattern pointer restricts attachment to this owner.
					const StringHandle pattern_name = out_of_line_member.pattern_owner_struct_node->name();
					if (pattern_name != registered_owner && pattern_name != owner_name.identifier_handle) {
						gTemplateRegistry.registerOutOfLineMember(pattern_name, std::move(out_of_line_member));
					}
				}

				FLASH_LOG(Templates, Trace, "Registered nested template out-of-line member: ", nested_qualified_class_name, "::", nested_func_name_token.value());

				discard_saved_token(nested_declaration_start);
				cleanup_template_state();
				return saved_position.success();
			}

			// Fallback: skip remaining tokens
			while (!peek().is_eof()) {
				if (peek() == "{"_tok) {
					skip_balanced_braces();
					discard_saved_token(nested_declaration_start);
					cleanup_template_state();
					return saved_position.success();
				} else if (peek() == ";"_tok) {
					advance();
					discard_saved_token(nested_declaration_start);
					cleanup_template_state();
					return saved_position.success();
				} else if (peek() == "("_tok) {
					skip_balanced_parens();
				} else {
					advance();
				}
			}
			discard_saved_token(nested_declaration_start);
			cleanup_template_state();
			return saved_position.success();
		}
		restore_token_position(inner_saved);
	}

	// Check if it's a concept template: template<typename T> concept Name = ...;
	bool is_concept_template = peek() == "concept"_tok;

	// Check if it's an alias template: template<typename T> using Ptr = T*;
	bool is_alias_template = peek() == "using"_tok;

	// Check if it's a class/struct/union template
	bool is_class_template = !peek().is_eof() &&
							 peek().is_keyword() &&
							 (peek() == "class"_tok || peek() == "struct"_tok || peek() == "union"_tok);

	// Check if it's a variable template (constexpr, inline, etc. + type + identifier)
	bool is_variable_template = false;
	if (!is_alias_template && !is_class_template && !peek().is_eof()) {
		// Variable templates usually start with constexpr, inline, or a type directly
		// Save position to check
		auto var_check_pos = save_token_position();

		// Skip storage class specifiers (constexpr, inline, static, etc.)
		while (peek().is_keyword()) {
			auto kw = peek();
			if (kw == "constexpr"_tok || kw == "inline"_tok || kw == "static"_tok ||
				kw == "const"_tok || kw == "volatile"_tok || kw == "extern"_tok) {
				advance();
			} else {
				break;
			}
		}

		// Try to parse type specifier
		auto var_type_result = parse_type_specifier();
		if (!var_type_result.is_error()) {
			// After type, expect identifier (variable name)
			if (peek().is_identifier()) {
				advance();

				// After identifier, check what comes next:
				// - ';' : variable template declaration with no initializer
				// - '=' : variable template primary definition
				// - '{' : variable template with brace initialization (C++11)
				// - '<' followed by '...>' and then '=' or '{' : variable template partial specialization
				// - '<' followed by '...>' and then '::' : NOT a variable template (static member definition)
				// - '(' : function, not variable template
				if (!peek().is_eof()) {
					if (peek() == ";"_tok || peek() == "="_tok || peek() == "{"_tok) {
						is_variable_template = true;
					} else if (peek() == "<"_tok) {
						// Could be partial spec or static member definition
						// Need to skip the template args and check what follows
						advance(); // consume '<'
						int angle_depth = 1;
						while (angle_depth > 0 && !peek().is_eof()) {
							if (peek() == "<"_tok) {
								angle_depth++;
							} else if (peek() == ">"_tok) {
								angle_depth--;
							} else if (peek() == ">>"_tok) {
								angle_depth -= 2;
							}
							advance();
						}
						// Now check what follows the closing >
						// If it's ';', '=' or '{', it's a variable template partial spec
						// If it's '::', it's a static member definition (NOT variable template)
						if (!peek().is_eof() &&
							(peek() == ";"_tok || peek() == "="_tok || peek() == "{"_tok)) {
							is_variable_template = true;
						}
						// If it's '::', fall through (is_variable_template stays false)
					}
				}
			}
		}

		// Restore position for actual parsing
		restore_token_position(var_check_pos);
	}

	// Note: current_template_param_names_ and parsing_template_depth_ were set earlier
	// (after template_param_names was populated) so that variable template detection
	// can recognize template parameters in type specifiers.

	// Check for requires clause after template parameters
	// Syntax: template<typename T> requires Concept<T> ...
	std::optional<ASTNode> requires_clause;
	if (peek() == "requires"_tok) {
		Token requires_token = peek_info();
		advance(); // consume 'requires'

		// Parse the constraint expression
		auto constraint_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (constraint_result.is_error()) {
			// Clean up template parameter context before returning
			clearCurrentTemplateParameters();
			return constraint_result;
		}

		// Create RequiresClauseNode
		requires_clause = emplace_node<RequiresClauseNode>(
			*constraint_result.node(),
			requires_token);

		// After parsing requires clause, re-check if this is a class/struct/union template
		// The original check (before requires clause) would have seen 'requires' keyword
		// and set is_class_template to false, but now we can see the actual keyword
		if (!is_class_template && !peek().is_eof() &&
			peek().is_keyword() &&
			(peek() == "class"_tok || peek() == "struct"_tok || peek() == "union"_tok)) {
			is_class_template = true;
			FLASH_LOG(Parser, Debug, "Re-detected class template after requires clause");
		}

		// Also re-check for alias template after requires clause
		// Pattern: template<typename T> requires Constraint using Alias = T;
		if (!is_alias_template && peek() == "using"_tok) {
			is_alias_template = true;
			FLASH_LOG(Parser, Debug, "Re-detected alias template after requires clause");
		}

		// Also re-check for variable template after requires clause
		// Pattern: template<T> requires Constraint inline constexpr bool var<T> = value;
		if (!is_class_template && !is_variable_template && !peek().is_eof()) {
			auto var_recheck_pos = save_token_position();

			// Try to parse type specifier (it handles skipping storage class specifiers internally)
			auto var_type_result = parse_type_specifier();
			if (!var_type_result.is_error()) {
				// After type, expect identifier
				if (peek().is_identifier()) {
					advance();

					// Check for ';', '=', '{', or '<' followed by pattern and '=' or '{'
					if (!peek().is_eof()) {
						if (peek() == ";"_tok || peek() == "="_tok || peek() == "{"_tok) {
							is_variable_template = true;
							FLASH_LOG(Parser, Debug, "Re-detected variable template after requires clause");
						} else if (peek() == "<"_tok) {
							// Skip template args and check for '=' or '{'
							advance();
							int angle_depth = 1;
							while (angle_depth > 0 && !peek().is_eof()) {
								update_angle_depth(peek(), angle_depth);
								advance();
							}
							if (!peek().is_eof() &&
								(peek() == ";"_tok || peek() == "="_tok || peek() == "{"_tok)) {
								is_variable_template = true;
								FLASH_LOG(Parser, Debug, "Re-detected variable template partial spec after requires clause");
							}
						}
					}
				}
			}

			restore_token_position(var_recheck_pos);
		}
	}

	ParseResult decl_result;
	if (is_concept_template) {
		// Parse concept template: template<typename T> concept Name = constraint;
		// Consume 'concept' keyword
		Token concept_token = peek_info();
		advance();

		// Parse the concept name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected concept name after 'concept' in template", current_token_);
		}
		Token concept_name_token = peek_info();
		advance();

		// Expect '=' before the constraint expression
		if (peek() != "="_tok) {
			return ParseResult::error("Expected '=' after concept name", current_token_);
		}
		advance(); // consume '='

		// Parse the constraint expression
		auto constraint_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (constraint_result.is_error()) {
			return constraint_result;
		}

		// Expect ';' at the end
		if (!consume(";"_tok)) {
			return ParseResult::error("Expected ';' after concept definition", current_token_);
		}

		TemplateParameterVector concept_template_param_nodes = template_param_nodes;

		// Create the ConceptDeclarationNode with template parameters
		auto concept_node = emplace_node<ConceptDeclarationNode>(
			concept_name_token,
			std::move(concept_template_param_nodes),
			*constraint_result.node(),
			concept_token);

		// Register the concept in the global concept registry
		gConceptRegistry.registerConcept(concept_name_token.value(), concept_node);

		// Also register with namespace-qualified name if we're in a namespace
		NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
		if (!current_handle.isGlobal()) {
			StringHandle concept_handle = concept_name_token.handle();
			StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_handle, concept_handle);
			gConceptRegistry.registerConcept(StringTable::getStringView(qualified_handle), concept_node);
		}

		// Clean up template parameter context before returning
		// Note: only clear current_template_param_names_, keep parsing_template_depth_ as-is
		clearCurrentTemplateParameters();

		return saved_position.success(concept_node);
	} else if (is_alias_template) {
		// Consume 'using' keyword
		advance();

		// Parse alias name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected alias name after 'using' in template", current_token_);
		}
		Token alias_name_token = peek_info();
		std::string_view alias_name = alias_name_token.value();
		advance();
		TemplateDeclId alias_template_decl{};
		FlashCpp::ScopedState alias_template_decl_guard(active_template_decl_id_);
		const ScopeType alias_publish_scope = gSymbolTable.get_current_scope_type();
		if (alias_publish_scope == ScopeType::Global || alias_publish_scope == ScopeType::Namespace) {
			FrontendContext& front_end = requireFrontendContext();
			const OwnerId owner = ownerIdFromNamespaceHandle(gSymbolTable.get_current_namespace_handle());
			alias_template_decl = front_end.templateDecls().publishPrimaryAliasTemplate(owner, StringTable::getOrInternStringHandle(alias_name));
			active_template_decl_id_ = alias_template_decl;
			bindCurrentUnpublishedTemplateParameters(alias_template_decl);
		}

		// Alias templates are typedef-names, not class templates, so they have no
		// specialization grammar ([temp.alias], [temp.class.spec]). A template-id
		// here is a partial or explicit specialization attempt.
		if (peek() == "<"_tok) {
			context_.diagnostics().report(
				DiagnosticId::AliasTemplateSpecializationForbidden,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(peek_info()),
				"Alias templates cannot be partially or explicitly specialized",
				{});
			return ParseResult::error(
				"Alias templates cannot be partially or explicitly specialized",
				peek_info());
		}

		// Expect '='
		if (peek() != "="_tok) {
			return ParseResult::error("Expected '=' after alias name in template", current_token_);
		}
		advance(); // consume '='

		// Save position before parsing target type - we may need to reparse
		auto target_type_start_pos = save_token_position();

		// Parse the target type
		FlashCpp::ScopedState alias_type_id_guard(parsing_alias_type_id_);
		parsing_alias_type_id_ = true;
		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}

		// Get the TypeSpecifierNode and check for pointer/reference modifiers
		TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();

		// Check if the target type is a template instantiation with unresolved parameters
		// This happens when parsing things like: template<bool B> using bool_constant = integral_constant<bool, B>
		// The integral_constant<bool, B> gets instantiated with "?" placeholder in the name
		bool has_unresolved_params = false;
		StringHandle target_template_name;
		TemplateAstNodeVector target_template_arg_nodes;
		TemplateVector<DeferredAliasMemberTemplateSegment, 4> target_member_template_segments;

		if ((is_struct_type(type_spec.category())) &&
			type_spec.type_index().index() < getTypeInfoCount()) {
			const TypeInfo& ti = getTypeInfo(type_spec.type_index());
			std::string_view type_name = StringTable::getStringView(ti.name());

			// Check for incomplete instantiation indicating unresolved template parameters
			auto has_unresolved_member_base = [&]() {
				size_t scope_pos = type_name.rfind("::");
				if (scope_pos == std::string_view::npos) {
					return false;
				}
				std::string_view base_name = type_name.substr(0, scope_pos);
				auto base_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(base_name));
				if (base_type_it == getTypesByNameMap().end() || base_type_it->second == nullptr) {
					return false;
				}
				const TypeInfo* base_type_info = base_type_it->second;
				return base_type_info->is_incomplete_instantiation_ || base_type_info->isTemplateInstantiation();
			};
			// Phase 4: use explicit placeholder kind instead of string heuristic for "::"
			if (ti.is_incomplete_instantiation_ && !ti.isDependentMemberType()) {
				has_unresolved_params = true;
				FLASH_LOG(Parser, Debug, "Alias target type '", StringTable::getStringView(ti.name()), "' has unresolved parameters - using deferred instantiation");
			} else if (has_unresolved_member_base()) {
				has_unresolved_params = true;
				FLASH_LOG(Parser, Debug, "Alias target '", type_name, "' depends on unresolved member base - using deferred instantiation");
			}
			// Phase 6: Use TypeInfo::isTemplateInstantiation() instead of parsing $
			// Check if this is a template instantiation (hash-based naming)
			// But NOT if it's a dependent member type (which means ::type was already resolved)
			else if (ti.isTemplateInstantiation()) {
				// Only treat as deferred if it's NOT a dependent member type
				// If it's a member type, the type has already been resolved to a member type
				if (!ti.isDependentMemberType()) {
					// Use the stored base template name instead of parsing the $
					std::string_view template_name_part = StringTable::getStringView(ti.baseTemplateName());
					auto template_opt = gTemplateRegistry.lookupTemplate(template_name_part);
					if (template_opt.has_value()) {
						has_unresolved_params = true;
						FLASH_LOG(Parser, Debug, "Alias target '", type_name, "' is template instantiation - using deferred instantiation");
					}
				} else {
					FLASH_LOG(Parser, Debug, "Alias target '", type_name, "' is a resolved member type (not a dependent placeholder)");
				}
			}
			// Dependent template arguments can leave the alias target spelled as the
			// primary template name without an instantiation suffix. Treat that as a
			// deferred primary-template reference.
			else {
				// Check whether the unresolved spelling names a registered primary template.
				auto template_opt = gTemplateRegistry.lookupTemplate(type_name);
				if (template_opt.has_value()) {
					FLASH_LOG(Parser, Debug, "Alias target '", type_name, "' is a primary template (instantiation was skipped due to dependent args) - using deferred instantiation");
					has_unresolved_params = true;
				}
			}

			// Also check if the type is a dependent placeholder (UserDefined type with
			// a name containing our template parameter names)
			// This catches cases like "integral_constant_bool_B" created by dependent template instantiation
			if (!has_unresolved_params && (type_spec.category() == TypeCategory::UserDefined || type_spec.category() == TypeCategory::TypeAlias || type_spec.category() == TypeCategory::Template)) {
				for (const auto& param_name : template_param_names) {
					std::string_view param_sv = param_name.view();
					// Check if the type name contains the parameter as a suffix (after underscore)
					// Pattern: "..._<param>" like "integral_constant_bool_B"
					size_t pos = type_name.rfind(param_sv);
					if (pos != std::string_view::npos && pos > 0 && type_name[pos - 1] == '_' &&
						pos + param_sv.size() == type_name.size()) {
						has_unresolved_params = true;
						FLASH_LOG(Parser, Debug, "Alias target '", type_name, "' is a dependent placeholder containing template param '",
								  param_sv, "' - using deferred instantiation");
						break;
					}
				}
			}

			if (has_unresolved_params) {
				// Rewind and re-parse to extract template name and arguments as AST nodes.
				// Use the shared capture helper to skip cv-qualifiers, optional `typename`,
				// and optional global `::` prefix, then parse the (possibly qualified) name
				// and any `<template-args>`.
				SaveHandle after_target_type_pos = save_token_position();
				restore_token_position(target_type_start_pos);
				if (parseDeferredAliasTargetTemplateId(
						target_template_name,
						target_template_arg_nodes,
						target_member_template_segments,
						true)) {
					FLASH_LOG(Parser, Debug, "Captured ", target_template_arg_nodes.size(), " unevaluated template argument nodes for deferred instantiation");

					for (size_t i = 0; i < target_template_arg_nodes.size(); ++i) {
						const ASTNode& node = target_template_arg_nodes[i];
						if (node.is<TypeSpecifierNode>()) {
							const TypeSpecifierNode& ts = node.as<TypeSpecifierNode>();
							if (const TypeInfo* type_info = tryGetTypeInfo(ts.type_index())) {
								std::string_view node_type_name = StringTable::getStringView(type_info->name());
								FLASH_LOG(Parser, Debug, "  Node[", i, "]: TypeSpecifier, type=", static_cast<int>(ts.type()),
										  ", type_name='", node_type_name, "'");
							}
						}
					}
				} else {
					restore_token_position(after_target_type_pos);
				}
				discard_saved_token(after_target_type_pos);

				// Note: We already consumed the tokens, so type_spec still points to the unresolved type
				// We don't need to re-parse again - just use the existing type_spec
			}
		}

		// Discard the saved position since we've consumed the type
		discard_saved_token(target_type_start_pos);

		std::vector<ASTNode> alias_array_bound_expressions;
		bool has_structural_alias_declarator = false;
		// Structural abstract declarators: function/array pointers, and
		// member-function pointers such as int (Owner::*)() / int (Holder<T>::*)().
		if (peek() == "("_tok) {
			// Alias-template targets are type-ids, so their parenthesized
			// reference-to-array declarator has no identifier. Keep the bounds with
			// the alias node for substitution just like the pointer/array path below.
			SaveHandle reference_array_probe = save_token_position();
			TypeSpecifierNode reference_array_target = type_spec;
			bool reference_array_has_identifier = false;
			std::vector<ASTNode> reference_array_bounds;
			if (tryConsumeReferenceToArrayDeclarator(
				reference_array_target,
				nullptr,
				&reference_array_has_identifier,
				&reference_array_bounds) &&
				!reference_array_has_identifier) {
				for (const ASTNode& bound_expression : reference_array_bounds) {
					const auto bound_value =
						tryEvaluateConstantExpression(bound_expression, ConstantEvaluationMode::Speculative);
					if (bound_value.has_value() && bound_value->value <= 0) {
						discard_saved_token(reference_array_probe);
						return error(
							DiagnosticId::AliasTemplateArrayBoundUnresolved,
							type_spec.token(),
							"Alias template array bound must be a positive constant expression");
					}
				}
				type_spec = std::move(reference_array_target);
				alias_array_bound_expressions = std::move(reference_array_bounds);
				promoteDeclaratorShapeToOrdered(
					type_spec,
					alias_array_bound_expressions);
				has_structural_alias_declarator = true;
				discard_saved_token(reference_array_probe);
			} else {
				restore_token_position(reference_array_probe);
				discard_saved_token(reference_array_probe);
			}
		}
		if (peek() == "("_tok && !has_structural_alias_declarator) {
			// [dcl.decl]/5: a nested parenthesized abstract-declarator is still a
			// type-id. The token after '(' is not required to be a ptr-operator.
			SaveHandle declarator_start = save_token_position();
			TypeSpecifierNode structural_target = type_spec;
			ParseResult declarator_result = parse_declarator(structural_target, Linkage::None, &alias_array_bound_expressions);
			std::optional<ASTNode> declarator_node = declarator_result.node();
			const DeclarationNode* declaration = !declarator_result.is_error() && declarator_node ? declarator_node->get_if<DeclarationNode>() : nullptr;
			if (declaration != nullptr && declaration->identifier_token().value().empty()) {
				type_spec = declaration->type_specifier_node();
				promoteDeclaratorShapeToOrdered(type_spec, alias_array_bound_expressions);
				has_structural_alias_declarator = true;
				discard_saved_token(declarator_start);
			} else {
				restore_token_position(declarator_start);
				discard_saved_token(declarator_start);
			}
		}

		if (!has_structural_alias_declarator) {
			consume_pointer_ref_modifiers(type_spec);
		}

		// Member-object-pointer targets: using Field = int Owner::*; / Holder<T>::*
		if (!has_structural_alias_declarator && peek().is_identifier()) {
			SaveHandle mop_start = save_token_position();
			Token owner_token = peek_info();
			advance();
			const MemberPointerOwnerParse owner =
				parseMemberPointerOwnerAfterName(owner_token);
			if (consume("::"_tok) && consume("*"_tok)) {
				type_spec.add_pointer_level(CVQualifier::None);
				applyMemberPointerOwner(type_spec, owner);
				discard_saved_token(mop_start);
			} else {
				restore_token_position(mop_start);
			}
		}

		if (!has_structural_alias_declarator) {
			ParseResult result = parseArrayDeclaratorSuffix(type_spec, &alias_array_bound_expressions, ArrayDeclaratorContext::AliasTemplate);
			if (result.is_error()) {
				return result;
			}
		}

		// Function type target: template <class T> using Fn = int (T);
		if (peek() == "("_tok) {
			if (!parse_type_alias_function_type(type_spec, " alias template")) {
				return error(
					DiagnosticId::UnsupportedAliasTemplateTargetDeclarator,
					peek_info(),
					"Parenthesized alias template target declarator is not supported");
			}
		}
		if (!consume(";"_tok)) {
			return error(
				DiagnosticId::MissingSemicolon,
				peek_info(),
				"Expected ';' after alias template declaration");
		}

		// Create TemplateAliasNode - use deferred constructor if we have unresolved parameters
		ASTNode alias_node;
		if (has_unresolved_params && target_template_name.isValid()) {
			FLASH_LOG(Parser, Debug, "Creating deferred TemplateAliasNode for '", alias_name, "' -> '", target_template_name.view(), "'");
			alias_node = emplace_node<TemplateAliasNode>(
				template_param_nodes,
				std::move(template_param_names),
				StringTable::getOrInternStringHandle(alias_name),
				type_result.node().value(),
				target_template_name,
				std::move(target_template_arg_nodes),
				std::move(target_member_template_segments));
		} else {
			// Regular (non-deferred) alias
			alias_node = emplace_node<TemplateAliasNode>(
				template_param_nodes,
				std::move(template_param_names),
				StringTable::getOrInternStringHandle(alias_name),
				type_result.node().value());
		}
		promoteAliasTargetDeclaratorShape(alias_node.as<TemplateAliasNode>().target_type_node());
		alias_node.as<TemplateAliasNode>().setArrayBoundExpressions(std::move(alias_array_bound_expressions));

		// A deferred alias whose target names the alias itself is directly
		// recursive. Reject it at declaration time: the legacy materialization
		// path otherwise recurses without bound, and a later name-only guard
		// cannot distinguish it from a legitimate nested use such as A<A<int>>.
		const TemplateAliasNode& created_alias = alias_node.as<TemplateAliasNode>();
		if (created_alias.is_deferred() &&
			created_alias.target_template_name() == alias_name) {
			context_.diagnostics().report(
				DiagnosticId::RecursiveAliasTemplateInstantiation,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(alias_name_token),
				"Alias template cannot refer to itself",
				{});
			return ParseResult::error("Alias template cannot refer to itself", alias_name_token);
		}

		// Register the alias template in the template registry
		// We'll handle instantiation later when the alias is used
		// Register with QualifiedIdentifier — handles both simple and namespace-qualified keys
		gTemplateRegistry.register_alias_template(
			QualifiedIdentifier::fromQualifiedName(alias_name, gSymbolTable.get_current_namespace_handle()),
			alias_node);

		// Publish declaration-layer identity for namespace/global alias
		// primaries: the TemplateDeclId is keyed by namespace OwnerId + name and
		// anchors the alias pattern, so qualified and dependent alias identity no
		// longer depends on the registry spelling key. Member alias primaries
		// publish through the same table from parse_member_template_alias.
		{
			if (alias_template_decl) {
				FrontendContext& front_end = requireFrontendContext();
				const TemplateDeclId template_decl = alias_template_decl;
				alias_node.as<TemplateAliasNode>().set_template_decl_id(template_decl);
				front_end.templateDecls().attachPrimaryAliasPattern(template_decl, alias_node);
				// The direct alias target is a canonical pattern in the alias's own
				// parameter environment. Unsupported target families stay deferred;
				// no spelling lookup is used to recover them.
				TemplateAliasNode& published_alias = alias_node.as<TemplateAliasNode>();
				TypeSpecifierNode& target = published_alias.target_type_node();
				if (target.has_template_parameter_identity()) {
					for (uint32_t index = 0; index < published_alias.template_parameters().size(); ++index) {
						const TemplateParameterNode& parameter = published_alias.template_parameters()[index];
						if (parameter.kind() == TemplateParameterKind::Type &&
							parameter.nameHandle() == target.template_parameter_name()) {
							target.set_template_parameter_decl(template_decl, index);
							break;
						}
					}
				}
				// A dependent array bound has no concrete extent in the alias's
				// own parameter environment. Publish the target pattern with an
				// unknown bound instead of rejecting the whole alias, so a
				// deduction pattern can bind the bound from its argument.
				TypeSpecifierNode target_pattern = target;
				if (target_pattern.has_ordered_declarator()) {
					std::vector<DeclaratorComponent> components(target_pattern.declarator_components().begin(),
						target_pattern.declarator_components().end());
					for (DeclaratorComponent& component : components) {
						if (component.kind == DeclaratorComponentKind::Array && component.payload == 0) {
							component.kind = DeclaratorComponentKind::UnknownBoundArray;
						}
					}
					target_pattern.set_ordered_declarator(std::move(components));
				}
				const CanonicalTypeImport imported_target =
					importCanonicalType(front_end.canonicalTypes(), target_pattern);
				if (imported_target.status == CanonicalTypeImportStatus::Supported) {
					TemplateVector<CanonicalTemplateArgKind, 4> parameter_kinds;
					for (const TemplateParameterNode& parameter : published_alias.template_parameters()) {
						parameter_kinds.push_back(parameter.kind() == TemplateParameterKind::Type
							? CanonicalTemplateArgKind::Type
							: parameter.kind() == TemplateParameterKind::NonType
								? CanonicalTemplateArgKind::NonType
								: CanonicalTemplateArgKind::Template);
					}
					front_end.canonicalTypes().publishAliasTemplateTarget(
						template_decl, imported_target.type, parameter_kinds);
				}
			}
		}

		// Clean up template parameter context before returning
		// Note: only clear current_template_param_names_, keep parsing_template_depth_ as-is
		clearCurrentTemplateParameters();

		return saved_position.success(alias_node);
	} else if (is_variable_template) {
		// Parse storage class specifiers manually (constexpr, inline, static, etc.)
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

		// Now parse the variable declaration: Type name = initializer;
		// We need to manually parse type, name, and initializer
		auto type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}

		// Parse variable name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected variable name in variable template", current_token_);
		}
		Token var_name_token = peek_info();
		advance();

		// Check for variable template partial specialization: name<pattern>
		// Example: template<typename T> inline constexpr bool is_reference_v<T&> = true;
		std::vector<TemplateTypeArg> specialization_pattern;
		bool is_partial_spec = false;
		if (peek() == "<"_tok) {
			is_partial_spec = true;

			auto pattern_args_opt = parse_explicit_template_arguments();
			if (!pattern_args_opt.has_value()) {
				return ParseResult::error("Expected '>' after variable template specialization pattern", current_token_);
			}
			specialization_pattern.assign(pattern_args_opt->begin(), pattern_args_opt->end());
		}

		// Create DeclarationNode
		auto decl_node = emplace_node<DeclarationNode>(
			type_result.node().value(),
			var_name_token);

		// Parse initializer
		std::optional<ASTNode> init_expr;
		std::optional<SaveHandle> initializer_position;
		TemplateDefinitionLookupContext initializer_definition_lookup_context =
			buildVariableTemplateInitializerDefinitionLookupContext(
				var_name_token,
				StringHandle());
		if (peek() == "="_tok) {
			initializer_position = save_token_position();
			advance(); // consume '='

			// Parse the initializer expression
			auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (init_result.is_error()) {
				return init_result;
			}
			init_expr = init_result.node();
		}
		// Check for direct brace initialization: template<typename T> inline constexpr T val{};
		else if (peek() == "{"_tok) {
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
			return ParseResult::error("Expected ';' after variable template declaration", current_token_);
		}

		// Create VariableDeclarationNode
		auto var_decl_node = emplace_node<VariableDeclarationNode>(
			decl_node,
			init_expr,
			storage_class);

		// Set constexpr flag if present
		var_decl_node.as<VariableDeclarationNode>().set_is_thread_local(is_thread_local);
		var_decl_node.as<VariableDeclarationNode>().set_is_constexpr(is_constexpr);

		// Create TemplateVariableDeclarationNode
		auto template_var_node = emplace_node<TemplateVariableDeclarationNode>(
			template_param_nodes,
			var_decl_node);
		if (initializer_position.has_value()) {
			template_var_node.as<TemplateVariableDeclarationNode>().set_initializer_replay_metadata(
				*initializer_position,
				initializer_definition_lookup_context);
		}

		// Register in template registry
		std::string_view var_name = var_name_token.value();
		if (is_partial_spec) {
			// Register structurally for pattern matching via TemplatePattern::matches()
			const auto& spec_tmpl = template_var_node.as<TemplateVariableDeclarationNode>();
			gTemplateRegistry.registerVariableTemplateSpecialization(
				var_name, spec_tmpl.template_parameters(), specialization_pattern, template_var_node);
			FLASH_LOG(Parser, Debug, "Registered variable template partial specialization (structural): ", var_name,
					  " with ", specialization_pattern.size(), " pattern args");
		} else {
			gTemplateRegistry.registerVariableTemplate(
				QualifiedIdentifier::fromQualifiedName(var_name, gSymbolTable.get_current_namespace_handle()),
				template_var_node);
			const ScopeType variable_scope = gSymbolTable.get_current_scope_type();
			if (variable_scope == ScopeType::Global || variable_scope == ScopeType::Namespace) {
				FrontendContext& front_end = requireFrontendContext();
				const OwnerId owner = ownerIdFromNamespaceHandle(gSymbolTable.get_current_namespace_handle());
				const TemplateDeclId template_decl = front_end.templateDecls().publishPrimaryVariableTemplate(owner, var_name_token.handle());
				template_var_node.as<TemplateVariableDeclarationNode>().set_template_decl_id(template_decl);
				front_end.templateDecls().attachPrimaryVariablePattern(template_decl, template_var_node);
			}
		}

		// Also add to symbol table so identifier lookup works
		gSymbolTable.insert(var_name, template_var_node);

		// Clean up template parameter context before returning
		// Note: only clear current_template_param_names_, keep parsing_template_depth_ as-is
		// to avoid breaking template argument resolution in subsequent code
		clearCurrentTemplateParameters();

		return saved_position.success(template_var_node);
	} else if (is_class_template) {
		// Check if this is a partial specialization by peeking ahead
		// Pattern: template<typename T> struct Name<T&> { ... }
		// After struct/class keyword and name, if we see '<', it's a specialization
		bool is_partial_specialization = false;
		if (!is_specialization && !template_param_nodes.empty()) {
			// Save position to peek ahead
			auto peek_pos = save_token_position();

			// Try to consume struct/class keyword
			if (consume("struct"_tok) || consume("class"_tok) || consume("union"_tok)) {
				// Skip C++11 attributes between struct/class and name (e.g., [[__deprecated__]])
				skip_cpp_attributes();

				// Try to get class name
				if (peek().is_identifier()) {
					advance();

					// Check if template arguments follow
					if (peek() == "<"_tok) {
						// This is a partial specialization!
						is_partial_specialization = true;
					}
				}
			}

			// Restore position
			restore_token_position(peek_pos);
		}

		// Handle full template specialization (template<>)
		if (is_specialization) {
			// Parse: class ClassName<TemplateArgs> { ... }
			// We need to parse the class keyword, name, template arguments, and body separately

			// Set parsing context flags
			parsing_template_class_ = true;

			// Save position before struct/class keyword — used if this turns out to be an
			// out-of-line nested class definition so parse_struct_declaration() can re-parse it
			SaveHandle struct_keyword_pos = save_token_position();

			bool is_class = consume("class"_tok);
			bool is_union = false;
			if (!is_class) {
				if (!consume("struct"_tok)) {
					is_union = consume("union"_tok);	 // Try union last
				}
			}

			// Skip C++11 attributes between struct/class and name (e.g., [[__deprecated__]])
			skip_cpp_attributes();

			// Parse class name
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected class name after 'class' keyword", current_token_);
			}

			Token class_name_token = peek_info();
			std::string_view template_name = class_name_token.value();
			advance();

			// Resolve the owner once from the declaring namespace. The flat
			// unqualified registry lookup returns whichever same-spelled primary
			// was seen first, so it cannot key this specialization's published
			// identity. Fall back to that lookup only when identity cannot answer.
			const QualifiedIdentifier specialization_qi = QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle());
			const auto* primary = findPrimaryForSpecializationIdentity(specialization_qi);
			if (primary == nullptr) {
				primary = findPrimaryClassTemplateForStamping(class_name_token.handle());
			}
			const auto* primary_class_declaration = primary ? &primary->class_decl_node() : nullptr;

			// Parse template arguments: <int>, <float>, etc.
			std::optional<TemplateArgumentVector> template_args_opt;
			std::vector<ASTNode> template_arg_syntax_nodes;
			if (primary) {
				template_args_opt = parse_explicit_template_arguments(primary->template_parameters(), &template_arg_syntax_nodes);
			} else {
				template_args_opt = parse_explicit_template_arguments();
			}
			if (!template_args_opt) {
				return ParseResult::error("Expected template arguments in specialization", current_token_);
			}

			TemplateArgumentVector template_args = std::move(*template_args_opt);
			if (primary) {
				bindClassTemplateValues(primary->template_parameters(), template_args);
			}
			const auto publish_specialization_owner = [&](StructDeclarationNode& specialization) {
				if (primary && primary->has_template_decl_id()) {
					specialization.set_canonical_specialization_owner_template_decl_id(primary->template_decl_id());
					specialization.set_outer_template_bindings(primary_class_declaration->outer_template_param_names(), template_args);
				}
			};
			// A namespace-owned full specialization whose name collides with a
			// distinct primary gets a qualified generated label. The unqualified
			// stem would give `one::Local<int>` and `two::Local<int>` one
			// type-map/symbol row before canonical identity is consulted. The
			// qualified spelling is only a label: the primary TemplateDeclId and
			// converted arguments still decide lookup, selection and caching.
			// Without a conflict the legacy name is kept so an identity-less
			// generated-name row still upgrades in place for self-referential
			// exact specializations (test_template_cycle_spelling_identity_ret0).
			const auto specialization_instance_name = [&]() {
				if (specialization_qi.hasNamespace() && primary_class_declaration != nullptr && !primary_class_declaration->is_nested() &&
					primary != nullptr && primary->has_template_decl_id() &&
					requireFrontendContext().templateDecls().hasConflictingPrimaryClassTemplate(
						specialization_qi.identifier_handle, primary->template_decl_id())) {
					const StringHandle qualified_primary = gNamespaceRegistry.buildQualifiedIdentifier(
						specialization_qi.namespace_handle, specialization_qi.identifier_handle);
					return StringTable::getOrInternStringHandle(get_namespace_qualified_specialization_name(qualified_primary, template_args));
				}
				return StringTable::getOrInternStringHandle(get_instantiated_class_name(template_name, template_args));
			};

			// Check for out-of-line member class definition: template<> class Foo<Args>::Bar { ... }
			// E.g., template<> class basic_ostream<char, char_traits<char>>::sentry { ... };
			// Register it so the body is re-parsed during template instantiation.
			if (peek() == "::"_tok) {
				auto scope_check = save_token_position();
				advance(); // consume '::'
				if (peek().is_identifier()) {
					discard_saved_token(scope_check);
					std::string_view member_class_name = peek_info().value();
					advance(); // consume member class name
					FLASH_LOG_FORMAT(Templates, Trace, "Out-of-line member class definition (full spec): {}::{}",
									 template_name, member_class_name);

					// Skip base class list if present
					if (peek() == ":"_tok) {
						advance();
						while (!peek().is_eof() && peek() != "{"_tok && peek() != ";"_tok) {
							advance();
						}
					}

					// Skip body if present
					if (peek() == "{"_tok) {
						skip_balanced_braces();
					}

					// Consume trailing semicolon
					consume(";"_tok);

					// Register the out-of-line nested class definition
					// struct_keyword_pos points at the struct/class keyword so parse_struct_declaration()
					// can re-parse "struct Wrapper<T>::Nested { ... }" during instantiation.
					// For full specializations (template<>), store the concrete template_args so the
					// nested class is only applied when instantiation arguments match.
					TemplateParameterVector out_of_line_template_params;
					out_of_line_template_params.reserve(template_param_nodes.size());
					for (const TemplateParameterNode& template_param : template_param_nodes) {
						out_of_line_template_params.push_back(template_param);
					}
					gTemplateRegistry.registerOutOfLineNestedClass(template_name, OutOfLineNestedClass{
																					  out_of_line_template_params,
																					  StringTable::getOrInternStringHandle(member_class_name),
																					  struct_keyword_pos, template_param_names, is_class,
																					  context_.getCurrentPackAlignment(),
																					  template_args	// concrete specialization args (e.g., <int>)
																				  });
					FLASH_LOG_FORMAT(Templates, Trace, "Registered out-of-line nested class (full spec): {}::{}",
									 template_name, member_class_name);

					// Reset parsing context flags
					parsing_template_class_ = false;

					return saved_position.success();
				}
				// Not an identifier after '::' - restore parser position
				restore_token_position(scope_check);
			}

			// struct_keyword_pos was only needed for OOL nested class registration above;
			// discard it so it doesn't leak in all other specialization paths.
			discard_saved_token(struct_keyword_pos);

			// Check for forward declaration: template<> struct ClassName<Args>;
			if (peek() == ";"_tok) {
				advance(); // consume ';'

				// For forward declarations, just register the type name and return
				// The instantiated name includes the template arguments
				auto instantiated_name = specialization_instance_name();

				// Create a minimal struct node
				auto [struct_node, struct_ref] = emplace_node_ref<StructDeclarationNode>(
					instantiated_name,
					is_class,
					is_union);

				publish_specialization_owner(struct_ref);

				// Register the type so it can be referenced later
				TypeInfo& struct_type_info = add_struct_type(instantiated_name, gSymbolTable.get_current_namespace_handle());

				// Store template instantiation metadata for O(1) lookup (Phase 6)
				auto template_args_info = convertToTemplateArgInfo(template_args);
				struct_type_info.setTemplateInstantiationInfo(
					QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
					template_args_info,
					publishedPrimaryId(primary));
				struct_type_info.setInstantiationContext({}, template_args_info, nullptr);

				// Register the specialization with the template registry and publish its
				// context-owned identity under the same resolved primary used for stamping.
				registerExactClassSpecializationWithIdentity(requireFrontendContext(), specialization_qi, primary, template_args, struct_node);

				FLASH_LOG_FORMAT(Templates, Trace, "Registered forward declaration for specialization: {}",
								 StringTable::getStringView(instantiated_name));

				// Reset parsing context flags
				parsing_template_class_ = false;

				return saved_position.success(struct_node);
			}

			// Now parse the class body as a regular struct
			// But we need to give it a unique name that includes the template arguments
			auto instantiated_name = specialization_instance_name();

			// Create a struct node with the instantiated name
			auto [struct_node, struct_ref] = emplace_node_ref<StructDeclarationNode>(
				instantiated_name,
				is_class,
				is_union);
			publish_specialization_owner(struct_ref);

			// Create struct type info first so we can reference it
			TypeInfo& struct_type_info = add_struct_type(instantiated_name, gSymbolTable.get_current_namespace_handle());

			// Store template instantiation metadata for O(1) lookup (Phase 6)
			auto template_args_info = convertToTemplateArgInfo(template_args);
			struct_type_info.setTemplateInstantiationInfo(
				QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
				template_args_info,
				publishedPrimaryId(primary));
			struct_type_info.setInstantiationContext({}, template_args_info, nullptr);

			// Create struct info in the cold arena - required before parsing static members
			StructTypeInfo* struct_info = &struct_type_info.emplaceStructInfo(instantiated_name, struct_ref.default_access(), is_union, gSymbolTable.get_current_namespace_handle());
			struct_info->declaration_node = &struct_ref;
			struct_info->classifyParticipation(StructEntityParticipation::ProgramEntity);

			// Parse base class list (if present): : public Base1, private Base2
			if (peek() == ":"_tok) {
				advance();  // consume ':'
				do {
					// Parse virtual keyword (optional)
					bool is_virtual_base = false;
					if (peek() == "virtual"_tok) {
						is_virtual_base = true;
						advance();
					}

					// Parse access specifier (optional, defaults to public for struct, private for class)
					AccessSpecifier base_access = is_class ? AccessSpecifier::Private : AccessSpecifier::Public;
					parse_base_access_specifier(base_access);

					// Check for virtual keyword after access specifier
					if (!is_virtual_base && peek() == "virtual"_tok) {
						is_virtual_base = true;
						advance();
					}

					// Parse base class name - could be qualified like ns::Base or simple like Base
					if (!peek().is_identifier()) {
						return ParseResult::error("Expected base class name", peek_info());
					}

					SaveHandle base_specifier_replay_position = save_token_position();
					Token base_name_token = advance();
					StringBuilder base_class_name_builder;
					base_class_name_builder.append(base_name_token.value());

					// Check for qualified name (e.g., ns::Base or std::false_type)
					while (peek() == "::"_tok) {
						advance(); // consume '::'

						if (!peek().is_identifier()) {
							return ParseResult::error("Expected identifier after '::'", peek_info());
						}
						auto next_name_token = advance(); // consume the identifier

						base_class_name_builder.append("::"sv);
						base_class_name_builder.append(next_name_token.value());
						base_name_token = next_name_token;  // Update for error reporting

						FLASH_LOG_FORMAT(Parser, Debug, "Parsing qualified base class name in full specialization: {}", base_class_name_builder.preview());
					}

					BaseClassTarget base_target{base_class_name_builder.commit(), nullptr};
					std::vector<ASTNode> template_arg_nodes;
					std::optional<TemplateArgumentVector> base_template_args_opt;

					// Check if this is a template base class (e.g., Base<T>)
					if (peek() == "<"_tok) {
							// Parse template arguments
						base_template_args_opt = parse_explicit_template_arguments(&template_arg_nodes);
						if (!base_template_args_opt.has_value()) {
							return ParseResult::error("Failed to parse template arguments for base class", peek_info());
						}

							// Consume optional ::member type access and ... pack expansion
						auto post_info_opt = consume_base_class_qualifiers_after_template_args();
						if (!post_info_opt.has_value()) {
							return ParseResult::error("Expected member name after ::", current_token_);
						}
						auto post_info = *post_info_opt;

						TemplateArgumentVector base_template_args = *base_template_args_opt;

						// Check if any template arguments are dependent
						bool has_dependent_args = post_info.is_pack_expansion;
						for (const auto& arg : base_template_args) {
							if (arg.is_dependent) {
								has_dependent_args = true;
								break;
							}
						}

						// If template arguments are dependent, we're inside a template declaration
						if (has_dependent_args) {
							FLASH_LOG_FORMAT(Templates, Trace, "Base class {} has dependent template arguments - deferring resolution", base_target.name);

							auto arg_infos = build_template_arg_infos(base_template_args, template_arg_nodes);

							StringHandle template_name_handle = StringTable::getOrInternStringHandle(base_target.name);
							auto [replay_definition_lookup_context, replay_template_parameters] =
								buildDeferredBaseReplayMetadata(
									base_name_token,
									struct_ref.name());
							struct_ref.add_deferred_template_base_class(
								template_name_handle,
								std::move(arg_infos),
								std::move(post_info.member_type_chain),
								base_access,
								is_virtual_base,
								post_info.is_pack_expansion,
								base_specifier_replay_position,
								replay_definition_lookup_context,
								std::move(replay_template_parameters));
							continue;  // Skip to next base class or exit loop
						}

						ParseResult resolution = resolveTemplateBase(base_target, base_template_args, post_info, base_name_token);
						if (resolution.is_error()) {
							return resolution;
						}
					}

					// Validate and add the base class
					ParseResult result = resolveAndAddBaseClass(base_target, struct_ref, *struct_info, base_access, is_virtual_base, base_name_token);
					if (result.is_error()) {
						return result;
					}
				} while (consume(","_tok));
			}

			// Expect opening brace
			if (!consume("{"_tok)) {
				return ParseResult::error("Expected '{' after class name in specialization", peek_info());
			}

			// Parse class members (simplified - reuse struct parsing logic)
			// For now, we'll parse a simple class body
			AccessSpecifier current_access = struct_ref.default_access();

			// Set up member function context so functions know they're in a class.
			// RAII guard ensures the stack entry is always popped, even on early returns.
			member_function_context_stack_.push_back({
				instantiated_name,
				struct_type_info.type_index_,
				&struct_ref,
				nullptr	// local_struct_info - not needed during template instantiation
			});
			auto pop_member_ctx_guard = [this](void*) {
				if (!member_function_context_stack_.empty())
					member_function_context_stack_.pop_back();
			};
			std::unique_ptr<void, decltype(pop_member_ctx_guard)> member_ctx_scope(
				reinterpret_cast<void*>(1), pop_member_ctx_guard);

			// Set up struct parsing context so member typedef/using registrations
			// build struct-qualified names (e.g., "SpecName$HASH::char_type").
			// Without this, member typedefs from different specializations of the same
			// template (e.g., char_traits<char>::char_type and char_traits<wchar_t>::char_type)
			// both register under the simple name "char_type" and only the first survives.
			// RAII guard ensures the stack entry is always popped, even on early returns.
			StructParsingContext specialization_struct_context{
				StringTable::getStringView(instantiated_name),
				&struct_ref,
				struct_info,
				gSymbolTable.get_current_namespace_handle(),
				{}};
			specialization_struct_context.injected_class_pattern_node = &struct_ref;
			specialization_struct_context.injected_class_lookup_declaration =
				primary_class_declaration;
			struct_parsing_context_stack_.push_back(specialization_struct_context);
			auto pop_struct_ctx_guard = [this](void*) {
				if (!struct_parsing_context_stack_.empty())
					struct_parsing_context_stack_.pop_back();
			};
			std::unique_ptr<void, decltype(pop_struct_ctx_guard)> struct_ctx_scope(
				reinterpret_cast<void*>(1), pop_struct_ctx_guard);

			while (!peek().is_eof() && peek() != "}"_tok) {
				// Skip empty declarations (bare ';' tokens) - valid in C++
				if (peek() == ";"_tok) {
					advance();
					continue;
				}

				// Check for access specifiers
				if (peek().is_keyword()) {
					if (peek() == "public"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'public'", peek_info());
						}
						current_access = AccessSpecifier::Public;
						continue;
					} else if (peek() == "private"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'private'", peek_info());
						}
						current_access = AccessSpecifier::Private;
						continue;
					} else if (peek() == "protected"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'protected'", peek_info());
						}
						current_access = AccessSpecifier::Protected;
						continue;
					} else if (peek() == "static_assert"_tok) {
						// Handle static_assert inside class body
						auto static_assert_result = parse_static_assert();
						if (static_assert_result.is_error()) {
							return static_assert_result;
						}
						continue;
					} else if (peek() == "enum"_tok) {
						// Handle enum declaration inside class body
						auto enum_result = parse_enum_declaration();
						if (enum_result.is_error()) {
							return enum_result;
						}
						if (auto enum_node = enum_result.node(); enum_node.has_value() && enum_node->is<EnumDeclarationNode>()) {
							addUnscopedEnumEnumeratorsAsStaticMembers(struct_ref, struct_info, enum_node->as<EnumDeclarationNode>(), current_access);
						}
						continue;
					} else if (peek() == "using"_tok) {
						// Handle type alias inside class body: using value_type = T;
						auto alias_result = parse_member_type_alias("using", &struct_ref, current_access);
						if (alias_result.is_error()) {
							return alias_result;
						}
						continue;
					} else if (peek() == "typedef"_tok) {
						// Handle typedef inside class body: typedef T _Type;
						auto alias_result = parse_member_type_alias("typedef", &struct_ref, current_access);
						if (alias_result.is_error()) {
							return alias_result;
						}
						continue;
					} else if (peek() == "template"_tok) {
						// Handle member function template or member template alias
						auto template_result = parse_member_template_or_function(struct_ref, current_access);
						if (template_result.is_error()) {
							return template_result;
						}
						// Register template friend classes (e.g., template<typename T> friend struct Foo;)
						if (auto result_node = template_result.node()) {
							if (result_node->is<FriendDeclarationNode>()) {
							}
						}
						continue;
					} else if (peek() == "static"_tok) {
						// Handle static members: static const int size = 10;
						advance(); // consume "static"

						auto static_result = parse_static_member_block(
							instantiated_name,
							struct_ref,
							struct_info,
							current_access,
							currentTemplateParamNames(),
							/*use_struct_type_info=*/false,
							/*add_functions_to_ast_nodes=*/true);
						if (static_result.is_error()) {
							return static_result;
						}
						continue;
					} else if (peek() == "struct"_tok || peek() == "class"_tok || peek() == "union"_tok) {
						SaveHandle nested_pos = save_token_position();
						const Token class_key = advance();
						skip_cpp_attributes();
						if (peek() == "{"_tok) {
							advance();
							const ParseResult anonymous = parse_anonymous_union_member_body(struct_ref, class_key.value() == "union"sv, current_access);
							if (anonymous.is_error()) {
								return anonymous;
							}
							discard_saved_token(nested_pos);
							continue;
						}
						if (peek().is_identifier()) {
							advance();
							if (peek() == "{"_tok || peek() == ";"_tok || peek() == ":"_tok || peek() == "final"_tok) {
								restore_token_position(nested_pos);
								const StringHandle owner = getStructQualifiedNameForRegistration(struct_ref);
								const ParseResult nested = parseNestedClassDeclaration(struct_ref, *struct_info, owner, current_access);
								if (nested.is_error()) {
									return nested;
								}
								continue;
							}
						}
						restore_token_position(nested_pos);
					} else if (peek() == "friend"_tok) {
						// Handle friend declarations inside full specialization body
						auto friend_result = parse_friend_declaration();
						if (friend_result.is_error()) {
							return friend_result;
						}

						// Register friend in AST and StructTypeInfo
						if (auto friend_node = friend_result.node()) {
							struct_ref.add_friend(*friend_node);
						}
						continue;
					}
				}

				// Check for constructor (identifier matching template name followed by '(')
				// In full specializations, the constructor uses the base template name (e.g., "Calculator"),
				// not the instantiated name (e.g., "Calculator_int")
				// Must skip specifiers like constexpr, explicit, inline first
				SaveHandle saved_pos = save_token_position();
				bool found_constructor = false;
				bool ctor_is_constexpr = false;
				bool ctor_is_explicit = false;
				ExprId ctor_explicit_condition{};
				{
					// Skip declaration specifiers (constexpr, inline, etc.)
					auto specs = parse_declaration_specifiers();
					ctor_is_constexpr = specs.is_constexpr();
					// Also skip 'explicit' which is constructor-specific
					while (peek() == "explicit"_tok) {
						ctor_is_explicit = parseExplicitSpecifier(ctor_explicit_condition);
					}
				}
				if (!peek().is_eof() && peek().is_identifier() &&
					peek_info().value() == template_name) {
					// Look ahead to see if this is a constructor
					Token name_token = advance();
					std::string_view ctor_name = name_token.value();

					if (peek() == "("_tok) {
						// Discard saved position since we're using this as a constructor
						discard_saved_token(saved_pos);
						found_constructor = true;

						// This is a constructor - use instantiated_name as the struct name
						auto [ctor_node, ctor_ref] = emplace_node_ref<ConstructorDeclarationNode>(instantiated_name, StringTable::getOrInternStringHandle(ctor_name));

						// Apply specifiers detected during lookahead
						ctor_ref.set_constexpr(ctor_is_constexpr);
						ctor_ref.set_explicit(ctor_is_explicit);
						ctor_ref.set_explicit_condition(ctor_explicit_condition);

						// Collect constructor header data into ParsedFunctionHeader (Priority 5)
						FlashCpp::ParsedFunctionHeader header;
						header.name_token = name_token;

						// Parse parameters into the unified header struct
						auto param_result = parse_parameter_list(header.params);
						if (param_result.is_error()) {
							return param_result;
						}

						// Apply parsed parameters to the constructor node
						for (const auto& param : header.params.parameters) {
							ctor_ref.add_parameter_node(param);
						}
						ctor_ref.set_is_variadic(header.params.is_variadic);

						// Enter scope with RAII guard; all paths exit through the guard (Priority 5)
						FlashCpp::SymbolTableScope ctor_scope(ScopeType::Function);

						// Register parameters in symbol table using shared helper.
						// Per C++20 [basic.scope.param], parameters must be in scope before parsing
						// noexcept and trailing requires clause (which may reference parameter names).
						register_parameters_in_scope(ctor_ref.parameter_nodes());

						// Parse noexcept and trailing requires clause after params are in scope
						ParseResult exception_specifier_result = parse_constructor_exception_specifier(ctor_ref, ctor_ref.parameter_nodes());
						if (exception_specifier_result.is_error()) {
							return exception_specifier_result;
						}
						if (auto req = parse_trailing_requires_clause(RequiresClauseDiagnosticMode::Emit)) {
							ctor_ref.set_requires_clause(*req);
						}

						// Skip GCC __attribute__ between specifiers and initializer list
						skip_gcc_attributes();

						// Check for function-try-block with member initializer list: "try : member(val) { ... }"
						// Per [dcl.fct.def.general]: consume "try" before the ":" initializer list
						bool has_function_try = false;
						if (peek() == "try"_tok && peek(1) == ":"_tok) {
							advance();  // consume 'try'
							has_function_try = true;
						}

						// Parse member initializer list if present
						if (peek() == ":"_tok) {
							advance();  // consume ':'

							while (peek() != "{"_tok &&
								   peek() != ";"_tok) {
								auto init_name_token = advance();
								if (init_name_token.type() != Token::Type::Identifier) {
									return ParseResult::error("Expected member or base class name in initializer list", init_name_token);
								}

								std::string_view init_name = init_name_token.value();

								// Handle namespace-qualified base class names: std::optional<_Tp>{...}
								init_name = consume_qualified_name_suffix(init_name);

								// Check for template arguments: Tuple<Rest...>(...)
								if (peek() == "<"_tok) {
									// Parse and skip template arguments - they're part of the base class name
									auto init_template_args_opt = parse_explicit_template_arguments();
									if (!init_template_args_opt.has_value()) {
										return ParseResult::error("Failed to parse template arguments in initializer", peek_info());
									}
									// Modify init_name to include instantiated template name if needed
									// For now, we just consume the template arguments and continue
								}

								bool is_paren = peek() == "("_tok;
								bool is_brace = peek() == "{"_tok;

								if (!is_paren && !is_brace) {
									return ParseResult::error("Expected '(' or '{' after initializer name", peek_info());
								}

								advance();  // consume '(' or '{'
								TokenKind close_kind = [is_paren]() { if (is_paren) return ")"_tok; return "}"_tok; }();

								std::vector<ASTNode> init_args;
								if (peek() != close_kind) {
									do {
										ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
										if (arg_result.is_error()) {
											return arg_result;
										}
										if (auto arg_node = arg_result.node()) {
											// Check for pack expansion: expr...
											if (peek() == "..."_tok) {
												Token ellipsis_token = peek_info();
												advance(); // consume '...'
												ExpressionNode& pack_expansion = gChunkedAnyStorage.emplace_back<ExpressionNode>(
													PackExpansionExprNode(*arg_node, ellipsis_token));
												init_args.push_back(ASTNode(&pack_expansion));
												continue;
											}
											init_args.push_back(*arg_node);
										}
									} while (consume(","_tok));
								}

								if (!consume(close_kind)) {
									return ParseResult::error(is_paren ? "Expected ')' after initializer arguments" : "Expected '}' after initializer arguments", peek_info());
								}

								// Check if this is a base class or member initializer
								bool is_base_init = false;
								{
									StringHandle init_name_handle = StringTable::getOrInternStringHandle(init_name);
									for (const auto& base : struct_ref.base_classes()) {
										if (base.name == init_name) {
											is_base_init = true;
											ctor_ref.add_base_initializer(init_name_handle, std::move(init_args));
											break;
										}
									}
									if (!is_base_init) {
										for (const auto& deferred_base : struct_ref.deferred_template_base_classes()) {
											if (deferred_base.base_template_name == init_name_handle) {
												is_base_init = true;
												ctor_ref.add_base_initializer(init_name_handle, std::move(init_args));
												break;
											}
										}
									}
								}
								if (!is_base_init) {
									// Member initializer
									if (is_brace && init_args.empty()) {
										// Empty brace-init (e.g., arr{}): C++ requires value-initialization
										auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
										ctor_ref.add_member_initializer(init_name, init_list_node);
									} else if (is_brace && init_args.size() > 1) {
										// Multiple brace-init args (e.g., arr{a, b, c}): wrap in InitializerListNode
										auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
										for (auto& arg : init_args) {
											init_list_ref.add_initializer(arg);
										}
										ctor_ref.add_member_initializer(init_name, init_list_node);
									} else if (!init_args.empty()) {
										ctor_ref.add_member_initializer(init_name, init_args[0]);
									}
								}

								if (!consume(","_tok)) {
									break;
								}
							}
						}

						// Check for = default or = delete
						bool is_defaulted = false;
						bool is_deleted = false;
						if (peek() == "="_tok) {
							advance(); // consume '='

							if (peek().is_keyword()) {
								if (peek() == "default"_tok) {
									advance();
									is_defaulted = true;

									if (!consume(";"_tok)) {
										return ParseResult::error("Expected ';' after '= default'", peek_info());
									}

									ctor_ref.set_is_implicit(true);
									ctor_ref.set_is_explicitly_defaulted(true);
									ctor_ref.set_was_defaulted_on_first_declaration(true);
									ctor_ref.set_is_inline(true);
									auto [block_node, block_ref] = create_node_ref(BlockNode());
									ctor_ref.set_definition(block_node);
								} else if (peek() == "delete"_tok) {
									advance();
									is_deleted = true;

									if (!consume(";"_tok)) {
										return ParseResult::error("Expected ';' after '= delete'", peek_info());
									}

									// Determine what kind of constructor this is based on parameters
									size_t num_params = ctor_ref.parameter_nodes().size();
									bool is_copy_ctor = false;
									bool is_move_ctor = false;

									if (num_params == 1) {
										// Check if the parameter is a reference to this type
										const auto& param = ctor_ref.parameter_nodes()[0];
										if (param.is<DeclarationNode>()) {
											const auto& param_decl = param.as<DeclarationNode>();
											const auto& type_node = param_decl.type_node();
											if (type_node.has_value() && type_node.is<TypeSpecifierNode>()) {
												const auto& type_spec = type_node.as<TypeSpecifierNode>();
												std::string_view param_type_name = type_spec.token().value();
												// For template specializations, match against base template name
												if (param_type_name == template_name ||
													param_type_name == instantiated_name) {
													if (type_spec.is_rvalue_reference()) {
														is_move_ctor = true;
													} else if (type_spec.is_reference()) {
														is_copy_ctor = true;
													}
												}
											}
										}
									}

									// Mark the deleted constructor in the struct AST node
									if (is_copy_ctor) {
										struct_ref.mark_deleted_copy_constructor();
										FLASH_LOG(Templates, Trace, "Marked copy constructor as deleted in struct: ", instantiated_name);
									} else if (is_move_ctor) {
										struct_ref.mark_deleted_move_constructor();
										FLASH_LOG(Templates, Trace, "Marked move constructor as deleted in struct: ", instantiated_name);
									} else {
										// Default constructor (no params or only optional params)
										struct_ref.mark_deleted_default_constructor();
										FLASH_LOG(Templates, Trace, "Marked default constructor as deleted in struct: ", instantiated_name);
									}

									continue;
								} else {
									return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
								}
							} else {
								return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
							}
						}

						// Parse constructor body if present.
						// has_function_try: "try :" form was detected above — "try" already consumed, peek is "{".
						// Normal: peek is "{" or "try" (try-block without init list).
						if (!is_defaulted && !is_deleted && (peek() == "{"_tok || peek() == "try"_tok || has_function_try)) {
							ctor_ref.set_is_inline(true);
							// Parse the constructor body immediately rather than delaying
							// This avoids pointer invalidation issues with delayed parsing
							ParseResult block_result;
							if (has_function_try) {
								// "try" was already consumed; peek is now "{". Parse the body block,
								// then catch clauses, and wrap in a TryStatementNode (ctor implicit rethrow).
								block_result = parse_block();
								if (!block_result.is_error() && block_result.node().has_value()) {
									std::vector<ASTNode> catch_clauses;
									while (peek() == "catch"_tok) {
										auto clause_result = parse_one_catch_clause(catch_clauses);
										if (clause_result.is_error()) {
											return clause_result;
										}
									}
									if (catch_clauses.empty()) {
										return ParseResult::error("Expected at least one 'catch' clause after function-try-block", current_token_);
									}
									ASTNode try_node = make_try_block_body(*block_result.node(), std::move(catch_clauses), Token(), true /* is_ctor_or_dtor */);
									block_result = ParseResult::success(try_node);
								}
							} else {
								block_result = parse_function_body(true /* is_ctor_or_dtor */);
							}

							if (block_result.is_error()) {
								return block_result;
							}

							if (auto block = block_result.node()) {
								ctor_ref.set_definition(*block);
							}
						} else if (!is_defaulted && !is_deleted && !consume(";"_tok)) {
							return ParseResult::error("Expected '{', ';', '= default', or '= delete' after constructor declaration", peek_info());
						} else if (!is_defaulted && !is_deleted) {
						}

						struct_ref.add_constructor(ctor_node, current_access);

						// Add to AST for code generation
						// Full specializations are not template patterns - they need their constructors emitted
						appendUserNode(ctor_node);
						continue;
					} else {
						// Not a constructor, restore position
						restore_token_position(saved_pos);
					}
				} else {
					// Not a constructor (identifier didn't match), restore position
					// to before specifiers were consumed during lookahead
					restore_token_position(saved_pos);
				}
				if (found_constructor)
					continue;

				// Check for destructor (~StructName followed by '(')
				// Use save/restore so specifiers are not lost if this is NOT a destructor
				{
					SaveHandle dtor_saved_pos = save_token_position();
					auto dtor_leading_specs = parse_member_leading_specifiers(nullptr);
					bool dtor_is_virtual = !!(dtor_leading_specs & FlashCpp::MLS_Virtual);
					if (peek() == "~"_tok) {
						discard_saved_token(dtor_saved_pos);
						advance();  // consume '~'

						auto name_token_opt = advance();
						if (name_token_opt.type() != Token::Type::Identifier ||
							name_token_opt.value() != template_name) {
							return ParseResult::error("Expected struct name after '~' in destructor", name_token_opt);
						}
						Token dtor_name_token = name_token_opt;
						std::string_view dtor_name = dtor_name_token.value();

						if (!consume("("_tok)) {
							return ParseResult::error("Expected '(' after destructor name", peek_info());
						}

						if (!consume(")"_tok)) {
							return ParseResult::error("Destructor cannot have parameters", peek_info());
						}

						auto [dtor_node, dtor_ref] = emplace_node_ref<DestructorDeclarationNode>(instantiated_name, StringTable::getOrInternStringHandle(dtor_name));
						dtor_ref.set_is_constexpr(dtor_leading_specs & FlashCpp::MLS_Constexpr);

					// Parse trailing specifiers (noexcept, override, final, = default, = delete, etc.)
						FlashCpp::MemberQualifiers dtor_member_quals;
						FlashCpp::FunctionSpecifiers dtor_func_specs;
						auto dtor_specs_result = parse_function_trailing_specifiers(dtor_member_quals, dtor_func_specs);
						if (dtor_specs_result.is_error()) {
							return dtor_specs_result;
						}

					// Apply specifiers (default is already noexcept(true) per C++11)
						applyParsedDestructorNoexcept(dtor_ref, dtor_func_specs);

						bool is_defaulted = dtor_func_specs.is_defaulted();
						bool is_deleted = dtor_func_specs.is_deleted();

					// Handle defaulted destructors
						if (is_defaulted) {
							if (!consume(";"_tok)) {
								return ParseResult::error("Expected ';' after '= default'", peek_info());
							}

							dtor_ref.set_was_defaulted_on_first_declaration(true);
							dtor_ref.set_is_inline(true);
							auto [block_node, block_ref] = create_node_ref(BlockNode());
							NameMangling::MangledName mangled = NameMangling::generateMangledNameFromNode(dtor_ref);
							dtor_ref.set_mangled_name(mangled);
							dtor_ref.set_definition(block_node);

							struct_ref.add_destructor(dtor_node, current_access, dtor_is_virtual);
							continue;
						}

					// Handle deleted destructors
						if (is_deleted) {
							if (!consume(";"_tok)) {
								return ParseResult::error("Expected ';' after '= delete'", peek_info());
							}
							continue;
						}

					// Parse function body if present (handles both '{...}' and function-try-blocks 'try{...}catch...').
						if (peek() == "{"_tok || peek() == "try"_tok) {
							dtor_ref.set_is_inline(true);
							SaveHandle body_start = save_token_position();
							skip_function_body();  // skip '{...}' or 'try{...}catch(...){...}'

							delayed_function_bodies_.push_back({
								nullptr,	 // member_func_ref
								body_start,
								{},		// initializer_list_start (not used)
								instantiated_name,
								struct_type_info.type_index_,
								&struct_ref,
								false,	   // has_initializer_list
								false,	   // is_constructor
								true,	  // is_destructor
								nullptr,	 // ctor_node
								&dtor_ref,  // dtor_node
								{}  // no template parameter names for specializations
							});
						} else if (!consume(";"_tok)) {
							return ParseResult::error("Expected '{', 'try', or ';' after destructor declaration", peek_info());
						}

						struct_ref.add_destructor(dtor_node, current_access, dtor_is_virtual);
						continue;
					} else {
					// Not a destructor - restore position so specifiers are not lost
						restore_token_position(dtor_saved_pos);
					}
				} // end destructor check scope

				// Special handling for conversion operators: operator type()
				// Conversion operators don't have a return type, so we need to detect them early
				// Skip specifiers (constexpr, explicit, inline) first, then check for 'operator'
				ParseResult member_result;
				FlashCpp::MemberLeadingSpecifiers conv_specs;
				ExprId conv_explicit_condition{};
				{
					SaveHandle conv_saved = save_token_position();
					bool found_conversion_op = false;
					conv_specs = parse_member_leading_specifiers(&conv_explicit_condition);
					if (peek() == "operator"_tok) {
						// Check if this is a conversion operator (not operator() or operator<< etc.)
						// Conversion operators have: operator type-name ()
						SaveHandle op_saved = save_token_position();
						Token operator_keyword_token = peek_info();
						advance(); // consume 'operator'

						// If next token is not '(' and not an operator symbol, it's likely a conversion operator
						bool is_conversion = false;
						if (peek() != "("_tok &&
							!peek().is_operator() &&
							peek() != "["_tok && peek() != "new"_tok && peek() != "delete"_tok) {
							// Try to parse the target type
							auto type_result = parse_type_specifier();
							if (!type_result.is_error() && type_result.node().has_value()) {
								TypeSpecifierNode& target_type = type_result.node()->as<TypeSpecifierNode>();

								// Consume pointer/reference modifiers: operator _Tp&(), operator _Tp*(), etc.
								consume_conversion_operator_target_modifiers(target_type);

								// Check for ()
								if (peek() == "("_tok) {
									is_conversion = true;

									StringBuilder op_name_builder;
									op_name_builder.append("operator ");
									op_name_builder.append(target_type.getReadableString());
									std::string_view operator_name = op_name_builder.commit();

									Token identifier_token = Token(Token::Type::Identifier, operator_name,
																   operator_keyword_token.line(), operator_keyword_token.column(),
																   operator_keyword_token.file_index());

									ASTNode decl_node = emplace_node<DeclarationNode>(
										type_result.node().value(),
										identifier_token);

									discard_saved_token(op_saved);
									discard_saved_token(conv_saved);
									member_result = ParseResult::success(decl_node);
									found_conversion_op = true;
								}
							}
						}
						if (!is_conversion) {
							restore_token_position(op_saved);
						}
					}
					if (!found_conversion_op) {
						restore_token_position(conv_saved);
						// Parse member declaration (use same logic as regular struct parsing)
						member_result = parse_type_and_name(CVQualifier::None);
					}
				}
				if (member_result.is_error()) {
					return member_result;
				}

				if (!member_result.node().has_value()) {
					return ParseResult::error("Expected member declaration", peek_info());
				}

				// Check if this is a member function (either still needing parameter parsing or
				// already fully parsed by parse_declarator) or a data member.
				if (member_result.node()->is<FunctionDeclarationNode>() || peek() == "("_tok) {
					// This is a member function
					FunctionDeclarationNode* parsed_func_decl = nullptr;
					DeclarationNode* parsed_decl_node = nullptr;
					auto parsed_member_result = parse_member_function_declarator_result(member_result, parsed_func_decl, parsed_decl_node);
					if (parsed_member_result.is_error()) {
						return parsed_member_result;
					}

					DeclarationNode& decl_node = *parsed_decl_node;
					FunctionDeclarationNode& func_decl = *parsed_func_decl;
					DeclarationNode& func_decl_node = func_decl.decl_node();

					// Create a new FunctionDeclarationNode with member function info
					auto [member_func_node, member_func_ref] =
						emplace_node_ref<FunctionDeclarationNode>(func_decl_node, instantiated_name);
					member_func_ref.set_is_noreturn(func_decl.is_noreturn());

					// Copy parameters from the parsed function
					for (const auto& param : func_decl.parameter_nodes()) {
						member_func_ref.add_parameter_node(param);
					}

					// Copy function body if it exists
					auto definition_opt = func_decl.get_definition();
					if (definition_opt.has_value()) {
						member_func_ref.set_definition(definition_opt.value());
					}

					// Apply leading specifiers to the member function
					member_func_ref.set_is_constexpr(conv_specs & FlashCpp::MLS_Constexpr);
					member_func_ref.set_is_consteval(conv_specs & FlashCpp::MLS_Consteval);
					member_func_ref.set_is_inline(conv_specs & FlashCpp::MLS_Inline);
					if (conv_specs & FlashCpp::MLS_NoReturn) {
						member_func_ref.set_is_noreturn(true);
					}
					member_func_ref.set_is_explicit(static_cast<bool>(conv_specs & FlashCpp::MLS_Explicit));
					member_func_ref.set_explicit_condition(conv_explicit_condition);

					// Parse trailing specifiers (const, volatile, &, &&, noexcept, override, final)
					FlashCpp::MemberQualifiers member_quals;
					FlashCpp::FunctionSpecifiers func_specs;
					auto specs_result = parse_function_trailing_specifiers(member_quals, func_specs, member_func_ref.parameter_nodes());
					if (specs_result.is_error()) {
						return specs_result;
					}

					auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
					if (trailing_return_result.is_error()) {
						return trailing_return_result;
					}
					if (auto signature_result = validateMemberOperatorSignature(member_func_ref);
						signature_result.is_error()) {
						return signature_result;
					}

					member_func_ref.set_is_const_member_function(member_quals.is_const());
					member_func_ref.set_is_volatile_member_function(member_quals.is_volatile());
					member_func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);

					// Propagate noexcept specifier to the function declaration node
					applyParsedNoexcept(member_func_ref, func_specs);

					// Check for function body and use delayed parsing
					if (peek() == "{"_tok) {
						member_func_ref.set_is_inline(true);
						// Save position at start of body
						SaveHandle body_start = save_token_position();

						// Skip over the function body by counting braces
						skip_balanced_braces();

						// Record for delayed parsing
						delayed_function_bodies_.push_back({
							&member_func_ref,
							body_start,
							{},		// initializer_list_start (not used)
							instantiated_name,
							struct_type_info.type_index_,
							&struct_ref,
							false,	   // has_initializer_list
							false,  // is_constructor
							false,  // is_destructor
							nullptr,	 // ctor_node
							nullptr,	 // dtor_node
							{}  // no template parameter names for specializations
						});
					} else {
						// No body - expect semicolon
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected '{' or ';' after member function declaration", peek_info());
						}
					}

					// Add to struct
					struct_ref.add_member_function(
						member_func_node,
						current_access,
						!!(conv_specs & FlashCpp::MLS_Virtual) || func_specs.is_virtual,
						func_specs.is_pure_virtual(),
						func_specs.is_override,
						func_specs.is_final,
						member_quals.cv_qualifier);

					// Also add to StructTypeInfo so out-of-line definitions can find the declaration
					if (struct_info) {
						StringHandle func_name_handle = decl_node.identifier_token().handle();
						// Set is_const_member_function on the node so propagateAstProperties derives cv_qualifier.
						member_func_ref.set_is_const_member_function(member_quals.is_const());
						member_func_ref.set_is_volatile_member_function(member_quals.is_volatile());
						member_func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);
						struct_info->addMemberFunction(func_name_handle, member_func_node,
													   current_access,
													   !!(conv_specs & FlashCpp::MLS_Virtual) || func_specs.is_virtual,
													   func_specs.is_pure_virtual(), func_specs.is_override, func_specs.is_final);
						// cv_qualifier is now auto-derived by propagateAstProperties
					}

					// Add to AST for code generation
					// Full specializations are not template patterns - they need their member functions emitted
					appendUserNode(member_func_node);
				} else {
					// This is a data member
					std::optional<ASTNode> default_initializer;

					// Get the type from the member declaration
					if (!member_result.node()->is<DeclarationNode>()) {
						return ParseResult::error("Expected declaration node for member", peek_info());
					}
					const DeclarationNode& decl_node = member_result.node()->as<DeclarationNode>();
					const TypeSpecifierNode& type_spec = decl_node.type_specifier_node();
					std::optional<size_t> bitfield_width;
					std::optional<ASTNode> bitfield_width_expr;

					// Handle bitfield declarations: int x : 5;
					if (auto width_result = parse_bitfield_width(bitfield_width, &bitfield_width_expr); width_result.is_error()) {
						return width_result;
					}

					// Check for member initialization with '=' (C++11 feature)
					if (peek() == "="_tok) {
						advance(); // consume '='

						// Parse the initializer expression
						auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
						if (init_result.is_error()) {
							return init_result;
						}
						if (init_result.node().has_value()) {
							default_initializer = *init_result.node();
						}
					}

					bool has_no_unique_address = !!(conv_specs & FlashCpp::MLS_NoUniqueAddress);
					struct_ref.add_member(*member_result.node(), current_access, default_initializer, bitfield_width, bitfield_width_expr,
										  has_no_unique_address);

					// Handle comma-separated declarations (e.g., int x, y, z;)
					while (peek() == ","_tok) {
						advance(); // consume ','

						// Parse the next member name
						auto next_member_name = advance();
						if (next_member_name.type() != Token::Type::Identifier) {
							return ParseResult::error("Expected member name after comma", peek_info());
						}

						std::optional<size_t> additional_bitfield_width;
						std::optional<ASTNode> additional_bitfield_width_expr;
						// Handle bitfield declarations: int x, y : 3;
						if (auto width_result = parse_bitfield_width(additional_bitfield_width, &additional_bitfield_width_expr); width_result.is_error()) {
							return width_result;
						}

						// Check for optional initialization
						std::optional<ASTNode> additional_init;
						if (peek() == "="_tok) {
							advance(); // consume '='
							auto init_result = parse_expression(2, ExpressionContext::Normal);
							if (init_result.is_error()) {
								return init_result;
							}
							if (init_result.node().has_value()) {
								additional_init = *init_result.node();
							}
						}

						// Create declaration with same type
						ASTNode next_member_decl = emplace_node<DeclarationNode>(
							emplace_node<TypeSpecifierNode>(type_spec),
							next_member_name);
						struct_ref.add_member(next_member_decl, current_access, additional_init, additional_bitfield_width, additional_bitfield_width_expr,
											  has_no_unique_address);
					}

					// Consume semicolon
					if (!consume(";"_tok)) {
						return ParseResult::error("Expected ';' after member declaration", peek_info());
					}
				}

				// Consumed semicolon above in each branch
			}

			// Expect closing brace
			if (!consume("}"_tok)) {
				return ParseResult::error("Expected '}' after class body", peek_info());
			}

			// Pop member function context
			// (also done by RAII guard; explicit pop here ensures correct order before
			// the guard's destructor fires at function exit)
			member_function_context_stack_.pop_back();
			member_ctx_scope.release();

			// Pop struct parsing context (pushed before body parsing)
			struct_parsing_context_stack_.pop_back();
			struct_ctx_scope.release();
			skip_cpp_attributes();

			// Expect semicolon
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after class declaration", peek_info());
			}

			// struct_type_info and struct_info were already created above in the cold arena
			struct_type_info.attachStructInfo(*struct_info);
			struct_type_info.bindStructInfoOwnership();
			if (struct_type_info.getStructInfo()) {
				struct_type_info.fallback_size_bits_ = struct_type_info.getStructInfo()->sizeInBits().value;
			}

			// Get pointer to the struct info to add member information
			StructTypeInfo* struct_info_ptr = struct_type_info.getStructInfo();
			if (!struct_info_ptr) {
				// Defensive guard: if attachment above failed for any reason, bail out
				return ParseResult::error(
					"Internal error: missing struct info for specialization '" +
						std::string(StringTable::getStringView(instantiated_name)) + "'",
					peek_info());
			}

			// Add members to struct info
			for (const auto& member_decl : struct_ref.members()) {
				const DeclarationNode& decl = member_decl.declaration.as<DeclarationNode>();
				const TypeSpecifierNode& type_spec = decl.type_specifier_node();

				// Calculate member size and alignment
				auto [member_size, member_alignment] = calculateResolvedMemberSizeAndAlignment(type_spec, type_spec.type_index());
				size_t referenced_size_bits = type_spec.size_in_bits();

				if (!type_spec.is_pointer() && !type_spec.is_reference() && !type_spec.is_rvalue_reference()) {
					if (const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(type_spec.type_index())) {
						member_size = toSizeT(member_struct_info->sizeInBytes());
						referenced_size_bits = static_cast<size_t>(member_struct_info->sizeInBits().value);
						member_alignment = member_struct_info->alignment;
					}
				}

				ReferenceQualifier ref_qual = type_spec.reference_qualifier();
				if (ref_qual != ReferenceQualifier::None) {
					// Size and alignment were already set correctly above for references
					referenced_size_bits = referenced_size_bits ? referenced_size_bits : type_spec.size_in_bits();
				}
				// C++20 [dcl.ptr]/1: preserve pointee bounds bound by a
				// parenthesized declarator without scaling storage.
				std::vector<size_t> member_pointee_dimensions;
				const bool member_pointee_array_declarator =
					type_spec.has_pointee_array_declarator();
				if (member_pointee_array_declarator && !type_spec.array_dimensions().empty()) {
					member_pointee_dimensions.assign(
						type_spec.array_dimensions().begin(),
						type_spec.array_dimensions().end());
				}
				// Phase 7B: Intern member name and use StringHandle overload
				StringHandle member_name_handle = decl.identifier_token().handle();
				const TypeId canonical_member_type_id = importCanonicalStructMemberType(
					requireFrontendContext().canonicalTypes(), type_spec, false, member_pointee_array_declarator, member_pointee_dimensions);
				struct_info_ptr->addMember(
					member_name_handle,
					type_spec.type_index(),
					canonical_member_type_id,
					member_size,
					member_alignment,
					member_decl.access,
					member_decl.default_initializer,
					ref_qual,
					referenced_size_bits,
					false,
					member_pointee_dimensions,
					member_pointee_array_declarator,
					static_cast<int>(type_spec.runtime_pointer_depth()),
					member_decl.bitfield_width,
					type_spec.has_function_signature() ? std::optional(type_spec.function_signature()) : std::nullopt,
					member_decl.is_no_unique_address,
					type_spec.top_level_cv_qualifier());
			}

			// Add member functions to struct info
			bool has_constructor = false;
			for (const auto& member_func_decl : struct_ref.member_functions()) {
				if (member_func_decl.is_constructor) {
					has_constructor = true;
					// Add constructor to struct type info
					struct_info_ptr->addConstructor(
						member_func_decl.function_declaration,
						member_func_decl.access);
				} else if (member_func_decl.is_destructor) {
					// Add destructor to struct type info
					struct_info_ptr->addDestructor(
						member_func_decl.function_declaration,
						member_func_decl.access,
						member_func_decl.is_virtual);
				} else {
					const FunctionDeclarationNode* func_decl = get_function_decl_node(member_func_decl.function_declaration);
					if (!func_decl) {
						continue;  // Skip if we can't get the function declaration
					}
					const DeclarationNode& decl = func_decl->decl_node();

					// Phase 7B: Intern function name and use StringHandle overload
					StringHandle func_name_handle = decl.identifier_token().handle();
					struct_info_ptr->addMemberFunction(
						func_name_handle,
						member_func_decl.function_declaration,
						member_func_decl.access,
						member_func_decl.is_virtual,
						member_func_decl.is_pure_virtual,
						member_func_decl.is_override,
						member_func_decl.is_final);
				}
			}
			synthesize_implicit_copy_constructor_if_needed(
				*struct_info_ptr,
				struct_type_info.type_index_,
				struct_type_info,
				instantiated_name);
			synthesize_implicit_assignment_operators_if_needed(
				*struct_info_ptr, &struct_ref, struct_type_info.type_index_, struct_type_info, instantiated_name);

			// If no constructor was found, mark that we need a default one
			struct_info_ptr->needs_default_constructor = !has_constructor;
			FLASH_LOG(Templates, Trace, "Full spec ", instantiated_name, " has_constructor=", has_constructor);

			// Finalize the struct layout with base classes
			bool finalize_success;
			struct_info_ptr->setDeferredTemplateBases(
				struct_ref.deferred_template_base_classes());
			if (!struct_ref.base_classes().empty()) {
				finalize_success = struct_info_ptr->finalizeWithBases();
			} else {
				finalize_success = struct_info_ptr->finalize();
			}

			// Check for semantic errors during finalization
			if (!finalize_success) {
				return ParseResult::error(struct_info_ptr->getFinalizationError(), Token());
			}

			{
				CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
				const CanonicalTypeImport imported_specialization = importCanonicalClassTypeInfo(canonical_types, struct_type_info);
				if (imported_specialization.status == CanonicalTypeImportStatus::Supported) {
					(void)tryPublishCanonicalRecordProperties(canonical_types, imported_specialization.type, *struct_info_ptr);
					(void)tryPublishCanonicalClassBaseSchema(canonical_types, imported_specialization.type, *struct_info_ptr);
					(void)tryPublishCanonicalRecordConstructors(canonical_types, imported_specialization.type, struct_ref, *struct_info_ptr);
				}
			}

			// Parse delayed function bodies for specialization member functions
			// Destructor nodes must be pushed to ast_nodes_ AFTER restore_token_position
			// (restore_token_position erases non-function/struct nodes added after the save point).
			std::vector<ASTNode> pending_dtor_ast_nodes;
			SaveHandle position_after_struct = save_token_position();
			for (auto& delayed : delayed_function_bodies_) {
				// Restore token position to the start of the function body
				restore_token_position(delayed.body_start);

				std::optional<ASTNode> body;
				auto result = parse_delayed_function_body(delayed, body);
				if (result.is_error()) {
					return result;
				}
				if (delayed.is_destructor && delayed.dtor_node) {
					// Collect for ast_nodes_ push AFTER restore_token_position (see below);
					// restore_token_position() would otherwise erase the node immediately.
					pending_dtor_ast_nodes.push_back(ASTNode(delayed.dtor_node));
				}
			}

			// Clear delayed function bodies
			delayed_function_bodies_.clear();

			// Restore position after struct
			restore_token_position(position_after_struct);

			// Push destructor bodies to ast_nodes_ now (after restore, so they won't be erased).
			for (auto& dtor_ast : pending_dtor_ast_nodes) {
				appendUserNode(std::move(dtor_ast));
			}

			// Register the specialization
			// NOTE:
			// At this point we have parsed a specialization of the primary template.
			// Two forms are supported:
			//  - Full/Exact specialization: template<> struct Container<bool> { ... };
			//  - Partial specialization   : template<typename T> struct Container<T*> { ... };
			//
			// Full specializations:
			//   - template_params is empty (template<>)
			//   - template_args holds fully concrete TemplateTypeArg values (e.g., bool)
			//   - We must register an exact specialization that will be preferred for a
			//     matching instantiation (e.g., Container<bool>).
			//
			// Partial specializations:
			//   - template_params is non-empty (e.g., <typename T>)
			//   - template_args/pattern_args use TemplateTypeArg to encode the pattern
			//     (T*, T&, const T, etc.) and are handled via pattern matching.
			//
			// Implementation:
			//   - If template_params is empty, treat as full specialization and register
			//     via registerSpecialization().
			//   - Otherwise, treat as partial specialization pattern and register via
			//     registerSpecializationPattern().
			if (template_param_nodes.empty()) {
				// Full specialization: exact match on concrete arguments. Publish the
				// context-owned identity from the same resolved primary used for stamping,
				// so a gated-out flat match can be replaced by this declaration.
				registerExactClassSpecializationWithIdentity(requireFrontendContext(), specialization_qi, primary, template_args, struct_node);
			} else {
				// Partial specialization: register as a pattern for matching
				gTemplateRegistry.registerSpecializationPattern(
					QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
					template_param_nodes,
					template_args.toVector(),
					struct_node,
					std::nullopt, requires_clause);
			}

			// Reset parsing context flags
			parsing_template_class_ = false;
			clearCurrentTemplateParameters();

			// Don't add specialization to AST - it's stored in the template registry
			// and will be used when Container<int> is instantiated
			return saved_position.success();
		}

		// Handle partial specialization (template<typename T> struct X<T&>)
		if (is_partial_specialization) {
			// Save position before struct/class keyword — used if this turns out to be an
			// out-of-line nested class definition so parse_struct_declaration() can re-parse it
			SaveHandle struct_keyword_pos = save_token_position();

			// Parse the struct/class/union keyword
			bool is_class = consume("class"_tok);
			bool is_union = false;
			if (!is_class) {
				if (!consume("struct"_tok)) {
					is_union = consume("union"_tok);
				}
			}

			// Skip C++11 attributes between struct/class and name (e.g., [[deprecated]])
			skip_cpp_attributes();

			// Parse class name
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected class name", current_token_);
			}

			Token class_name_token = peek_info();
			std::string_view template_name = class_name_token.value();
			advance();

			// Parse the specialization pattern: <T&>, <T*, U>, etc. Resolve the
			// primary through the declared namespace first: the unqualified
			// spelling collides across namespaces and would publish the wrong
			// primary in the partial's canonical environment.
			std::vector<ASTNode> pattern_arg_syntax_nodes;
			const QualifiedIdentifier partial_primary_qi = QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle());
			const auto* primary_pattern = findPrimaryForSpecializationIdentity(partial_primary_qi);
			if (primary_pattern == nullptr) {
				primary_pattern = findPrimaryClassTemplateForStamping(class_name_token.handle());
			}
			if (!primary_pattern) {
				return ParseResult::error(
					"Partial specialization requires a declared primary class template",
					class_name_token);
			}
			std::optional<TemplateArgumentVector> pattern_args_opt;
			{
				ScopedPartialPatternAliasIdentity pattern_alias_scope;
				pattern_args_opt = parse_explicit_template_arguments(primary_pattern->template_parameters(), &pattern_arg_syntax_nodes);
			}
			if (!pattern_args_opt.has_value()) {
				return ParseResult::error("Expected template argument pattern in partial specialization", current_token_);
			}

			TemplateArgumentVector pattern_args = *pattern_args_opt;
			expandPartialPatternAliasArgumentsWithCanonicalIdentity(requireFrontendContext(), pattern_args, pattern_arg_syntax_nodes,
				[this](TemplateArgumentVector& arguments, std::vector<ASTNode>& syntax) {
					return expandPartialPatternAliasArguments(*this, arguments, syntax);
				});

			// Check for out-of-line member class definition: template<...> class Foo<...>::Bar { ... }
			// E.g., template<typename _CharT, typename _Traits>
			//        class basic_ostream<_CharT, _Traits>::sentry { ... };
			// This defines a nested class member of a class template outside the class body.
			// Register it so the body is re-parsed during template instantiation.
			if (peek() == "::"_tok) {
				auto scope_check = save_token_position();
				advance(); // consume '::'
				if (peek().is_identifier()) {
					discard_saved_token(scope_check);
					StringHandle member_class_name_handle = peek_info().handle();
					advance(); // consume member class name
					FLASH_LOG_FORMAT(Templates, Trace, "Out-of-line member class definition: {}::{}",
									 template_name, member_class_name_handle.view());

					// Skip base class list if present
					if (peek() == ":"_tok) {
						advance();
						while (!peek().is_eof() && peek() != "{"_tok && peek() != ";"_tok) {
							advance();
						}
					}

					// Skip body if present
					if (peek() == "{"_tok) {
						skip_balanced_braces();
					}

					// Consume trailing semicolon
					consume(";"_tok);

					// Register the out-of-line nested class definition
					// struct_keyword_pos points at the struct/class keyword so parse_struct_declaration()
					// can re-parse "struct Wrapper<T>::Nested { ... }" during instantiation.
					// Partial specializations leave specialization_args empty — applies to all instantiations.
					TemplateParameterVector out_of_line_template_params;
					out_of_line_template_params.reserve(template_param_nodes.size());
					for (const TemplateParameterNode& template_param : template_param_nodes) {
						out_of_line_template_params.push_back(template_param);
					}
					gTemplateRegistry.registerOutOfLineNestedClass(template_name, OutOfLineNestedClass{
																					  out_of_line_template_params,
																					  member_class_name_handle,
																					  struct_keyword_pos,
																					  template_param_names,
																					  is_class,
																					  context_.getCurrentPackAlignment(),
																					  {}	 // no specialization args — applies to all instantiations
																				  });
					FLASH_LOG_FORMAT(Templates, Trace, "Registered out-of-line nested class: {}::{}",
									 template_name, member_class_name_handle.view());

					// Clean up template parameter context
					clearCurrentTemplateParameters();
					parsing_template_class_ = false;

					return saved_position.success();
				}
				// Not an identifier after '::' - restore parser position
				restore_token_position(scope_check);
			}

			// struct_keyword_pos was only needed for OOL nested class registration above;
			// discard it so it doesn't leak in all other partial specialization paths.
			discard_saved_token(struct_keyword_pos);

			// Generate a unique name for the pattern template.
			// Argument modifiers alone cannot distinguish Container<T*, int> from
			// Container<T*, char>, so a per-declaration ordinal keeps the synthesized
			// spelling unique for the registry and the name-keyed fallback. Pattern
			// identity is the canonical environment published below. The '$'
			// separator cannot appear in standard C++ identifiers, avoiding
			// collisions with user-defined names that might contain "_pattern".
			StringBuilder pattern_name_builder;
			pattern_name_builder.append(template_name).append("$pattern");
			for (const auto& arg : pattern_args) {
				// Add modifiers to make pattern unique
				pattern_name_builder.append("_");
				// Add pointer markers
				for (size_t i = 0; i < arg.pointer_depth; ++i) {
					pattern_name_builder.append("P");
				}
				// Add array marker
				if (arg.is_array) {
					pattern_name_builder.append("A");
					if (arg.array_size().has_value()) {
						pattern_name_builder.append("[").append(static_cast<int64_t>(*arg.array_size())).append("]");
					}
				}
				if (arg.member_pointer_kind == MemberPointerKind::Object) {
					pattern_name_builder.append("MPO");
				} else if (arg.member_pointer_kind == MemberPointerKind::Function) {
					pattern_name_builder.append("MPF");
				}
				// Add reference markers
				if (arg.is_rvalue_reference()) {
					pattern_name_builder.append("RR");
				} else if (arg.is_reference()) {
					pattern_name_builder.append("R");
				}
				// Add const/volatile markers
				if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Const)) != 0) {
					pattern_name_builder.append("C");
				}
				if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0) {
					pattern_name_builder.append("V");
				}
			}
			pattern_name_builder.append("_I").append(static_cast<int64_t>(gTemplateRegistry.nextPatternIdentityOrdinal()));
			auto instantiated_name = StringTable::getOrInternStringHandle(pattern_name_builder);

			// Register this as a pattern struct name with its base template name for non-string-based lookup
			gTemplateRegistry.registerPatternStructName(instantiated_name, StringTable::getOrInternStringHandle(template_name));

			// Create a struct node for this specialization
			auto [struct_node, struct_ref] = emplace_node_ref<StructDeclarationNode>(instantiated_name, is_class, is_union);

			FlashCpp::ScopedState partial_environment_guard(active_template_decl_id_);
			active_template_decl_id_ = {};
			std::optional<TemplateDeclId> pattern_environment;
			const ScopeType partial_scope = gSymbolTable.get_current_scope_type();
			const TemplateClassDeclarationNode& primary = *primary_pattern;
			const std::span<const TemplateParameterNode> pattern_template_params(template_param_nodes.data(), template_param_nodes.size());
			const std::span<const TemplateTypeArg> pattern_arguments(pattern_args.data(), pattern_args.size());
			const std::optional<StringHandle> declaration_identity = partialPatternDeclarationIdentity(
				pattern_template_params, pattern_arguments, requires_clause.has_value() ? &*requires_clause : nullptr,
				primary.template_decl_id());
			if (declaration_identity.has_value() && (partial_scope == ScopeType::Global || partial_scope == ScopeType::Namespace)) {
				FrontendContext& front_end = requireFrontendContext();
				const TemplateDeclId primary_decl = primary.template_decl_id();
				const auto legacy_pattern_import = [&front_end, primary_decl](std::span<const TemplateParameterNode> params,
					std::span<const TemplateTypeArg> args, std::span<const ASTNode> arg_syntax) {
					return tryImportCanonicalPartialClassPattern(front_end, primary_decl, params, args, arg_syntax,
						kCanonicalPartialPatternComplete);
				};
				const std::optional<TypeId> pattern = tryImportExtendedCanonicalPartialClassPattern(front_end, primary_decl,
					pattern_template_params, pattern_arguments, pattern_arg_syntax_nodes,
					kCanonicalPartialPatternExtendedComplete, legacy_pattern_import);
				if (pattern.has_value()) {
					const TemplateDeclId environment = front_end.templateDecls().publishClassPartialEnvironment(
						primary.template_decl_id(), *pattern, *declaration_identity);
					struct_ref.set_partial_specialization_environment(environment);
					active_template_decl_id_ = environment;
					pattern_environment = environment;
					bindCurrentUnpublishedTemplateParameters(environment);
				}
			}

			// Create struct type info early so we can add base classes
			TypeInfo& struct_type_info = add_struct_type(instantiated_name, gSymbolTable.get_current_namespace_handle());

			// Mark as template instantiation with the base template name
			// This allows constructor detection (e.g., template<typename U> allocator(const allocator<U>&))
			// to find the base template name and match it against the constructor name
			struct_type_info.setTemplateInstantiationInfo(
				QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()), {},
				publishedPrimaryId(&primary));
			struct_type_info.setInstantiationContext({}, {}, nullptr);

			// Create StructTypeInfo for this specialization in the cold arena
			StructTypeInfo* struct_info = &struct_type_info.emplaceStructInfo(instantiated_name, struct_ref.default_access(), is_union, gSymbolTable.get_current_namespace_handle());
			struct_info->declaration_node = &struct_ref;
			struct_info->classifyParticipation(StructEntityParticipation::TemplatePattern);
			if (pattern_environment.has_value()) {
				gTemplateRegistry.registerPartialPatternTypeInfo(*pattern_environment, struct_type_info);
			}

			// Parse base class list (if present): : public Base1, private Base2
			if (peek() == ":"_tok) {
				advance();  // consume ':'
				do {
					// Parse virtual keyword (optional)
					bool is_virtual_base = false;
					if (peek() == "virtual"_tok) {
						is_virtual_base = true;
						advance();
					}

					// Parse access specifier (optional, defaults to public for struct, private for class)
					AccessSpecifier base_access = is_class ? AccessSpecifier::Private : AccessSpecifier::Public;
					parse_base_access_specifier(base_access);

					// Check for virtual keyword after access specifier
					if (!is_virtual_base && peek() == "virtual"_tok) {
						is_virtual_base = true;
						advance();
					}

					// Parse base class name - could be qualified like ns::Base or simple like Base
					SaveHandle base_specifier_replay_position = save_token_position();
					auto base_name_token = advance();
					if (base_name_token.type() != Token::Type::Identifier) {
						return ParseResult::error("Expected base class name", base_name_token);
					}

					std::string base_class_name_str{base_name_token.value()};

					// Check for qualified name (e.g., ns::Base or ns::inner::Base)
					while (peek() == "::"_tok) {
						advance(); // consume '::'

						if (!peek().is_identifier()) {
							return ParseResult::error("Expected identifier after '::'", peek_info());
						}
						auto next_name_token = advance(); // consume the identifier

						base_class_name_str += "::";
						base_class_name_str += next_name_token.value();
						base_name_token = next_name_token;  // Update for error reporting

						FLASH_LOG_FORMAT(Parser, Debug, "Parsing qualified base class name: {}", base_class_name_str);
					}

					BaseClassTarget base_target{StringTable::getOrInternStringHandle(StringBuilder().append(base_class_name_str)).view(), nullptr};

					// Check if this is a template base class (e.g., Base<T>)
					if (peek() == "<"_tok) {
						// Parse template arguments, collecting AST nodes for deferred resolution
						std::vector<ASTNode> template_arg_nodes;
						auto template_args_opt = parse_explicit_template_arguments(&template_arg_nodes);
						if (!template_args_opt.has_value()) {
							return ParseResult::error("Failed to parse template arguments for base class", peek_info());
						}

						TemplateArgumentVector template_args = *template_args_opt;

						// Consume optional ::member type access and ... pack expansion
						auto post_info_opt = consume_base_class_qualifiers_after_template_args();
						if (!post_info_opt.has_value()) {
							return ParseResult::error("Expected member name after ::", current_token_);
						}
						auto post_info = *post_info_opt;

						// Check if any template arguments are dependent or pack expansions
						bool has_dependent_args = post_info.is_pack_expansion;
						for (const auto& arg : template_args) {
							if (arg.is_dependent || arg.is_pack) {
								has_dependent_args = true;
								break;
							}
						}

						// If template arguments are dependent, we're inside a template declaration
						// Defer base class resolution until template instantiation
						if (has_dependent_args) {
							FLASH_LOG_FORMAT(Templates, Trace, "Base class {} has dependent template arguments - deferring resolution", base_target.name);

							auto arg_infos = build_template_arg_infos(template_args, template_arg_nodes);

							StringHandle template_name_handle = StringTable::getOrInternStringHandle(base_target.name);
							auto [replay_definition_lookup_context, replay_template_parameters] =
								buildDeferredBaseReplayMetadata(
									base_name_token,
									struct_ref.name());
							struct_ref.add_deferred_template_base_class(
								template_name_handle,
								std::move(arg_infos),
								std::move(post_info.member_type_chain),
								base_access,
								is_virtual_base,
								post_info.is_pack_expansion,
								base_specifier_replay_position,
								replay_definition_lookup_context,
								std::move(replay_template_parameters));
							continue;  // Skip to next base class or exit loop
						}

						ParseResult resolution = resolveTemplateBase(base_target, template_args, post_info, base_name_token);
						if (resolution.is_error()) {
							return resolution;
						}
					}

					// Validate and add the base class
					ParseResult result = resolveAndAddBaseClass(base_target, struct_ref, *struct_info, base_access, is_virtual_base, base_name_token);
					if (result.is_error()) {
						return result;
					}
				} while (consume(","_tok));
			}

			// Handle stray member access tokens (e.g., ::type) that weren't consumed earlier
			while ((current_token_.value() == "::") ||
				   (peek() == "::"_tok)) {
				if (current_token_.value() == "::") {
					// Current token is '::' - consume following identifier
					if (peek().is_identifier()) {
						advance(); // consume identifier
					} else {
						break;
					}
				} else {
					advance(); // consume '::'
					if (peek().is_identifier()) {
						advance(); // consume identifier
					} else {
						break;
					}
				}
			}

			// Check for forward declaration: template<typename T> struct Name<T*>;
			if (peek() == ";"_tok) {
				advance(); // consume ';'

				// Register the partial specialization pattern in the template registry
				// This allows the template to be found when instantiated
				std::vector<std::string_view> param_names_view;
				for (const auto& name : template_param_names) {
					param_names_view.push_back(StringTable::getStringView(name));
				}
				auto template_class_node = emplace_node<TemplateClassDeclarationNode>(
					template_param_nodes,
					std::move(param_names_view),
					struct_node);

				// Build pattern key for lookup
				StringBuilder pattern_key;
				pattern_key.append(template_name).append("$pattern");
				for (const auto& arg : pattern_args) {
					pattern_key.append("_");
					for (size_t i = 0; i < arg.pointer_depth; ++i) {
						pattern_key.append("P");
					}
					if (arg.is_rvalue_reference()) {
						pattern_key.append("RR");
					} else if (arg.is_reference()) {
						pattern_key.append("R");
					}
				}
				std::string_view pattern_key_view = pattern_key.commit();

				gTemplateRegistry.registerSpecialization(
					QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
					pattern_args.toVector(),
					template_class_node);
				FLASH_LOG_FORMAT(Parser, Debug, "Registered forward declaration for partial specialization: {} with pattern {}", template_name, pattern_key_view);

				// Clean up template parameter context
				clearCurrentTemplateParameters();

				return saved_position.success(template_class_node);
			}

			// Ensure we're positioned at the specialization body even if complex base parsing left extra tokens
			while (peek() != "{"_tok && peek() != ";"_tok) {
				advance();
			}

			// Check again for forward declaration after consuming any extra tokens
			if (peek() == ";"_tok) {
				advance(); // consume ';'

				std::vector<std::string_view> param_names_view2;
				for (const auto& name : template_param_names) {
					param_names_view2.push_back(StringTable::getStringView(name));
				}
				auto template_class_node = emplace_node<TemplateClassDeclarationNode>(
					template_param_nodes,
					std::move(param_names_view2),
					struct_node);

				gTemplateRegistry.registerSpecialization(
					QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
					pattern_args.toVector(),
					template_class_node);
				FLASH_LOG_FORMAT(Parser, Debug, "Registered forward declaration for partial specialization (after extra tokens): {}", template_name);

				clearCurrentTemplateParameters();

				return saved_position.success(template_class_node);
			}

			// Expect opening brace
			if (!consume("{"_tok)) {
				return ParseResult::error("Expected '{' or ';' after partial specialization header", peek_info());
			}

			AccessSpecifier current_access = struct_ref.default_access();

			// Set up member function context
			member_function_context_stack_.push_back({
				instantiated_name,
				struct_type_info.type_index_,
				&struct_ref,
				nullptr	// local_struct_info - not needed during template instantiation
			});

			// Set up struct parsing context for inherited member lookups (e.g., _S_test from base class)
			// This enables using type = decltype(_S_test<_Tp1, _Tp2>(0)); to find _S_test in base classes
			// BUGFIX: Pass local_struct_info for static member visibility in template partial specializations
			// This fixes the issue where static constexpr members (e.g., __g, __d2) are not visible
			// when used as template arguments in typedef declarations within the same struct body
			StructParsingContext partial_struct_context{
				StringTable::getStringView(instantiated_name),
				&struct_ref,
				struct_info,
				gSymbolTable.get_current_namespace_handle(),
				{}};
			partial_struct_context.injected_class_pattern_node = &struct_ref;
			partial_struct_context.injected_class_lookup_declaration = &primary.class_decl_node();
			struct_parsing_context_stack_.push_back(partial_struct_context);

			// Parse class body (same as full specialization)
			while (!peek().is_eof() && peek() != "}"_tok) {
				CppAttributeInfo leading_cpp_attributes = skip_cpp_attributes_with_info();

				// Skip empty declarations (bare ';' tokens) - valid in C++
				if (peek() == ";"_tok) {
					advance();
					continue;
				}

				// Check for access specifiers
				if (peek().is_keyword()) {
					if (peek() == "public"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'public'", peek_info());
						}
						current_access = AccessSpecifier::Public;
						continue;
					} else if (peek() == "private"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'private'", peek_info());
						}
						current_access = AccessSpecifier::Private;
						continue;
					} else if (peek() == "protected"_tok) {
						advance();
						if (!consume(":"_tok)) {
							return ParseResult::error("Expected ':' after 'protected'", peek_info());
						}
						current_access = AccessSpecifier::Protected;
						continue;
					} else if (peek() == "enum"_tok) {
						// Handle enum declaration inside partial specialization
						auto enum_result = parse_enum_declaration();
						if (enum_result.is_error()) {
							return enum_result;
						}
						if (auto enum_node = enum_result.node(); enum_node.has_value() && enum_node->is<EnumDeclarationNode>()) {
							addUnscopedEnumEnumeratorsAsStaticMembers(struct_ref, struct_info, enum_node->as<EnumDeclarationNode>(), current_access);
						}
						continue;
					} else if (peek() == "struct"_tok || peek() == "class"_tok || peek() == "union"_tok) {
						SaveHandle nested_saved_pos = save_token_position();
						const Token class_keyword = advance(); // consume the class-key
						skip_cpp_attributes();
						bool is_nested_declaration = false;
						if (peek().is_identifier()) {
							advance(); // consume the nested class name
							is_nested_declaration = peek() == "{"_tok || peek() == ";"_tok || peek() == ":"_tok;
						}
						if (!is_nested_declaration && peek() == "{"_tok) {
							advance(); // consume '{'
							ParseResult anonymous_result = parse_anonymous_union_member_body(struct_ref, class_keyword.value() == "union", current_access);
							if (anonymous_result.is_error()) {
								return anonymous_result;
							}
							discard_saved_token(nested_saved_pos);
							continue;
						}
						if (is_nested_declaration) {
							restore_token_position(nested_saved_pos);
							auto saved_delayed_bodies = std::move(delayed_function_bodies_);
							delayed_function_bodies_.clear();
							auto nested_result = parse_struct_declaration();
							delayed_function_bodies_ = std::move(saved_delayed_bodies);
							if (nested_result.is_error()) {
								return nested_result;
							}
							if (auto nested_node = nested_result.node()) {
								auto& nested_struct = nested_node->as<StructDeclarationNode>();
								nested_struct.set_enclosing_class(&struct_ref);
								struct_ref.add_nested_class(*nested_node);
							}
							continue;
						}
						restore_token_position(nested_saved_pos);
					} else if (peek() == "static"_tok) {
						// Handle static members: static const int size = 10;
						advance(); // consume "static"

						auto static_result = parse_static_member_block(
							instantiated_name,
							struct_ref,
							struct_info,
							current_access,
							currentTemplateParamNames(),
							/*use_struct_type_info=*/false,
							/*add_functions_to_ast_nodes=*/false);
						if (static_result.is_error()) {
							return static_result;
						}
						continue;
					} else if (peek() == "using"_tok) {
						// Handle type alias inside partial specialization: using _Type = T;
						auto alias_result = parse_member_type_alias("using", &struct_ref, current_access);
						if (alias_result.is_error()) {
							return alias_result;
						}
						continue;
					} else if (peek() == "typedef"_tok) {
						// Handle typedef inside partial specialization: typedef T _Type;
						auto alias_result = parse_member_type_alias("typedef", &struct_ref, current_access);
						if (alias_result.is_error()) {
							return alias_result;
						}
						continue;
					} else if (peek() == "friend"_tok) {
						// Handle friend declarations inside partial specialization body
						auto friend_result = parse_friend_declaration();
						if (friend_result.is_error()) {
							return friend_result;
						}

						// Register friend in AST and StructTypeInfo
						if (auto friend_node = friend_result.node()) {
							struct_ref.add_friend(*friend_node);
						}
						continue;
					} else if (peek() == "template"_tok) {
						// Handle member function template or member template alias
						auto template_result = parse_member_template_or_function(struct_ref, current_access);
						if (template_result.is_error()) {
							return template_result;
						}
						// Register template friend classes (e.g., template<typename T> friend struct Foo;)
						if (auto result_node = template_result.node()) {
							if (result_node->is<FriendDeclarationNode>()) {
							}
						}
						continue;
					} else if (peek() == "static_assert"_tok) {
						// Handle static_assert inside partial specialization body
						auto static_assert_result = parse_static_assert();
						if (static_assert_result.is_error()) {
							return static_assert_result;
						}
						continue;
					} else if (peek() == "constexpr"_tok ||
							   peek() == "consteval"_tok ||
							   peek() == "inline"_tok ||
							   peek() == "explicit"_tok) {
						// Handle constexpr/consteval/inline/explicit before constructor or member function
						// Consume the specifier and continue to constructor/member check below
					}
				}

				// Check for constexpr, consteval, inline, explicit specifiers (can appear on constructors and member functions)
				ExprId partial_explicit_condition{};
				auto partial_member_specs = parse_member_leading_specifiers(&partial_explicit_condition);

				// Check for constructor (identifier matching template name followed by '('
				// In partial specializations, the constructor uses the base template name (e.g., "Calculator"),
				// not the instantiated pattern name (e.g., "Calculator$pattern_P")
				SaveHandle saved_pos = save_token_position();
				if (!peek().is_eof() && peek().is_identifier() &&
					peek_info().value() == template_name) {
					// Look ahead to see if this is a constructor (next token is '(')
					Token name_token = advance();
					if (name_token.type() == Token::Type::EndOfFile) {
						return ParseResult::error("Expected constructor name", Token());
					}
					std::string_view ctor_name = name_token.value();

					if (peek() == "("_tok) {
						// Discard saved position since we're using this as a constructor
						discard_saved_token(saved_pos);

						// This is a constructor - use instantiated_name as the struct name
						auto [ctor_node, ctor_ref] = emplace_node_ref<ConstructorDeclarationNode>(instantiated_name, StringTable::getOrInternStringHandle(ctor_name));
						ctor_ref.set_explicit(partial_member_specs & FlashCpp::MLS_Explicit);
						ctor_ref.set_explicit_condition(partial_explicit_condition);
						ctor_ref.set_constexpr(partial_member_specs & FlashCpp::MLS_Constexpr);

						// Collect constructor header data into ParsedFunctionHeader (Priority 5)
						FlashCpp::ParsedFunctionHeader header;
						header.name_token = name_token;

						// Parse parameters into the unified header struct
						auto param_result = parse_parameter_list(header.params);
						if (param_result.is_error()) {
							return param_result;
						}

						// Apply parsed parameters to the constructor node
						for (const auto& param : header.params.parameters) {
							ctor_ref.add_parameter_node(param);
						}
						ctor_ref.set_is_variadic(header.params.is_variadic);

						// Enter scope with RAII guard; all paths exit through the guard (Priority 5)
						FlashCpp::SymbolTableScope ctor_scope(ScopeType::Function);

						// Register parameters in symbol table using shared helper.
						// Per C++20 [basic.scope.param], parameters must be in scope before parsing
						// noexcept and trailing requires clause (which may reference parameter names).
						register_parameters_in_scope(ctor_ref.parameter_nodes());

						// Parse noexcept and trailing requires clause after params are in scope
						ParseResult exception_specifier_result = parse_constructor_exception_specifier(ctor_ref, ctor_ref.parameter_nodes());
						if (exception_specifier_result.is_error()) {
							return exception_specifier_result;
						}
						if (auto req = parse_trailing_requires_clause(RequiresClauseDiagnosticMode::Emit)) {
							ctor_ref.set_requires_clause(*req);
						}

						// Skip GCC __attribute__ between specifiers and initializer list
						skip_gcc_attributes();

						// Parse member initializer list if present
						if (peek() == ":"_tok) {
							advance();  // consume ':'

							while (peek() != "{"_tok &&
								   peek() != ";"_tok) {
								auto init_name_token = advance();
								if (init_name_token.type() != Token::Type::Identifier) {
									return ParseResult::error("Expected member or base class name in initializer list", init_name_token);
								}

								std::string_view init_name = init_name_token.value();

								// Handle namespace-qualified base class names: std::optional<_Tp>{...}
								init_name = consume_qualified_name_suffix(init_name);

								// Check for template arguments: Tuple<Rest...>(...)
								if (peek() == "<"_tok) {
									// Parse and skip template arguments - they're part of the base class name
									auto template_args_opt = parse_explicit_template_arguments();
									if (!template_args_opt.has_value()) {
										return ParseResult::error("Failed to parse template arguments in initializer", peek_info());
									}
									// Modify init_name to include instantiated template name if needed
									// For now, we just consume the template arguments and continue
								}

								bool is_paren = peek() == "("_tok;
								bool is_brace = peek() == "{"_tok;

								if (!is_paren && !is_brace) {
									return ParseResult::error("Expected '(' or '{' after initializer name", peek_info());
								}

								advance();  // consume '(' or '{'
								TokenKind close_kind = [is_paren]() { if (is_paren) return ")"_tok; return "}"_tok; }();

								std::vector<ASTNode> init_args;
								if (peek() != close_kind) {
									do {
										ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
										if (arg_result.is_error()) {
											return arg_result;
										}
										if (auto arg_node = arg_result.node()) {
											// Check for pack expansion: expr...
											if (peek() == "..."_tok) {
												Token ellipsis_token = peek_info();
												advance(); // consume '...'
												ExpressionNode& pack_expansion = gChunkedAnyStorage.emplace_back<ExpressionNode>(
													PackExpansionExprNode(*arg_node, ellipsis_token));
												init_args.push_back(ASTNode(&pack_expansion));
												continue;
											}
											init_args.push_back(*arg_node);
										}
									} while (consume(","_tok));
								}

								if (!consume(close_kind)) {
									return ParseResult::error(is_paren ? "Expected ')' after initializer arguments" : "Expected '}' after initializer arguments", peek_info());
								}

								// Check if this is a base class or member initializer
								bool is_base_init = false;
								{
									StringHandle init_name_handle = StringTable::getOrInternStringHandle(init_name);
									for (const auto& base : struct_ref.base_classes()) {
										if (base.name == init_name) {
											is_base_init = true;
											ctor_ref.add_base_initializer(init_name_handle, std::move(init_args));
											break;
										}
									}
									if (!is_base_init) {
										for (const auto& deferred_base : struct_ref.deferred_template_base_classes()) {
											if (deferred_base.base_template_name == init_name_handle) {
												is_base_init = true;
												ctor_ref.add_base_initializer(init_name_handle, std::move(init_args));
												break;
											}
										}
									}
								}
								if (!is_base_init) {
									// Member initializer
									if (is_brace && init_args.empty()) {
										// Empty brace-init (e.g., arr{}): C++ requires value-initialization
										auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
										ctor_ref.add_member_initializer(init_name, init_list_node);
									} else if (is_brace && init_args.size() > 1) {
										// Multiple brace-init args (e.g., arr{a, b, c}): wrap in InitializerListNode
										auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
										for (auto& arg : init_args) {
											init_list_ref.add_initializer(arg);
										}
										ctor_ref.add_member_initializer(init_name, init_list_node);
									} else if (!init_args.empty()) {
										ctor_ref.add_member_initializer(init_name, init_args[0]);
									}
								}

								if (!consume(","_tok)) {
									break;
								}
							}
						}

						// Check for = default or = delete
						bool is_defaulted = false;
						bool is_deleted = false;
						if (peek() == "="_tok) {
							advance(); // consume '='

							if (peek().is_keyword()) {
								if (peek() == "default"_tok) {
									advance();
									is_defaulted = true;

									if (!consume(";"_tok)) {
										return ParseResult::error("Expected ';' after '= default'", peek_info());
									}

									ctor_ref.set_is_implicit(true);
									ctor_ref.set_is_explicitly_defaulted(true);
									ctor_ref.set_was_defaulted_on_first_declaration(true);
									ctor_ref.set_is_inline(true);
									auto [block_node, block_ref] = create_node_ref(BlockNode());
									ctor_ref.set_definition(block_node);
								} else if (peek() == "delete"_tok) {
									advance();
									is_deleted = true;

									if (!consume(";"_tok)) {
										return ParseResult::error("Expected ';' after '= delete'", peek_info());
									}

									// Classify by published canonical identity of the owner and the parameter
									// referent; the instantiated name is only used by the trace below.
									CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
									const TypeId owner_type_id = canonicalOwnerTypeIdForStruct(canonical_types, *struct_info);
									const DeletedConstructorFlags deleted_kind = classifyDeletedSpecialConstructor(
										canonical_types, ctor_ref.parameter_nodes(), owner_type_id);

									if (deleted_kind == DeletedConstructorFlags::Copy) {
										struct_ref.mark_deleted_copy_constructor();
									} else if (deleted_kind == DeletedConstructorFlags::Move) {
										struct_ref.mark_deleted_move_constructor();
									} else if (deleted_kind == DeletedConstructorFlags::Default) {
										struct_ref.mark_deleted_default_constructor();
									}
									struct_info->markConstructorDeleted(deleted_kind);
									struct_info->deleted_constructors.push_back({&ctor_ref, current_access, deleted_kind});
									FLASH_LOG(Templates, Trace, "Marked deleted constructor in partial specialization: ", instantiated_name,
											  " kind=", static_cast<int>(deleted_kind));

									continue;
								} else {
									return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
								}
							} else {
								return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
							}
						}

						// Parse constructor body if present
						if (!is_defaulted && !is_deleted && peek() == "{"_tok) {
							ctor_ref.set_is_inline(true);
							SaveHandle body_start = save_token_position();

							auto type_it = getTypesByNameMap().find(instantiated_name);
							TypeIndex struct_type_index{};
							if (type_it != getTypesByNameMap().end()) {
								struct_type_index = type_it->second->type_index_;
							}

							skip_balanced_braces();

							delayed_function_bodies_.push_back({
								nullptr,
								body_start,
								{},
								instantiated_name,
								struct_type_index,
								&struct_ref,
								false,	   // has_initializer_list
								true,  // is_constructor
								false,
								&ctor_ref,
								nullptr,
								{}  // template_param_names
							});
						} else if (!is_defaulted && !is_deleted && !consume(";"_tok)) {
							return ParseResult::error("Expected '{', ';', '= default', or '= delete' after constructor declaration", peek_info());
						} else if (!is_defaulted && !is_deleted) {
						}

						struct_ref.add_constructor(ctor_node, current_access);
						continue;
					} else {
						// Not a constructor, restore position
						restore_token_position(saved_pos);
					}
				} else {
					discard_saved_token(saved_pos);
				}

				// Check for destructor (~StructName followed by '(')
				if (peek() == "~"_tok) {
					advance();  // consume '~'

					auto name_token_opt = advance();
					if (name_token_opt.type() != Token::Type::Identifier ||
						name_token_opt.value() != template_name) {
						return ParseResult::error("Expected struct name after '~' in destructor", name_token_opt);
					}
					Token dtor_name_token = name_token_opt;
					std::string_view dtor_name = dtor_name_token.value();

					if (!consume("("_tok)) {
						return ParseResult::error("Expected '(' after destructor name", peek_info());
					}

					if (!consume(")"_tok)) {
						return ParseResult::error("Destructor cannot have parameters", peek_info());
					}

					auto [dtor_node, dtor_ref] = emplace_node_ref<DestructorDeclarationNode>(instantiated_name, StringTable::getOrInternStringHandle(dtor_name));
					dtor_ref.set_is_constexpr(partial_member_specs & FlashCpp::MLS_Constexpr);

					// Parse trailing specifiers (noexcept, override, final, = default, = delete, etc.)
					FlashCpp::MemberQualifiers dtor_member_quals;
					FlashCpp::FunctionSpecifiers dtor_func_specs;
					auto dtor_specs_result = parse_function_trailing_specifiers(dtor_member_quals, dtor_func_specs);
					if (dtor_specs_result.is_error()) {
						return dtor_specs_result;
					}

					// Apply specifiers (default is already noexcept(true) per C++11)
					applyParsedDestructorNoexcept(dtor_ref, dtor_func_specs);

					bool is_defaulted = dtor_func_specs.is_defaulted();
					bool is_deleted = dtor_func_specs.is_deleted();

					// Handle defaulted destructors
					if (is_defaulted) {
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= default'", peek_info());
						}

						dtor_ref.set_was_defaulted_on_first_declaration(true);
						dtor_ref.set_is_inline(true);
						// Create an empty block for the destructor body
						auto [block_node, block_ref] = create_node_ref(BlockNode());
						NameMangling::MangledName mangled = NameMangling::generateMangledNameFromNode(dtor_ref);
						dtor_ref.set_mangled_name(mangled);
						dtor_ref.set_definition(block_node);

						struct_ref.add_destructor(dtor_node, current_access);
						continue;
					}

					// Handle deleted destructors
					if (is_deleted) {
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= delete'", peek_info());
						}
						// Deleted destructors are not added to the struct
						continue;
					}

					// Parse function body if present (and not defaulted/deleted)
					if (peek() == "{"_tok) {
						dtor_ref.set_is_inline(true);
						// Save position at start of body
						SaveHandle body_start = save_token_position();

						// Skip over the function body by counting braces
						skip_balanced_braces();

						// Record for delayed parsing
						delayed_function_bodies_.push_back({
							nullptr,	 // member_func_ref
							body_start,
							{},		// initializer_list_start (not used)
							instantiated_name,
							struct_type_info.type_index_,
							&struct_ref,
							false,	   // has_initializer_list
							false,	   // is_constructor
							true,	  // is_destructor
							nullptr,	 // ctor_node
							&dtor_ref,  // dtor_node
							{}  // no template parameter names for specializations
						});
					} else if (!consume(";"_tok)) {
						return ParseResult::error("Expected '{' or ';' after destructor declaration", peek_info());
					}

					struct_ref.add_destructor(dtor_node, current_access);
					continue;
				}

				// Special handling for conversion operators: operator type()
				// Conversion operators don't have a return type, so we need to detect them early
				// Skip specifiers (constexpr, explicit, inline) first, then check for 'operator'
				ParseResult member_result;
				FlashCpp::MemberLeadingSpecifiers conv_specs;
				ExprId conv_explicit_condition{};
				{
					SaveHandle conv_saved = save_token_position();
					bool found_conversion_op = false;
					conv_specs = parse_member_leading_specifiers(&conv_explicit_condition);
					if (leading_cpp_attributes.has_noreturn) {
						conv_specs |= FlashCpp::MLS_NoReturn;
					}
					if (peek() == "operator"_tok) {
						// Check if this is a conversion operator (not operator() or operator<< etc.)
						SaveHandle op_saved = save_token_position();
						Token operator_keyword_token = peek_info();
						advance(); // consume 'operator'

						// If next token is not '(' and not an operator symbol, it's likely a conversion operator
						bool is_conversion = false;
						if (peek() != "("_tok &&
							!peek().is_operator() &&
							peek() != "["_tok && peek() != "new"_tok && peek() != "delete"_tok) {
							// Try to parse the target type
							auto type_result = parse_type_specifier();
							if (!type_result.is_error() && type_result.node().has_value()) {
								TypeSpecifierNode& target_type = type_result.node()->as<TypeSpecifierNode>();

								// Consume pointer/reference modifiers: operator _Tp&(), operator _Tp*(), etc.
								consume_conversion_operator_target_modifiers(target_type);

								// Check for ()
								if (peek() == "("_tok) {
									is_conversion = true;

									StringBuilder op_name_builder;
									op_name_builder.append("operator ");
									op_name_builder.append(target_type.getReadableString());
									std::string_view operator_name = op_name_builder.commit();

									Token identifier_token = Token(Token::Type::Identifier, operator_name,
																   operator_keyword_token.line(), operator_keyword_token.column(),
																   operator_keyword_token.file_index());

									ASTNode decl_node = emplace_node<DeclarationNode>(
										type_result.node().value(),
										identifier_token);

									discard_saved_token(op_saved);
									discard_saved_token(conv_saved);
									member_result = ParseResult::success(decl_node);
									found_conversion_op = true;
								}
							}
						}
						if (!is_conversion) {
							restore_token_position(op_saved);
						}
					}
					if (!found_conversion_op) {
						restore_token_position(conv_saved);
						// Parse member declaration (use same logic as regular struct parsing)
						member_result = parse_type_and_name(CVQualifier::None);
					}
				}
				if (member_result.is_error() || !member_result.node().has_value()) {
					// Error recovery for partial specialization body: skip to next ';' or '}'
					// This allows parsing to continue past unsupported member patterns
					FLASH_LOG(Templates, Warning, "Partial specialization body: skipping unparseable member declaration at ", peek_info().value());
					while (!peek().is_eof() && peek() != "}"_tok) {
						if (peek() == ";"_tok) {
							advance(); // consume ';'
							break;
						}
						if (peek() == "{"_tok) {
							skip_balanced_braces();
							if (peek() == ";"_tok)
								advance();
							break;
						}
						advance();
					}
					continue;
				}

				// Check if this is a member function (either still needing parameter parsing or
				// already fully parsed by parse_declarator) or data member.
				if (member_result.node()->is<FunctionDeclarationNode>() || peek() == "("_tok) {
					// This is a member function
					FunctionDeclarationNode* parsed_func_decl = nullptr;
					DeclarationNode* parsed_decl_node = nullptr;
					auto parsed_member_result = parse_member_function_declarator_result(member_result, parsed_func_decl, parsed_decl_node);
					if (parsed_member_result.is_error()) {
						return parsed_member_result;
					}

					FunctionDeclarationNode& func_decl = *parsed_func_decl;
					DeclarationNode& func_decl_node = func_decl.decl_node();

					// Create a new FunctionDeclarationNode with member function info
					auto [member_func_node, member_func_ref] =
						emplace_node_ref<FunctionDeclarationNode>(func_decl_node, StringTable::getStringView(instantiated_name));
					member_func_ref.set_is_noreturn(func_decl.is_noreturn());

					// Copy parameters from the parsed function
					for (const auto& param : func_decl.parameter_nodes()) {
						member_func_ref.add_parameter_node(param);
					}

					// Apply leading specifiers to the member function
					member_func_ref.set_is_constexpr(conv_specs & FlashCpp::MLS_Constexpr);
					member_func_ref.set_is_consteval(conv_specs & FlashCpp::MLS_Consteval);
					member_func_ref.set_is_inline(conv_specs & FlashCpp::MLS_Inline);
					if (conv_specs & FlashCpp::MLS_NoReturn) {
						member_func_ref.set_is_noreturn(true);
					}
					member_func_ref.set_is_explicit(static_cast<bool>(conv_specs & FlashCpp::MLS_Explicit));
					member_func_ref.set_explicit_condition(conv_explicit_condition);

					// Parse trailing specifiers (const, volatile, noexcept, override, final, = default, = delete)
					FlashCpp::MemberQualifiers member_quals;
					FlashCpp::FunctionSpecifiers func_specs;
					auto specs_result = parse_function_trailing_specifiers(member_quals, func_specs, member_func_ref.parameter_nodes());
					if (specs_result.is_error()) {
						return specs_result;
					}

					auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
					if (trailing_return_result.is_error()) {
						return trailing_return_result;
					}
					if (auto signature_result = validateMemberOperatorSignature(member_func_ref);
						signature_result.is_error()) {
						return signature_result;
					}

					member_func_ref.set_is_const_member_function(member_quals.is_const());
					member_func_ref.set_is_volatile_member_function(member_quals.is_volatile());
					member_func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);

					// Propagate noexcept specifier to the function declaration node
					applyParsedNoexcept(member_func_ref, func_specs);

					// Extract parsed specifiers
					bool is_defaulted = func_specs.is_defaulted();
					bool is_deleted = func_specs.is_deleted();

					// Handle defaulted functions by materializing the synthesized body first,
					// then finalizing any body-dependent signature information.
					if (is_defaulted) {
						// Expect ';'
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= default'", peek_info());
						}

						// Mark as implicit. First-declaration `= default` is implicitly inline.
						member_func_ref.set_is_implicit(true);
						member_func_ref.set_is_explicitly_defaulted(true);
						member_func_ref.set_was_defaulted_on_first_declaration(true);
						member_func_ref.set_is_inline(true);

						ASTNode block_node = create_defaulted_member_function_body(member_func_ref);
						member_func_ref.set_definition(block_node);
						finalize_function_after_definition(member_func_ref);

						// Add member function to struct
						struct_ref.add_member_function(
							member_func_node,
							current_access,
							!!(conv_specs & FlashCpp::MLS_Virtual) || func_specs.is_virtual,
							func_specs.is_pure_virtual(),
							func_specs.is_override,
							func_specs.is_final,
							member_quals.cv_qualifier);
						continue;
					}

					// Handle deleted functions: skip adding to struct
					if (is_deleted) {
						// Expect ';'
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= delete'", peek_info());
						}
						// Deleted functions are not added to the struct
						continue;
					}

					// Check for function body and use delayed parsing
					if (peek() == "{"_tok) {
						member_func_ref.set_is_inline(true);
						// Save position at start of body
						SaveHandle body_start = save_token_position();

						// Skip over the function body by counting braces
						skip_balanced_braces();

						// Record for delayed parsing
						delayed_function_bodies_.push_back({
							&member_func_ref,
							body_start,
							{},		// initializer_list_start (not used)
							instantiated_name,
							struct_type_info.type_index_,
							&struct_ref,
							false,	   // has_initializer_list
							false,  // is_constructor
							false,  // is_destructor
							nullptr,	 // ctor_node
							nullptr,	 // dtor_node
							{}  // no template parameter names for specializations
						});
					} else {
						// Just a declaration, consume the semicolon
						consume(";"_tok);
					}

					// Add member function to struct
					struct_ref.add_member_function(
						member_func_node,
						current_access,
						!!(conv_specs & FlashCpp::MLS_Virtual) || func_specs.is_virtual,
						func_specs.is_pure_virtual(),
						func_specs.is_override,
						func_specs.is_final,
						member_quals.cv_qualifier);
				} else {
					// Data member - need to handle default initializers (e.g., `T* ptr = nullptr;`)
					ASTNode member_node = *member_result.node();
					if (member_node.is<DeclarationNode>()) {
						const DeclarationNode& decl_node = member_node.as<DeclarationNode>();
						const TypeSpecifierNode& type_spec = decl_node.type_specifier_node();
						std::optional<size_t> bitfield_width;
						std::optional<ASTNode> bitfield_width_expr;

						// Handle bitfield declarations: int x : 5;
						if (auto width_result = parse_bitfield_width(bitfield_width, &bitfield_width_expr); width_result.is_error()) {
							return width_result;
						}

						// Check for default initializer
						std::optional<ASTNode> default_initializer;
						if (peek() == "="_tok) {
							advance(); // consume '='
							// Parse the initializer expression
							auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
							if (init_result.is_error()) {
								return init_result;
							}
							if (init_result.node().has_value()) {
								default_initializer = *init_result.node();
							}
						} else if (peek() == "{"_tok) {
							// Brace-init default member initializer: _Tp _M_tp{};
							auto init_result = parse_brace_initializer(type_spec);
							if (init_result.is_error()) {
								return init_result;
							}
							if (init_result.node().has_value()) {
								default_initializer = *init_result.node();
							}
						}
						bool has_no_unique_address = leading_cpp_attributes.has_no_unique_address ||
												  !!(conv_specs & FlashCpp::MLS_NoUniqueAddress);
						struct_ref.add_member(member_node, current_access, default_initializer, bitfield_width, bitfield_width_expr,
											  has_no_unique_address);

						// Handle comma-separated declarations (e.g., int x, y, z;)
						while (peek() == ","_tok) {
							advance(); // consume ','

							// Parse the next member name
							auto next_member_name = advance();
							if (next_member_name.type() != Token::Type::Identifier) {
								return ParseResult::error("Expected member name after comma", peek_info());
							}

							std::optional<size_t> additional_bitfield_width;
							std::optional<ASTNode> additional_bitfield_width_expr;
							// Handle bitfield declarations: int x, y : 3;
							if (auto width_result = parse_bitfield_width(additional_bitfield_width, &additional_bitfield_width_expr); width_result.is_error()) {
								return width_result;
							}

							// Check for optional initialization
							std::optional<ASTNode> additional_init;
							if (peek() == "="_tok) {
								advance(); // consume '='
								auto init_result = parse_expression(2, ExpressionContext::Normal);
								if (init_result.is_error()) {
									return init_result;
								}
								if (init_result.node().has_value()) {
									additional_init = *init_result.node();
								}
							}

							// Create declaration with same type
							ASTNode next_member_decl = emplace_node<DeclarationNode>(
								emplace_node<TypeSpecifierNode>(type_spec),
								next_member_name);
							struct_ref.add_member(next_member_decl, current_access, additional_init, additional_bitfield_width, additional_bitfield_width_expr,
												  has_no_unique_address);
						}
					}
					// Consume semicolon after data member
					if (!consume(";"_tok)) {
						return ParseResult::error("Expected ';' after member declaration", peek_info());
					}
				}
			}

			// Expect closing brace
			if (!consume("}"_tok)) {
				return ParseResult::error("Expected '}' after class body", peek_info());
			}

			// Pop member function context
			member_function_context_stack_.pop_back();

			// Pop struct parsing context
			if (!struct_parsing_context_stack_.empty()) {
				struct_parsing_context_stack_.pop_back();
			}

			// Skip any attributes after struct/class definition (e.g., __attribute__((__deprecated__)))
			skip_cpp_attributes();

			// Expect semicolon
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after class declaration", peek_info());
			}

			// Add members to struct info (struct_info was created earlier before parsing base classes)
			for (const auto& member_decl : struct_ref.members()) {
				const DeclarationNode& decl = member_decl.declaration.as<DeclarationNode>();
				const TypeSpecifierNode& type_spec = decl.type_specifier_node();

				// Calculate member size and alignment
				auto [member_size, member_alignment] = calculateMemberSizeAndAlignment(type_spec);

				ReferenceQualifier ref_qual = type_spec.reference_qualifier();
				// C++20 [dcl.ptr]/1: preserve pointee bounds bound by a
				// parenthesized declarator without scaling storage.
				std::vector<size_t> member_pointee_dimensions;
				const bool member_pointee_array_declarator =
					type_spec.has_pointee_array_declarator();
				if (member_pointee_array_declarator && !type_spec.array_dimensions().empty()) {
					member_pointee_dimensions.assign(
						type_spec.array_dimensions().begin(),
						type_spec.array_dimensions().end());
				}
				// Phase 7B: Intern member name and use StringHandle overload
				StringHandle member_name_handle = decl.identifier_token().handle();
				const TypeId canonical_member_type_id = importCanonicalStructMemberType(
					requireFrontendContext().canonicalTypes(), type_spec, false, member_pointee_array_declarator, member_pointee_dimensions);
				struct_info->addMember(
					member_name_handle,
					type_spec.type_index(),
					canonical_member_type_id,
					member_size,
					member_alignment,
					member_decl.access,
					member_decl.default_initializer,
					ref_qual,
					ref_qual != ReferenceQualifier::None ? get_type_size_bits(type_spec.type()) : 0,
					false,
					member_pointee_dimensions,
					member_pointee_array_declarator,
					static_cast<int>(type_spec.runtime_pointer_depth()),
					member_decl.bitfield_width,
					type_spec.has_function_signature() ? std::optional(type_spec.function_signature()) : std::nullopt,
					member_decl.is_no_unique_address,
					type_spec.top_level_cv_qualifier());
			}

			// Add member functions to struct info
			for (const auto& member_func_decl : struct_ref.member_functions()) {
				if (member_func_decl.is_constructor) {
					// Add constructor to struct type info
					struct_info->addConstructor(
						member_func_decl.function_declaration,
						member_func_decl.access);
				} else if (member_func_decl.is_destructor) {
					// Add destructor to struct type info
					struct_info->addDestructor(
						member_func_decl.function_declaration,
						member_func_decl.access,
						member_func_decl.is_virtual);
				} else {
					// Handle both regular functions and member function templates
					if (member_func_decl.function_declaration.is<TemplateFunctionDeclarationNode>()) {
						// Member function template - get the inner function declaration
						const TemplateFunctionDeclarationNode& template_decl = member_func_decl.function_declaration.as<TemplateFunctionDeclarationNode>();
						const FunctionDeclarationNode& func_decl = template_decl.function_declaration().as<FunctionDeclarationNode>();
						const DeclarationNode& decl = func_decl.decl_node();

						// Phase 7B: Intern function name and use StringHandle overload
						StringHandle func_name_handle = decl.identifier_token().handle();
						struct_info->addMemberFunction(
							func_name_handle,
							member_func_decl.function_declaration,
							member_func_decl.access,
							member_func_decl.is_virtual,
							member_func_decl.is_pure_virtual,
							member_func_decl.is_override,
							member_func_decl.is_final);
					} else {
						// Regular member function
						const FunctionDeclarationNode& func_decl = member_func_decl.function_declaration.as<FunctionDeclarationNode>();
						const DeclarationNode& decl = func_decl.decl_node();

						// Phase 7B: Intern function name and use StringHandle overload
						StringHandle func_name_handle = decl.identifier_token().handle();
						struct_info->addMemberFunction(
							func_name_handle,
							member_func_decl.function_declaration,
							member_func_decl.access,
							member_func_decl.is_virtual,
							member_func_decl.is_pure_virtual,
							member_func_decl.is_override,
							member_func_decl.is_final);
					}
				}
			}
			synthesize_implicit_copy_constructor_if_needed(
				*struct_info,
				struct_type_info.type_index_,
				struct_type_info,
				instantiated_name);
			// Finalize the struct layout with base classes
			bool finalize_success;
			struct_info->setDeferredTemplateBases(
				struct_ref.deferred_template_base_classes());
			if (!struct_ref.base_classes().empty()) {
				finalize_success = struct_info->finalizeWithBases();
			} else {
				finalize_success = struct_info->finalize();
			}

			// Check for semantic errors during finalization
			if (!finalize_success) {
				return ParseResult::error(struct_info->getFinalizationError(), Token());
			}

			// StructTypeInfo already lives in the arena via createStructInfo
			struct_type_info.attachStructInfo(*struct_info);
			struct_type_info.bindStructInfoOwnership();
			if (struct_type_info.getStructInfo()) {
				struct_type_info.fallback_size_bits_ = struct_type_info.getStructInfo()->sizeInBits().value;
			}

			// Parse delayed function bodies for partial specialization member functions
			SaveHandle position_after_struct = save_token_position();
			for (auto& delayed : delayed_function_bodies_) {
				// Restore token position to the start of the function body
				restore_token_position(delayed.body_start);

				// Use the shared delayed body parsing path — identical scope setup,
				// 'this' injection, parameter registration, and member-function context
				// as all other delayed-body call sites.
				std::optional<ASTNode> body;
				auto result = parse_delayed_function_body(delayed, body);
				if (result.is_error()) {
					return result;
				}
			}

			// Clear delayed function bodies
			delayed_function_bodies_.clear();

			// Restore position after struct
			restore_token_position(position_after_struct);

			// Register the specialization PATTERN (not exact match)
			// This allows pattern matching during instantiation
			gTemplateRegistry.registerSpecializationPattern(
				QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
				template_param_nodes,
				pattern_args.toVector(),
				struct_node,
				std::nullopt, requires_clause);

			// Clean up template parameter context before returning
			clearCurrentTemplateParameters();

			return saved_position.success(struct_node);
		}

		// Set flag to indicate we're parsing a template class
		// This will prevent delayed function bodies from being parsed immediately
		parsing_template_class_ = true;
		template_param_names_.clear();
		for (StringHandle param_name : template_param_metadata.names) {
			template_param_names_.push_back(StringTable::getStringView(param_name));
		}

		// Set template parameter context for current_template_param_names_
		setCurrentTemplateParameters(
			template_param_metadata.names,
			template_param_metadata.kinds,
			template_param_metadata.non_type_categories);

		// Parse class template
		// Save scope/stack state before try block so we can restore on exception
		const size_t saved_struct_stack_size = struct_parsing_context_stack_.size();
		const size_t saved_member_func_stack_size = member_function_context_stack_.size();
		const size_t saved_scope_depth = gSymbolTable.get_current_scope_handle().scope_level;
		try {
			decl_result = parse_struct_declaration();
		} catch (const std::bad_any_cast& e) {
			// Restore parser state that may have been partially modified
			while (struct_parsing_context_stack_.size() > saved_struct_stack_size)
				struct_parsing_context_stack_.pop_back();
			while (member_function_context_stack_.size() > saved_member_func_stack_size)
				member_function_context_stack_.pop_back();
			while (gSymbolTable.get_current_scope_handle().scope_level > saved_scope_depth)
				gSymbolTable.exit_scope();

			FLASH_LOG(Templates, Error, "bad_any_cast during template struct parsing: ", e.what());
			// Skip to end of struct body
			while (!peek().is_eof() && peek() != ";"_tok) {
				if (peek() == "{"_tok) {
					skip_balanced_braces();
				} else {
					advance();
				}
			}
			if (peek() == ";"_tok)
				advance();
			decl_result = ParseResult::success();
		}

		// Clear template parameter context
		clearCurrentTemplateParameters();

		// Reset flag
		parsing_template_class_ = false;
		template_param_names_.clear();
		clearCurrentTemplateParameters();
	} else {
		// Could be:
		// 1. Deduction guide: template<typename T> ClassName(T) -> ClassName<T>;
		// 2. Function template: template<typename T> T max(T a, T b) { ... }
		// 3. Out-of-line member function: template<typename T> void Vector<T>::push_back(T v) { ... }

		// Check for deduction guide by looking for ClassName(...) -> pattern
		// Save position to peek ahead
		auto deduction_guide_check_pos = save_token_position();
		bool is_deduction_guide = false;
		std::string_view guide_class_name;

		// Try to peek: if we see [explicit] Identifier ( ... ) ->, it's a deduction guide
		if (peek() == "explicit"_tok) {
			advance();
		}
		if (peek().is_identifier()) {
			guide_class_name = peek_info().value();
			advance();
			if (peek() == "("_tok) {
				advance(); // consume '('
				// Skip parameter list
				int paren_depth = 1; // Start at 1 since we already consumed '('
				while (!peek().is_eof() && paren_depth > 0) {
					if (peek() == "("_tok)
						paren_depth++;
					else if (peek() == ")"_tok)
						paren_depth--;
					advance();
				}
				// Check for ->
				if (peek() == "->"_tok) {
					is_deduction_guide = true;
				}
			}
		}
		restore_token_position(deduction_guide_check_pos);

		if (is_deduction_guide) {
			// Parse: [explicit] ClassName(params) -> ClassName<args>;
			if (peek() == "explicit"_tok) {
				advance();
			}
			// class name
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected class name in deduction guide", current_token_);
			}
			std::string_view class_name = peek_info().value();
			advance();

			// Parse parameter list
			if (peek() != "("_tok) {
				return ParseResult::error("Expected '(' in deduction guide", current_token_);
			}
			advance(); // consume '('

			OverloadResolutionTypeSpecifierVector guide_params;
			if (peek() != ")"_tok) {
				// Parse parameters
				while (true) {
					auto param_type_result = parse_type_specifier();
					if (param_type_result.is_error()) {
						return param_type_result;
					}
					if (!param_type_result.node()->is<TypeSpecifierNode>()) {
						return ParseResult::error("Expected type specifier in deduction guide parameter", current_token_);
					}
					guide_params.push_back(param_type_result.node()->as<TypeSpecifierNode>());

					// Allow pointer/reference declarators directly in guide parameters (e.g., T*, const T&, etc.)
					if (!guide_params.empty()) {
						TypeSpecifierNode& param_type = guide_params.back();

						// Handle array reference pattern: _Type(&)[_ArrayExtent] or _Type(&&)[_ArrayExtent]
						// Also handle function pointer pattern: _Type(*)(Args...)
						if (peek() == "("_tok) {
							SaveHandle paren_pos = save_token_position();
							advance(); // consume '('

							auto pre_ref_qualifiers = param_type.reference_qualifier();
							auto pre_pointer_depth = param_type.pointer_depth();
							bool is_func_ptr = (peek() == "*"_tok);
							consume_pointer_ref_modifiers(param_type);

							// Optional identifier inside parens
							if (param_type.is_reference() && peek().is_identifier()) {
								advance(); // skip name
							}

							if ((param_type.is_reference() || is_func_ptr) && peek() == ")"_tok) {
								advance(); // consume ')'
								if (param_type.is_reference() && peek() == "["_tok) {
									advance(); // consume '['
									// Skip array extent expression
									while (!peek().is_eof() && peek() != "]"_tok) {
										advance();
									}
									if (peek() == "]"_tok) {
										advance(); // consume ']'
									}
									param_type.set_array(true);
									discard_saved_token(paren_pos);
								} else if (is_func_ptr && peek() == "("_tok) {
									// Function pointer parameter list: (*)(Args...)
									advance(); // consume '('
									while (!peek().is_eof() && peek() != ")"_tok) {
										auto fp_param_result = parse_type_specifier();
										if (fp_param_result.is_error())
											break;
										while (peek() == "*"_tok || peek() == "&"_tok || peek() == "&&"_tok ||
											   peek() == "const"_tok || peek() == "volatile"_tok) {
											advance();
										}
										if (peek() == "..."_tok)
											advance();
										if (peek() == ","_tok) {
											advance();
										} else {
											break;
										}
									}
									if (peek() == ")"_tok) {
										advance(); // consume ')'
										// Handle noexcept on function pointer
										if (peek() == "noexcept"_tok) {
											advance();
											if (peek() == "("_tok)
												skip_balanced_parens();
										}
										discard_saved_token(paren_pos);
									} else {
										param_type.limit_pointer_depth(pre_pointer_depth);
										param_type.set_reference_qualifier(pre_ref_qualifiers);
										restore_token_position(paren_pos);
									}
								} else {
									param_type.limit_pointer_depth(pre_pointer_depth); // restore
									param_type.set_reference_qualifier(pre_ref_qualifiers); // restore
									restore_token_position(paren_pos);
								}
							} else {
								param_type.limit_pointer_depth(pre_pointer_depth); // restore
								param_type.set_reference_qualifier(pre_ref_qualifiers); // restore
								restore_token_position(paren_pos);
							}
						}

						// Parse pointer levels with optional CV-qualifiers
						consume_pointer_ref_modifiers(param_type);
					}

					// Handle pack expansion '...' (e.g., _Up...)
					if (peek() == "..."_tok) {
						advance(); // consume '...'
					}

					// Optional parameter name (ignored)
					if (peek().is_identifier()) {
						advance();
					}

					// Also handle '...' after parameter name
					if (peek() == "..."_tok) {
						advance(); // consume '...'
					}

					// Handle default argument (e.g., _Allocator = _Allocator())
					if (peek() == "="_tok) {
						advance(); // consume '='
						// Skip the default argument expression (balanced parens/angles)
						int paren_depth = 0;
						int angle_depth = 0;
						while (!peek().is_eof()) {
							if (peek() == "("_tok) {
								advance();
								paren_depth++;
							} else if (peek() == ")"_tok && paren_depth > 0) {
								advance();
								paren_depth--;
							} else if (peek() == "<"_tok) {
								advance();
								angle_depth++;
							} else if (peek() == ">"_tok && angle_depth > 0) {
								advance();
								angle_depth--;
							} else if (peek() == ">>"_tok && angle_depth >= 2) {
								advance();
								angle_depth -= 2;
							} else if (peek() == ">>"_tok && angle_depth == 1) {
								split_right_shift_token();
								advance();
								angle_depth--;
							} else if (paren_depth == 0 && angle_depth == 0 &&
									   (peek() == ","_tok || peek() == ")"_tok)) {
								break;
							} else {
								advance();
							}
						}
					}

					if (peek() == ","_tok) {
						advance();
						continue;
					}
					break;
				}
			}

			if (peek() != ")"_tok) {
				return ParseResult::error("Expected ')' in deduction guide", current_token_);
			}
			advance(); // consume ')'

			// Expect ->
			if (peek() != "->"_tok) {
				return ParseResult::error("Expected '->' in deduction guide", current_token_);
			}
			advance(); // consume '->'

			// Parse deduced type: ClassName<args>
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected class name after '->' in deduction guide", current_token_);
			}
			advance(); // consume class name (should match)

			// Parse template arguments
			std::vector<ASTNode> deduced_type_nodes;
			auto deduced_args_opt = parse_explicit_template_arguments(&deduced_type_nodes);
			if (!deduced_args_opt.has_value()) {
				return ParseResult::error("Expected template arguments in deduction guide", current_token_);
			}
			if (deduced_type_nodes.size() != deduced_args_opt->size()) {
				return ParseResult::error("Unsupported deduction guide arguments", current_token_);
			}

			// Expect semicolon
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after deduction guide", current_token_);
			}

			// Create DeductionGuideNode
			auto guide_node = emplace_node<DeductionGuideNode>(
				template_param_nodes,
				class_name,
				std::move(guide_params),
				std::move(deduced_type_nodes));

			// Register the deduction guide
			gTemplateRegistry.register_deduction_guide(class_name, guide_node);

			return saved_position.success();
		}

		// Try to detect out-of-line member function definition
		// Pattern: ReturnType ClassName<TemplateArgs>::FunctionName(...)
		TemplateParameterVector inner_template_param_nodes;
		TemplateParamNameVector inner_template_param_names;
		auto out_of_line_result = try_parse_out_of_line_template_member(
			template_param_nodes,
			template_param_names,
			inner_template_param_nodes,
			inner_template_param_names,
			requires_clause);
		if (out_of_line_result.has_value()) {
			return saved_position.success();	 // Successfully parsed out-of-line definition
		}

		// Check if this is a function template specialization (template<>)
		// For specializations, we need to parse and instantiate immediately as a concrete function
		if (is_specialization) {
			// Parse the function with explicit template arguments in the name
			// Pattern: template<> ReturnType FunctionName<Args>(params) { body }

			// Parse return type and function name
			auto type_and_name_result = parse_type_and_name(CVQualifier::None);
			if (type_and_name_result.is_error()) {
				return type_and_name_result;
			}

			if (!type_and_name_result.node().has_value() || !type_and_name_result.node()->is<DeclarationNode>()) {
				return ParseResult::error("Expected function name in template specialization", current_token_);
			}

			DeclarationNode& decl_node = type_and_name_result.node()->as<DeclarationNode>();
			std::string_view func_base_name = decl_node.identifier_token().value();

			// Parse explicit template arguments (e.g., <int>, <int, int>)
			TemplateArgumentVector spec_template_args;
			if (peek() == "<"_tok) {
				auto template_args_opt = parse_explicit_template_arguments();
				if (!template_args_opt.has_value()) {
					return ParseResult::error("Failed to parse template arguments in function specialization", current_token_);
				}
				spec_template_args = *template_args_opt;
			}

			// Parse function parameters
			auto func_result = parse_function_declaration(decl_node);
			if (func_result.is_error()) {
				return func_result;
			}

			if (!func_result.node().has_value() || !func_result.node()->is<FunctionDeclarationNode>()) {
				return ParseResult::error("Failed to parse function in template specialization", current_token_);
			}

			FunctionDeclarationNode& func_node = func_result.node()->as<FunctionDeclarationNode>();

			// Store non-type template arguments on the function node for use in codegen
			// This enables generating correct mangled names for template specializations like get<0>
			std::vector<int64_t> non_type_args;
			for (const auto& arg : spec_template_args) {
				if (arg.is_value) {
					non_type_args.push_back(arg.value);
				}
			}
			if (!non_type_args.empty()) {
				func_node.set_non_type_template_args(std::move(non_type_args));
			}

			// Consume trailing specifiers (const, volatile, noexcept, throw(), __attribute__, etc.)
			// CV and ref qualifiers are captured in spec_quals for signature matching
			FlashCpp::MemberQualifiers spec_quals;
			skip_function_trailing_specifiers(spec_quals);

			// Parse the function body, or accept forward declaration (;)
			// C++ allows full specialization declarations without a body:
			//   template<> void foo<int>(int);
			if (peek() == ";"_tok) {
				advance(); // consume ';'
				// Forward declaration of a full specialization.
				// Register it with the template registry so the signature is known when used later.
				NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
				StringHandle func_handle = StringTable::getOrInternStringHandle(func_base_name);
				gTemplateRegistry.registerSpecialization(
					QualifiedIdentifier{current_handle, func_handle},
					spec_template_args.toVector(),
					*func_result.node());

				return saved_position.success(*func_result.node());
			}
			if (peek() != "{"_tok && peek() != "try"_tok) {
				std::string error_msg = "Template specializations must have a definition (body)";
				if (!peek().is_eof()) {
					error_msg += ", found '" + std::string(peek_info().value()) + "'";
				}
				return ParseResult::error(error_msg, current_token_);
			}

			// Enter function scope with RAII guard for parsing the body
			FlashCpp::SymbolTableScope func_body_scope(ScopeType::Function);

			// Register parameters in symbol table using shared helper
			register_parameters_in_scope(func_node.parameter_nodes());

			// Parse the function body
			auto body_result = parse_function_body();  // handles function-try-blocks too

			if (body_result.is_error()) {
				return body_result;
			}

			// Set the body on the function
			if (body_result.node().has_value()) {
				func_node.set_definition(*body_result.node());
				finalize_function_signature_after_definition(func_node);
			}

			// Register the specialization with the template registry
			// This makes it available when the template is instantiated with these args
			// Build the qualified name including current namespace path
			NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
			StringHandle func_handle = StringTable::getOrInternStringHandle(func_base_name);

			ASTNode func_node_copy = *func_result.node();

			// Compute and set the proper mangled name for the specialization
			const NamespaceHandle namespace_handle = current_handle;

			// Generate proper C++ ABI mangled name
			FunctionDeclarationNode& func_for_mangling = func_node_copy.as<FunctionDeclarationNode>();

			const DeclarationNode& decl2 = func_for_mangling.decl_node();
			const TypeSpecifierNode& return_type = decl2.type_specifier_node();
			std::vector<TypeSpecifierNode> param_types;
			for (const auto& param_node : func_for_mangling.parameter_nodes()) {
				if (param_node.is<DeclarationNode>()) {
					param_types.push_back(param_node.as<DeclarationNode>().type_specifier_node());
				}
			}
			NameMangling::MangledName specialization_mangled_name =
				NameMangling::generateMangledNameForSpecialization(
					func_base_name, return_type, param_types, spec_template_args,
					func_for_mangling.is_variadic(), StringHandle{}, namespace_handle, false);

			func_for_mangling.set_mangled_name(specialization_mangled_name.view());

			gTemplateRegistry.registerSpecialization(
				QualifiedIdentifier{current_handle, func_handle},
				spec_template_args.toVector(),
				func_node_copy);

			// Also add to symbol table so codegen can find it during overload resolution
			// Use the base function name (without template args) so it can be looked up
			gSymbolTable.insert(func_base_name, func_node_copy);

			// Also add to AST so it gets code-generated
			return saved_position.success(func_node_copy);
		}

		// Otherwise, parse as function template using shared helper (Phase 6)
		// Note: current_template_param_names_ was already set earlier (line ~22659) after template parameter
		// parsing, so template parameters are recognized when parsing the return type.

		ASTNode template_func_node;
		auto body_result = parse_template_function_declaration_body(template_param_nodes, requires_clause, template_func_node);

		// Clean up template parameter context
		clearCurrentTemplateParameters();
		has_parameter_packs_ = saved_has_packs;

		if (body_result.is_error()) {
			return body_result;
		}

		// Get the function name for registration
		const TemplateFunctionDeclarationNode& template_decl = template_func_node.as<TemplateFunctionDeclarationNode>();
		const FunctionDeclarationNode& func_decl = template_decl.function_declaration().as<FunctionDeclarationNode>();
		const DeclarationNode& func_decl_node = func_decl.decl_node();

		// Register the template in the template registry
		// If we're in a namespace, register with both simple and qualified names
		std::string_view simple_name = func_decl_node.identifier_token().value();

		// Add debug logging for __call_is_nt to track hang location
		if (simple_name == "__call_is_nt") {
			FLASH_LOG(Templates, Trace, "[DEBUG_HANG] Registering __call_is_nt template");
			FLASH_LOG(Templates, Trace, "[DEBUG_HANG] Function has ", func_decl.parameter_nodes().size(), " parameters");
		}

		// Register with QualifiedIdentifier — handles both simple and namespace-qualified keys
		gTemplateRegistry.registerTemplate(
			QualifiedIdentifier::fromQualifiedName(simple_name, gSymbolTable.get_current_namespace_handle()),
			template_func_node);

		// Add the template function to the symbol table so it can be found during overload resolution
		gSymbolTable.insert(simple_name, template_func_node);

		// Publish signature-aware TemplateDeclId for namespace/global free
		// function templates. Matching structural signatures reuse an id;
		// distinct overloads get distinct signature indices. The function name
		// parses after the return type, so declared type parameters stamp
		// retroactively once the id is known.
		const ScopeType publish_scope = gSymbolTable.get_current_scope_type();
		if (publish_scope == ScopeType::Global || publish_scope == ScopeType::Namespace) {
			const StringHandle function_name = func_decl_node.identifier_token().handle();
			const OwnerId owner =
				ownerIdFromNamespaceHandle(gSymbolTable.get_current_namespace_handle());
			FrontendContext& front_end = requireFrontendContext();
			TemplateFunctionDeclarationNode& published_template =
				template_func_node.as<TemplateFunctionDeclarationNode>();
			if (!published_template.has_template_decl_id()) {
				if (const std::vector<ASTNode>* entries =
						gTemplateRegistry.lookupAllTemplates(function_name)) {
					for (const ASTNode& entry : *entries) {
						if (!entry.is<TemplateFunctionDeclarationNode>()) {
							continue;
						}
						const TemplateFunctionDeclarationNode& sibling =
							entry.as<TemplateFunctionDeclarationNode>();
						if (&sibling == &published_template || !sibling.has_template_decl_id() ||
							front_end.templateDecls().primaryFunctionTemplateOwner(sibling.template_decl_id()) != owner) {
							continue;
						}
						stampFunctionTemplateOwnParameters(published_template, sibling.template_decl_id());
						if (primaryFunctionTemplatesHaveMatchingSignature(published_template, sibling, SignatureTypeMatchMode::AllowStructuralFallback)) {
							published_template.set_template_decl_id(sibling.template_decl_id());
							break;
						}
					}
				}
			}
			if (!published_template.has_template_decl_id()) {
				const uint32_t signature_index =
					front_end.templateDecls().nextFunctionSignatureIndex(owner, function_name);
				published_template.set_template_decl_id(
					front_end.templateDecls().publishPrimaryFunctionTemplate(
						owner, function_name, signature_index));
			}
			stampPublishedFunctionTemplateParameters(published_template);
		}

		return saved_position.success(template_func_node);
	}

	if (decl_result.is_error()) {
		return decl_result;
	}

	if (!decl_result.node().has_value()) {
		return ParseResult::error("Expected function or class declaration after template parameter list", current_token_);
	}

	ASTNode decl_node = *decl_result.node();

	// Create appropriate template node based on what was parsed
	// Note: Function templates are now handled above via parse_template_function_declaration_body() (Phase 6)
	if (decl_node.is<StructDeclarationNode>()) {
		// Create a TemplateClassDeclarationNode with parameter names for lookup
		TemplateParamNameViewVector param_names;
		for (StringHandle param_name : template_param_metadata.names) {
			param_names.push_back(StringTable::getStringView(param_name));
		}

		auto template_class_node = emplace_node<TemplateClassDeclarationNode>(
			template_param_nodes,
			std::move(param_names),
			decl_node);
		const StructDeclarationNode& struct_decl = decl_node.as<StructDeclarationNode>();
		if (!struct_decl.has_template_decl_id()) {
			throw InternalError("primary class template missing TemplateDeclId after parse");
		}
		template_class_node.as<TemplateClassDeclarationNode>().set_template_decl_id(
			struct_decl.template_decl_id());
		// Anchor the pattern node under its TemplateDeclId so identity-based
		// owner-chain resolution (owner EntityId + member name) yields the
		// instantiable pattern without a spelling lookup.
		requireFrontendContext().templateDecls().attachPrimaryClassTemplatePattern(
			struct_decl.template_decl_id(),
			template_class_node);

		// Attach deferred member function bodies for two-phase lookup
		// These will be parsed during template instantiation when TypeInfo is available
		if (!pending_template_deferred_bodies_.empty()) {
			auto& template_class = template_class_node.as<TemplateClassDeclarationNode>();
			template_class.set_deferred_bodies(std::move(pending_template_deferred_bodies_));
			pending_template_deferred_bodies_.clear();  // Clear for next template
		}

		// Register the template in the template registry
		// If we're in a namespace, register with both simple and qualified names
		std::string_view simple_name = StringTable::getStringView(struct_decl.name());

		// Register with QualifiedIdentifier — handles both simple and namespace-qualified keys
		// Note: simple_name may already be qualified (e.g., "std::numeric_limits") if
		// parse_struct_declaration prepended the namespace. fromQualifiedName() handles both cases.
		FLASH_LOG_FORMAT(Templates, Debug, "Registering template class: '{}'", simple_name);
		gTemplateRegistry.registerTemplate(
			QualifiedIdentifier::fromQualifiedName(simple_name, gSymbolTable.get_current_namespace_handle()),
			template_class_node);

		// Primary templates shouldn't be added to AST - only instantiations and specializations
		// Return success with no node so the caller doesn't add it to ast_nodes_
		return saved_position.success();
	} else {
		return ParseResult::error("Unsupported template declaration type", current_token_);
	}
}

// Helper: Parse base class list for a member struct template.
// The ':' has already been consumed by the caller.
// Since we are inside a template body, all base classes are stored as deferred entries
// (using add_deferred_template_base_class / add_base_class with is_deferred=true) so they
// are resolved during later template instantiation.
ParseResult Parser::parse_member_struct_template_base_class_list(
	StructDeclarationNode& struct_ref,
	bool is_class) {
	do {
		// Optional 'virtual' keyword
		bool is_virtual_base = false;
		if (peek() == "virtual"_tok) {
			is_virtual_base = true;
			advance();
		}

		// Optional access specifier
		AccessSpecifier base_access = is_class ? AccessSpecifier::Private : AccessSpecifier::Public;
		parse_base_access_specifier(base_access);
		// Allow virtual after access specifier too
		if (!is_virtual_base && peek() == "virtual"_tok) {
			is_virtual_base = true;
			advance();
		}

		if (!peek().is_identifier()) {
			return ParseResult::error("Expected base class name", peek_info());
		}

		SaveHandle base_specifier_replay_position = save_token_position();
		Token base_name_token = advance();
		StringBuilder base_class_name_builder;
		base_class_name_builder.append(base_name_token.value());

		// Handle qualified names (e.g., ns::Base)
		while (peek() == "::"_tok) {
			advance(); // consume '::'
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected identifier after '::'", peek_info());
			}
			auto next_tok = advance();
			base_class_name_builder.append("::"sv).append(next_tok.value());
			base_name_token = next_tok;
		}
		std::string_view base_class_name = base_class_name_builder.commit();

		// Check for template arguments
		if (peek() == "<"_tok) {
			std::vector<ASTNode> template_arg_nodes;
			auto template_args_opt = parse_explicit_template_arguments(&template_arg_nodes);
			if (!template_args_opt.has_value()) {
				return ParseResult::error("Failed to parse template arguments for base class", peek_info());
			}

			auto post_info_opt = consume_base_class_qualifiers_after_template_args();
			if (!post_info_opt.has_value()) {
				return ParseResult::error("Expected member name after '::'", current_token_);
			}
			auto post_info = *post_info_opt;

			// Always defer since we are inside a template body
			auto arg_infos = build_template_arg_infos(*template_args_opt, template_arg_nodes);
			StringHandle template_name_handle = StringTable::getOrInternStringHandle(base_class_name);
			auto [replay_definition_lookup_context, replay_template_parameters] =
				buildDeferredBaseReplayMetadata(
					base_name_token,
					struct_ref.name());
			struct_ref.add_deferred_template_base_class(
				template_name_handle,
				std::move(arg_infos),
				std::move(post_info.member_type_chain),
				base_access,
				is_virtual_base,
				post_info.is_pack_expansion,
				base_specifier_replay_position,
				replay_definition_lookup_context,
				std::move(replay_template_parameters));
		} else {
			// Simple identifier base class – look it up now; defer only if it's a template parameter
			const StringHandle base_name_handle = StringTable::getOrInternStringHandle(base_class_name);
			const auto parameter_kind = currentTemplateParamKind(base_name_handle);
			const auto& current_parameter_names = currentTemplateParamNames();
			const bool is_current_template_parameter =
				std::find(current_parameter_names.begin(), current_parameter_names.end(), base_name_handle) !=
				current_parameter_names.end();
			const bool is_type_template_parameter = is_current_template_parameter &&
				(!parameter_kind.has_value() ||
					*parameter_kind == TemplateParameterKind::Type);
			auto type_it = getTypesByNameMap().find(base_name_handle);
			if (type_it != getTypesByNameMap().end() && !is_type_template_parameter) {
				// Concrete type found – register immediately (no deferral needed)
				struct_ref.add_base_class(base_class_name, type_it->second->type_index_, base_access, is_virtual_base, /*is_deferred=*/false);
			} else {
				// A type parameter can already have a placeholder in the type map. Keep it
				// deferred so instantiation substitutes the member template's argument.
				struct_ref.add_base_class(base_class_name, TypeIndex{}, base_access, is_virtual_base, /*is_deferred=*/true);
			}
		}
		// Variadic base pack expansion: struct List : Bases...
		if (peek() == "..."_tok) {
			advance();
		}
	} while (consume(","_tok));

	return ParseResult::success();
}

// Resolve a qualified member class-template-id to its published pattern by
// identity: the owner chain resolves to a class EntityId (the owner spelling
// is a type-system lookup key only), the member name plus the class-owned
// OwnerId find the TemplateDeclId, and the anchored pattern node under that
// id is returned. Fail-closed: every miss returns nullopt and the caller
// falls back to the registry lookup.
std::optional<ASTNode> Parser::findClassTemplatePatternByIdentityChain(
	std::string_view template_name) {
	const size_t separator = template_name.rfind("::");
	if (separator == std::string_view::npos ||
		separator + 2 >= template_name.size()) {
		return std::nullopt;
	}
	const std::string_view owner_chain = template_name.substr(0, separator);
	const std::string_view member_name = template_name.substr(separator + 2);
	if (owner_chain.empty() || member_name.empty()) {
		return std::nullopt;
	}
	const std::optional<OwnerId> owner = resolveOwnerChainClassOwner(owner_chain);
	if (!owner.has_value()) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const std::optional<TemplateDeclId> primary_decl =
		front_end.templateDecls().findPrimaryClassTemplate(
			*owner, StringTable::getOrInternStringHandle(member_name));
	FLASH_LOG_FORMAT(Templates, Trace,
					 "identity chain resolution for '{}': owner='{}' member='{}' -> {}",
					 template_name, owner_chain, member_name,
					 primary_decl.has_value() ? "found" : "missing");
	if (!primary_decl.has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> pattern =
		front_end.templateDecls().primaryClassTemplatePattern(*primary_decl);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return std::nullopt;
	}
	const TemplateClassDeclarationNode& primary =
		pattern->as<TemplateClassDeclarationNode>();
	if (!primary.has_template_decl_id() ||
		primary.template_decl_id() != *primary_decl) {
		return std::nullopt;
	}
	return pattern;
}

// Resolve a qualified member alias-template-id through published identity:
// the owner chain yields a class EntityId and the alias primary's
// TemplateDeclId, and the anchored TemplateAliasNode under that id is
// returned. Fail-closed: every miss returns nullopt and the caller falls
// back to the registry lookup.
std::optional<ASTNode> Parser::findAliasTemplateByIdentityChain(
	std::string_view alias_template_name) {
	const size_t separator = alias_template_name.rfind("::");
	if (separator == std::string_view::npos ||
		separator + 2 >= alias_template_name.size()) {
		return std::nullopt;
	}
	const std::string_view owner_chain = alias_template_name.substr(0, separator);
	const std::string_view member_name = alias_template_name.substr(separator + 2);
	if (owner_chain.empty() || member_name.empty()) {
		return std::nullopt;
	}
	const std::optional<OwnerId> owner = resolveOwnerChainClassOwner(owner_chain);
	if (!owner.has_value()) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const std::optional<TemplateDeclId> primary_decl =
		front_end.templateDecls().findPrimaryAliasTemplate(
			*owner, StringTable::getOrInternStringHandle(member_name));
	FLASH_LOG_FORMAT(Templates, Trace,
					 "alias identity chain resolution for '{}': owner='{}' member='{}' -> {}",
					 alias_template_name, owner_chain, member_name,
					 primary_decl.has_value() ? "found" : "missing");
	if (!primary_decl.has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> alias_pattern =
		front_end.templateDecls().primaryAliasPattern(*primary_decl);
	if (!alias_pattern.has_value() || !alias_pattern->is<TemplateAliasNode>()) {
		return std::nullopt;
	}
	return alias_pattern;
}

std::optional<ASTNode> Parser::findClassTemplatePatternBySpelling(
	std::string_view template_name) {
	if (published_template_lookup_override_.has_value() && published_template_lookup_override_->name == StringTable::getOrInternStringHandle(template_name)) {
		FrontendContext& front_end = requireFrontendContext();
		const TemplateDeclId primary = published_template_lookup_override_->primary;
		if (front_end.templateDecls().primaryClassTemplateOwner(primary).has_value()) {
			const std::optional<ASTNode> pattern = front_end.templateDecls().primaryClassTemplatePattern(primary);
			if (pattern.has_value() && pattern->is<TemplateClassDeclarationNode>()) {
				const TemplateClassDeclarationNode& declaration = pattern->as<TemplateClassDeclarationNode>();
				if (declaration.has_template_decl_id() && declaration.template_decl_id() == primary) {
					return pattern;
				}
			}
		}
		return std::nullopt;
	}
	if (template_name.find("::"sv) != std::string_view::npos) {
		if (auto identity_pattern =
				findClassTemplatePatternByIdentityChain(template_name);
			identity_pattern.has_value()) {
			return identity_pattern;
		}
	}
	return gTemplateRegistry.lookupTemplate(template_name);
}

// Spelling-only readers (constant evaluation, protocol lookup, parser
// static-member lookup) cannot start from a request primary. Resolve it from the
// same declared name first, then rebuild the context-owned key from the
// published primary and converted arguments. A shape that cannot publish keeps
// the flat compatibility map authoritative; no spelling or flat projection
// becomes identity here.
std::optional<ASTNode> lookupExactClassSpecializationForReader(Parser& parser, std::string_view template_name, std::span<const TemplateTypeArg> arguments) {
	const std::optional<ASTNode> primary_node = parser.findClassTemplatePatternBySpelling(template_name);
	if (primary_node.has_value() && primary_node->is<TemplateClassDeclarationNode>()) {
		const TemplateClassDeclarationNode& primary = primary_node->as<TemplateClassDeclarationNode>();
		std::vector<TemplateTypeArg> converted(arguments.begin(), arguments.end());
		normalizeClassIntegralArguments(converted, primary.template_parameters());
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		for (TemplateTypeArg& argument : converted) {
			const CanonicalValueBinding& binding = argument.class_value_binding;
			if (!binding.isUnbound() && !binding.isDeferred() && !table.resolveValue(binding)) {
				// A speculative pass may have published a binding that its
				// rollback invalidated. tryConvertClassTemplateValue preserves a
				// prior unsupported binding, so clear it on this local copy and
				// rebuild from the argument's published facts instead of letting
				// a stale slot silently fail the canonical key.
				argument.class_value_binding = CanonicalValueBinding{};
			}
		}
		bindClassTemplateValues(primary.template_parameters(), converted);
		if (const auto found = lookupExactClassSpecializationByIdentity(requireFrontendContext(), &primary, converted, TypeId{})) {
			return found;
		}
	}
	return gTemplateRegistry.lookupExactSpecialization(template_name, arguments);
}

std::optional<ASTNode> Parser::findAliasTemplateBySpelling(
	std::string_view alias_template_name) {
	if (published_template_lookup_override_.has_value() &&
		published_template_lookup_override_->name == StringTable::getOrInternStringHandle(alias_template_name)) {
		FrontendContext& front_end = requireFrontendContext();
		const TemplateDeclId primary = published_template_lookup_override_->primary;
		if (front_end.templateDecls().primaryAliasTemplateOwner(primary).has_value()) {
			const std::optional<ASTNode> alias_pattern = front_end.templateDecls().primaryAliasPattern(primary);
			if (alias_pattern.has_value() && alias_pattern->is<TemplateAliasNode>()) {
				const TemplateAliasNode& declaration = alias_pattern->as<TemplateAliasNode>();
				if (declaration.has_template_decl_id() && declaration.template_decl_id() == primary) {
					return alias_pattern;
				}
			}
		}
		return std::nullopt;
	}
	if (alias_template_name.find("::"sv) != std::string_view::npos) {
		if (auto identity_alias =
				findAliasTemplateByIdentityChain(alias_template_name);
			identity_alias.has_value()) {
			return identity_alias;
		}
	}
	return gTemplateRegistry.lookup_alias_template(alias_template_name);
}

std::optional<Parser::KnownMemberTemplate> Parser::findKnownQualifiedMemberTemplate(
	std::string_view qualified_name,
	std::string_view simple_member_name) {
	// lookupTemplate returns class templates preferentially, else function
	// templates. Both are valid `<` gate hits; only unexpected node kinds fail.
	auto classify_registry_template = [](ASTNode node) -> KnownMemberTemplate {
		if (node.is<TemplateClassDeclarationNode>()) {
			return KnownMemberTemplate{KnownMemberTemplateKind::Class, node};
		}
		if (node.is<TemplateFunctionDeclarationNode>()) {
			return KnownMemberTemplate{KnownMemberTemplateKind::Function, node};
		}
		throw InternalError(
			"template registry lookup returned a non-class/non-function pattern");
	};

	// Qualified / identity-first so owner-colliding simple names do not
	// select the wrong parameter list for argument parsing.
	if (auto node = findClassTemplatePatternBySpelling(qualified_name);
		node.has_value()) {
		// Identity-chain hits are class patterns; spelling fallback uses
		// lookupTemplate and may therefore yield a function template.
		return classify_registry_template(*node);
	}
	if (auto node = findVariableTemplateBySpelling(qualified_name);
		node.has_value()) {
		if (!node->is<TemplateVariableDeclarationNode>()) {
			throw InternalError(
				"variable-template spelling resolution returned a non-variable pattern");
		}
		return KnownMemberTemplate{KnownMemberTemplateKind::Variable, *node};
	}
	if (auto node = findAliasTemplateBySpelling(qualified_name);
		node.has_value()) {
		if (!node->is<TemplateAliasNode>()) {
			throw InternalError(
				"alias-template spelling resolution returned a non-alias pattern");
		}
		return KnownMemberTemplate{KnownMemberTemplateKind::Alias, *node};
	}

	if (!simple_member_name.empty()) {
		if (auto node = gTemplateRegistry.lookupTemplate(simple_member_name);
			node.has_value()) {
			return classify_registry_template(*node);
		}
		if (auto node = gTemplateRegistry.lookupVariableTemplate(simple_member_name);
			node.has_value()) {
			if (!node->is<TemplateVariableDeclarationNode>()) {
				throw InternalError(
					"variable-template spelling resolution returned a non-variable pattern");
			}
			return KnownMemberTemplate{KnownMemberTemplateKind::Variable, *node};
		}
		if (auto node = gTemplateRegistry.lookup_alias_template(simple_member_name);
			node.has_value()) {
			if (!node->is<TemplateAliasNode>()) {
				throw InternalError(
					"alias-template spelling resolution returned a non-alias pattern");
			}
			return KnownMemberTemplate{KnownMemberTemplateKind::Alias, *node};
		}
	}
	return std::nullopt;
}

// Resolve a qualified member variable-template-id through published
// identity: the owner chain yields a class EntityId and the variable
// primary's TemplateDeclId, and the anchored TemplateVariableDeclarationNode
// under that id is returned. Fail-closed: every miss returns nullopt and the
// caller falls back to the registry lookup.
std::optional<ASTNode> Parser::findVariableTemplateByIdentityChain(
	std::string_view variable_template_name) {
	const size_t separator = variable_template_name.rfind("::");
	if (separator == std::string_view::npos ||
		separator + 2 >= variable_template_name.size()) {
		return std::nullopt;
	}
	const std::string_view owner_chain = variable_template_name.substr(0, separator);
	const std::string_view member_name = variable_template_name.substr(separator + 2);
	if (owner_chain.empty() || member_name.empty()) {
		return std::nullopt;
	}
	const std::optional<OwnerId> owner = resolveOwnerChainClassOwner(owner_chain);
	if (!owner.has_value()) {
		return std::nullopt;
	}
	FrontendContext& front_end = requireFrontendContext();
	const std::optional<TemplateDeclId> primary_decl =
		front_end.templateDecls().findPrimaryVariableTemplate(
			*owner, StringTable::getOrInternStringHandle(member_name));
	FLASH_LOG_FORMAT(Templates, Trace,
					 "variable identity chain resolution for '{}': owner='{}' member='{}' -> {}",
					 variable_template_name, owner_chain, member_name,
					 primary_decl.has_value() ? "found" : "missing");
	if (!primary_decl.has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> variable_pattern =
		front_end.templateDecls().primaryVariablePattern(*primary_decl);
	if (!variable_pattern.has_value() ||
		!variable_pattern->is<TemplateVariableDeclarationNode>()) {
		return std::nullopt;
	}
	return variable_pattern;
}

std::optional<ASTNode> Parser::findVariableTemplateBySpelling(
	std::string_view variable_template_name) {
	if (variable_template_name.find("::"sv) != std::string_view::npos) {
		if (auto identity_variable =
				findVariableTemplateByIdentityChain(variable_template_name);
			identity_variable.has_value()) {
			return identity_variable;
		}
	}
	return gTemplateRegistry.lookupVariableTemplate(variable_template_name);
}

const TemplateClassDeclarationNode* Parser::findPrimaryClassTemplateForStamping(
	StringHandle primary_template_name) {
	if (!primary_template_name.isValid()) {
		return nullptr;
	}
	const std::optional<ASTNode> pattern = findClassTemplatePatternBySpelling(
		StringTable::getStringView(primary_template_name));
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return nullptr;
	}
	return &pattern->as<TemplateClassDeclarationNode>();
}

const TemplateClassDeclarationNode* Parser::findPrimaryForSpecializationIdentity(QualifiedIdentifier qi) {
	FrontendContext& front_end = requireFrontendContext();
	if (!qi.hasNamespace()) {
		// A global primary is published under the global namespace owner and its
		// unqualified name. Resolve it by that identity instead of the flat
		// spelling, which collides with same-named primaries in named namespaces.
		const NamespaceHandle ns = qi.namespace_handle.isValid() ? qi.namespace_handle : NamespaceRegistry::GLOBAL_NAMESPACE;
		const std::optional<TemplateDeclId> primary_decl = front_end.templateDecls().findPrimaryClassTemplate(ownerIdFromNamespaceHandle(ns), qi.identifier_handle);
		if (!primary_decl.has_value()) {
			return nullptr;
		}
		const std::optional<ASTNode> pattern = front_end.templateDecls().primaryClassTemplatePattern(*primary_decl);
		if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
			return nullptr;
		}
		return &pattern->as<TemplateClassDeclarationNode>();
	}
	const StringHandle qualified = gNamespaceRegistry.buildQualifiedIdentifier(qi.namespace_handle, qi.identifier_handle);
	const std::optional<ASTNode> pattern = findClassTemplatePatternBySpelling(StringTable::getStringView(qualified));
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return nullptr;
	}
	return &pattern->as<TemplateClassDeclarationNode>();
}

// Parse a C++20 concept declaration
// Syntax: concept Name = constraint_expression;
// Where constraint_expression can be a requires expression, a type trait, or a conjunction/disjunction
ParseResult Parser::parse_member_struct_template(StructDeclarationNode& struct_node, [[maybe_unused]] AccessSpecifier access) {
	ScopedTokenPosition saved_position(*this);

	// The legacy `Owner::Member` registry key drops the enclosing namespace and
	// collides when two namespaces declare the same class/member template pair.
	// Only a class-template owner needs the namespace-qualified bridge: plain
	// nested classes already resolve their members through published EntityIds
	// and must not acquire spelling alias keys. The struct parsing context
	// carries the namespace-qualified owner chain that published the enclosing
	// class's TemplateDeclId, so identity-chain resolution binds the member by
	// declaration once the namespace is preserved.
	auto namespaceQualifiedMemberKey = [this](const StructDeclarationNode& owner, std::string_view member_name) {
		if (!owner.has_template_decl_id()) {
			return StringHandle{};
		}
		const StringHandle owner_name = getStructQualifiedNameForRegistration(owner);
		if (!owner_name.isValid()) {
			return StringHandle{};
		}
		return StringTable::getOrInternStringHandle(
			StringBuilder().append(owner_name).append("::"sv).append(member_name).commit());
	};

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
	TemplateParameterVector template_param_nodes;

	auto param_list_result = parse_template_parameter_list(template_param_nodes);
	if (param_list_result.is_error()) {
		return param_list_result;
	}

	// Shared tail helper: after all leading/trailing specifiers and the optional
	// member-initializer-list have been consumed, skip any trailing `requires`
	// clause and then the function body (`try{...}`, `{...}`, `= default;`,
	// `= delete;`, or a bare `;`).
	auto skipMemberTemplateFunctionTail = [&]() {
		if (peek() == "requires"_tok) {
			skip_trailing_requires_clause();
		}
		if (peek() == "try"_tok) {
			skip_function_body();
		} else if (peek() == "{"_tok) {
			skip_balanced_braces();
		} else if (peek() == "="_tok) {
			advance();
			if (peek() == "default"_tok || peek() == "delete"_tok) {
				advance();
			} else if (!peek().is_eof() && peek() != ";"_tok) {
				advance(); // skip '0' in pure-virtual = 0
			}
			consume(";"_tok);
		} else if (peek() == ";"_tok) {
			advance();
		}
	};
	auto skipStaticMemberTemplateFunctionTail =
		[&](FunctionDeclarationNode& member_func_ref) -> ParseResult {
		if (peek() == "requires"_tok) {
			skip_trailing_requires_clause();
		}
		if (peek() == "try"_tok || peek() == "{"_tok) {
			SaveHandle body_start = save_token_position();
			member_func_ref.set_template_body_position(body_start);
			if (peek() == "try"_tok) {
				skip_function_body();
			} else {
				skip_balanced_braces();
			}
			return ParseResult::success();
		}
		if (peek() == "="_tok) {
			advance();
			if (peek() != "default"_tok && peek() != "delete"_tok) {
				return ParseResult::error("Expected default or delete after '=' in static member function declaration", current_token_);
			}
			advance();
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after static member function declaration", current_token_);
			}
			return ParseResult::success();
		}
		if (peek() == ";"_tok) {
			advance();
			return ParseResult::success();
		}
		return ParseResult::error("Expected static member function body, requires-clause, '= default', '= delete', or ';'", current_token_);
	};

	// Parse the declaration while deferring the body until the specialization is complete.
	auto parseMemberTemplateDestructor = [&](StructDeclarationNode& owner, std::string_view simple_name, AccessSpecifier member_access,
		FlashCpp::MemberLeadingSpecifiers leading_specs) -> ParseResult {
		advance(); // consume '~'
		const Token name = advance();
		if (!name.kind().is_identifier() || name.value() != simple_name) {
			return ParseResult::error("Expected struct name after '~' in destructor", name);
		}
		if (!consume("("_tok) || !consume(")"_tok)) {
			return ParseResult::error("Expected empty parameter list after destructor name", peek_info());
		}
		FlashCpp::MemberQualifiers qualifiers;
		FlashCpp::FunctionSpecifiers specs;
		auto result = parse_function_trailing_specifiers(qualifiers, specs);
		if (result.is_error()) {
			return result;
		}
		if (specs.has_trailing_requires_clause) {
			// Prospective destructor selection needs the associated constraints.
			skipMemberTemplateFunctionTail();
			return ParseResult::success();
		}
		if (specs.is_deleted()) {
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after deleted destructor", peek_info());
			}
			owner.markDestructorDeleted();
			return ParseResult::success();
		}
		auto [node, destructor] = emplace_node_ref<DestructorDeclarationNode>(owner.name(), name.handle());
		destructor.set_is_constexpr(leading_specs & FlashCpp::MLS_Constexpr);
		destructor.set_is_inline(leading_specs & FlashCpp::MLS_Inline);
		applyParsedDestructorNoexcept(destructor, specs);
		if (specs.is_defaulted()) {
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after defaulted destructor", peek_info());
			}
			destructor.set_was_defaulted_on_first_declaration(true);
			destructor.set_is_inline(true);
			destructor.set_definition(emplace_node<BlockNode>());
		} else if (peek() == "{"_tok || peek() == "try"_tok) {
			destructor.set_is_inline(true);
			destructor.set_template_body_position(save_token_position());
			skip_function_body();
		} else if (!consume(";"_tok)) {
			return ParseResult::error("Expected destructor body or ';'", peek_info());
		}
		owner.add_destructor(node, member_access, (leading_specs & FlashCpp::MLS_Virtual) || specs.is_override || specs.is_final || specs.is_pure_virtual());
		return ParseResult::success();
	};

	// Expect '>' to close template parameter list
	if (peek() != ">"_tok) {
		return ParseResult::error("Expected '>' after template parameter list", current_token_);
	}
	advance(); // consume '>'

	// Temporarily add template parameters to type system using RAII scope guard
	FlashCpp::TemplateParameterScope template_scope;
	TemplateParameterMetadata template_param_metadata = registerTemplateParametersInScope(template_param_nodes, template_scope);
	TemplateParamNameViewVector template_param_names;
	template_param_names.reserve(template_param_metadata.names.size());
	for (StringHandle param_name : template_param_metadata.names) {
		template_param_names.push_back(StringTable::getStringView(param_name));
	}
	auto pushMemberStructTemplateParameters = [&]() {
		for (size_t i = 0; i < template_param_metadata.names.size(); ++i) {
			pushCurrentTemplateParameter(
				template_param_metadata.names[i],
				template_param_metadata.kinds[i],
				template_param_metadata.non_type_categories[i]);
		}
	};

	// Skip requires clause if present (for partial specializations with constraints)
	// e.g., template<typename T> requires Constraint<T> struct Name<T> { ... };
	std::optional<ASTNode> requires_clause;
	if (peek() == "requires"_tok) {
		Token requires_token = peek_info();
		advance(); // consume 'requires'

		// Parse the constraint expression
		auto constraint_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (constraint_result.is_error()) {
			return constraint_result;
		}

		// Create RequiresClauseNode (but we just skip it for member struct templates)
		requires_clause = emplace_node<RequiresClauseNode>(
			*constraint_result.node(),
			requires_token);
	}

	// Expect 'struct' or 'class' or 'union' keyword
	if (!peek().is_keyword() ||
		(peek() != "struct"_tok && peek() != "class"_tok && peek() != "union"_tok)) {
		return ParseResult::error("Expected 'struct' or 'class' or 'union' after template parameter list", current_token_);
	}

	bool is_class = (peek() == "class"_tok);
	bool is_union = (peek() == "union"_tok);
	[[maybe_unused]] Token struct_keyword_token = peek_info();
	advance(); // consume 'struct' or 'class' or 'union'

	// Skip C++11 attributes between struct/class and name (e.g., [[__deprecated__]])
	skip_cpp_attributes();

	// Parse the struct name
	if (!peek().is_identifier()) {
		return ParseResult::error("Expected struct/class name after 'struct'/'class' keyword", current_token_);
	}
	Token struct_name_token = peek_info();
	std::string_view struct_name = struct_name_token.value();
	advance(); // consume struct name

	// Check if this is a forward declaration (template<...> struct Name;)
	if (peek() == ";"_tok) {
		advance(); // consume ';'
		// For forward declarations, we just register the template without a body
		// Create a minimal struct node
		auto qualified_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(struct_node.name()).append("::"sv).append(struct_name));

		auto forward_struct_node = emplace_node<StructDeclarationNode>(
			qualified_name,
			is_class,
			is_union);
		StructDeclarationNode& forward_struct_ref =
			forward_struct_node.as<StructDeclarationNode>();
		forward_struct_ref.set_is_forward_declaration(true);
		(void)tryPublishMemberPrimaryClassTemplate(
			struct_node,
			forward_struct_ref,
			struct_name_token.handle(),
			active_template_decl_id_);

		// Create template struct node for the forward declaration
		auto template_struct_node = emplace_node<TemplateClassDeclarationNode>(
			template_param_nodes,
			std::move(template_param_names),
			forward_struct_node);
		if (forward_struct_ref.has_template_decl_id()) {
			template_struct_node.as<TemplateClassDeclarationNode>().set_template_decl_id(
				forward_struct_ref.template_decl_id());
			requireFrontendContext().templateDecls().attachPrimaryClassTemplatePattern(
				forward_struct_ref.template_decl_id(),
				template_struct_node);
		}

		// Register under the legacy owner-prefix key and the simple member
		// name. Qualified owner-chain spellings resolve through published
		// EntityId identity, not registry aliases. The namespace-qualified
		// alias keeps the enclosing namespace when the owner-relative key
		// would be shared by another namespace's same-named owner template.
		gTemplateRegistry.registerTemplate(qualified_name, template_struct_node);
		gTemplateRegistry.registerTemplate(struct_name_token.handle(), template_struct_node);
		const StringHandle namespace_qualified_name = namespaceQualifiedMemberKey(struct_node, struct_name);
		if (namespace_qualified_name.isValid() && namespace_qualified_name != qualified_name) {
			gTemplateRegistry.registerTemplate(namespace_qualified_name, template_struct_node);
		}

		FLASH_LOG_FORMAT(Parser, Info, "Registered member struct template forward declaration: {}",
						 StringTable::getStringView(qualified_name));

		return saved_position.success();
	}

	// Check if this is a partial specialization by looking for '<' after the struct name
	// e.g., template<typename T, typename... Rest> struct List<T, Rest...> : List<Rest...> { };
	bool is_partial_specialization = false;
	if (peek() == "<"_tok) {
		is_partial_specialization = true;
	}

	// Handle partial specialization of member struct template
	if (is_partial_specialization) {
		// Save current template param names and set up the new ones for pattern parsing
		// This allows template parameter references like _Sz in the pattern <_Sz, _List<_Uint, _UInts...>, true>
		FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
		pushMemberStructTemplateParameters();

		// Parse the specialization pattern: <T, Rest...>, etc.
		std::vector<ASTNode> pattern_arg_syntax_nodes;
		auto class_template_opt = gTemplateRegistry.lookupTemplate(struct_name);
		if (!class_template_opt.has_value() ||
			!class_template_opt->is<TemplateClassDeclarationNode>()) {
			return ParseResult::error(
				"Member partial specialization requires a declared primary class template",
				struct_name_token);
		}
		std::optional<TemplateArgumentVector> pattern_args_opt;
		{
			ScopedPartialPatternAliasIdentity pattern_alias_scope;
			pattern_args_opt = parse_explicit_template_arguments(
				class_template_opt->as<TemplateClassDeclarationNode>().template_parameters(),
				&pattern_arg_syntax_nodes);
		}

		if (!pattern_args_opt.has_value()) {
			return ParseResult::error("Expected template argument pattern in partial specialization", current_token_);
		}

		TemplateArgumentVector pattern_args = *pattern_args_opt;
		expandPartialPatternAliasArgumentsWithCanonicalIdentity(requireFrontendContext(), pattern_args, pattern_arg_syntax_nodes,
			[this](TemplateArgumentVector& arguments, std::vector<ASTNode>& syntax) {
				return expandPartialPatternAliasArguments(*this, arguments, syntax);
			});
		const auto& primary_template_params =
			class_template_opt->as<TemplateClassDeclarationNode>().template_parameters();
		auto is_bare_echo_of_partial_parameters =
			[&template_param_nodes](std::span<const TemplateTypeArg> args) -> bool {
				if (args.size() != template_param_nodes.size()) {
					return false;
				}
				for (size_t i = 0; i < args.size(); ++i) {
					const TemplateParameterNode& param = template_param_nodes[i];
					const TemplateTypeArg& arg = args[i];
					if (arg.dependent_name != param.nameHandle() ||
						arg.is_pack != param.is_variadic()) {
						return false;
					}
					if (arg.pointer_depth != 0 ||
						arg.is_array ||
						arg.member_pointer_kind != MemberPointerKind::None ||
						arg.ref_qualifier != ReferenceQualifier::None ||
						arg.cv_qualifier != CVQualifier::None ||
						arg.hasFunctionSignature()) {
						return false;
					}
					switch (param.kind()) {
					case TemplateParameterKind::NonType:
						if (!arg.is_value || !arg.is_dependent) {
							return false;
						}
						break;
					case TemplateParameterKind::Template:
						if (!arg.is_template_template_arg &&
							(!arg.is_dependent || arg.category() != TypeCategory::Template)) {
							return false;
						}
						break;
					case TemplateParameterKind::Type:
						if (arg.is_value ||
							arg.is_template_template_arg ||
							!arg.is_dependent) {
							return false;
						}
						break;
					}
				}
				return true;
			};
		auto has_constrained_template_parameter =
			[&template_param_nodes]() -> bool {
				for (const TemplateParameterNode& param : template_param_nodes) {
					if (param.has_concept_constraint()) {
						return true;
					}
				}
				return false;
			};
		// C++20 [temp.class.spec] forbids a partial specialization whose
		// argument list is identical to the primary's implicit argument list.
		// A bare echo of the *partial's* parameters is that identity only when
		// the partial has the same arity as the primary. Pack-peeling forms
		// such as libstdc++ `_List<_Tp, _Up...>` for `template<typename...>
		// struct _List` list the partial parameters but are more specialized
		// (they require at least one argument) and must be accepted.
		// [temp.class.spec.mfunc] still allows a same-arity echo when a
		// requires-clause or constrained template parameter makes it more
		// specialized (MSVC STL `transform_view::_Category_base`).
		if (!requires_clause.has_value() &&
			pattern_args.size() == primary_template_params.size() &&
			is_bare_echo_of_partial_parameters(std::span<const TemplateTypeArg>(pattern_args.data(), pattern_args.size())) &&
			!has_constrained_template_parameter()) {
			context_.diagnostics().report(
				DiagnosticId::PartialSpecializationParameterListInvalid,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Partial specialization argument list cannot match the primary template parameter list",
				{});
			return ParseResult::error("Partial specialization argument list cannot match the primary template parameter list", current_token_);
		}

		// Generate a unique name for the pattern template.
		// Argument modifiers alone cannot distinguish List<T*, int> from
		// List<T*, char>, so a per-declaration ordinal keeps the synthesized
		// spelling unique for the registry and the name-keyed fallback. Pattern
		// identity is the canonical environment published below. The '$'
		// separator cannot appear in standard C++ identifiers, avoiding
		// collisions with user-defined names that might contain "_pattern".
		StringBuilder pattern_name;
		pattern_name.append(struct_name).append("$pattern"sv);
		for (const auto& arg : pattern_args) {
			// Add modifiers to make pattern unique
			pattern_name.append("_"sv);

			// Handle non-type value parameters (e.g., true, false, 42)
			if (arg.is_value) {
				pattern_name.append("V"sv).append(arg.value);
				continue;
			}

			// Add pointer markers
			for (size_t i = 0; i < arg.pointer_depth; ++i) {
				pattern_name.append("P"sv);
			}
			// Add array marker
			if (arg.is_array) {
				pattern_name.append("A"sv);
				if (arg.array_size().has_value()) {
					pattern_name.append("["sv).append(static_cast<int64_t>(*arg.array_size())).append("]"sv);
				}
			}
			if (arg.member_pointer_kind == MemberPointerKind::Object) {
				pattern_name.append("MPO"sv);
			} else if (arg.member_pointer_kind == MemberPointerKind::Function) {
				pattern_name.append("MPF"sv);
			}
			// Add reference markers
			if (arg.is_rvalue_reference()) {
				pattern_name.append("RR"sv);
			} else if (arg.is_reference()) {
				pattern_name.append("R"sv);
			}
			// Add const/volatile markers
			if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Const)) != 0) {
				pattern_name.append("C"sv);
			}
			if ((static_cast<uint8_t>(arg.cv_qualifier) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0) {
				pattern_name.append("V"sv);
			}
		}

		// When there's a requires clause, add a unique counter suffix to disambiguate
		// multiple partial specializations with the same pattern but different constraints.
		// e.g., __cat<_Iter> with requires A<_Iter> vs __cat<_Iter> with requires B<_Iter>
		if (requires_clause.has_value()) {
			pattern_name.append("_C"sv).append(static_cast<int64_t>(gTemplateRegistry.constrained_pattern_counter.fetch_add(1)));
		}
		pattern_name.append("_I"sv).append(static_cast<int64_t>(gTemplateRegistry.nextPatternIdentityOrdinal()));

		// Qualify with parent struct name
		std::string_view pattern_name_str = pattern_name.commit();
		auto qualified_pattern_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(struct_node.name()).append("::"sv).append(pattern_name_str));

		// Register this as a pattern struct name with its base template name for non-string-based lookup
		auto qualified_base_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(struct_node.name()).append("::"sv).append(struct_name));
		gTemplateRegistry.registerPatternStructName(qualified_pattern_name, qualified_base_name);

		// Create a struct node for this partial specialization
		auto [member_struct_node, member_struct_ref] = emplace_node_ref<StructDeclarationNode>(
			qualified_pattern_name,
			is_class,
			is_union);
		TypeInfo& member_pattern_type_info = add_struct_type(qualified_pattern_name, gSymbolTable.get_current_namespace_handle());
		StructTypeInfo* member_pattern_struct_info = member_pattern_type_info.getStructInfo();
		if (member_pattern_struct_info == nullptr) {
			member_pattern_struct_info = &member_pattern_type_info.createStructInfo(qualified_pattern_name, member_struct_ref.default_access(),
				is_union, gSymbolTable.get_current_namespace_handle());
		}
		member_pattern_struct_info->declaration_node = &member_struct_ref;
		member_pattern_struct_info->classifyParticipation(StructEntityParticipation::TemplatePattern);
		FlashCpp::ScopedStateCopy member_struct_context_guard(
			struct_parsing_context_stack_);
		StructParsingContext partial_member_struct_context{
			pattern_name_str,
			&member_struct_ref,
			nullptr,
			gSymbolTable.get_current_namespace_handle(),
			{}};
		partial_member_struct_context.injected_class_pattern_node =
			&member_struct_ref;
		partial_member_struct_context.injected_class_lookup_declaration =
			&class_template_opt->as<TemplateClassDeclarationNode>().class_decl_node();
		struct_parsing_context_stack_.push_back(partial_member_struct_context);

		// Publish the canonical partial environment before the base/body parse so
		// member type identities inside the pattern anchor to this pattern rather
		// than the primary or the enclosing class template.
		std::optional<TemplateDeclId> partial_environment;
		FlashCpp::ScopedState partial_environment_guard(active_template_decl_id_);
		const TemplateClassDeclarationNode& partial_primary = class_template_opt->as<TemplateClassDeclarationNode>();
		const std::span<const TemplateParameterNode> pattern_template_params(template_param_nodes.data(), template_param_nodes.size());
		const std::span<const TemplateTypeArg> pattern_arguments(pattern_args.data(), pattern_args.size());
		const std::optional<StringHandle> declaration_identity = partialPatternDeclarationIdentity(
			pattern_template_params, pattern_arguments, requires_clause.has_value() ? &*requires_clause : nullptr,
			partial_primary.template_decl_id());
		if (declaration_identity.has_value() && partial_primary.has_template_decl_id()) {
			FrontendContext& front_end = requireFrontendContext();
			const TemplateDeclId partial_primary_decl = partial_primary.template_decl_id();
			const auto legacy_pattern_import = [&front_end, partial_primary_decl](std::span<const TemplateParameterNode> params,
				std::span<const TemplateTypeArg> args, std::span<const ASTNode> arg_syntax) {
				return tryImportCanonicalPartialClassPattern(front_end, partial_primary_decl, params, args, arg_syntax,
					kCanonicalPartialPatternComplete);
			};
			const std::optional<TypeId> pattern = tryImportExtendedCanonicalPartialClassPattern(front_end, partial_primary_decl,
				pattern_template_params, pattern_arguments, pattern_arg_syntax_nodes,
				kCanonicalPartialPatternExtendedComplete, legacy_pattern_import);
			if (pattern.has_value()) {
				const TemplateDeclId environment = front_end.templateDecls().publishClassPartialEnvironment(
					partial_primary.template_decl_id(), *pattern, *declaration_identity);
				member_struct_ref.set_partial_specialization_environment(environment);
				active_template_decl_id_ = environment;
				partial_environment = environment;
				gTemplateRegistry.registerPartialPatternTypeInfo(environment, member_pattern_type_info);
			}
		}

		// Parse base class list if present (e.g., : List<Rest...>)
		if (peek() == ":"_tok) {
			advance();  // consume ':'
			auto base_result = parse_member_struct_template_base_class_list(member_struct_ref, is_class);
			if (base_result.is_error()) {
				return base_result;
			}
		}

		// Expect '{' to start struct body
		if (peek() != "{"_tok) {
			return ParseResult::error("Expected '{' to start struct body", current_token_);
		}
		advance(); // consume '{'

		// Parse struct body with simple member parsing
		AccessSpecifier current_access = is_class ? AccessSpecifier::Private : AccessSpecifier::Public;

		// Set template context flags so static_assert deferral works correctly
		FlashCpp::ScopedState guard_tpn_partial(currentTemplateParamState());
		pushMemberStructTemplateParameters();
		if (partial_environment.has_value()) {
			bindCurrentUnpublishedTemplateParameters(*partial_environment);
		}
		FlashCpp::TemplateDepthGuard guard_ptb_partial(parsing_template_depth_);

		while (!peek().is_eof() && peek() != "}"_tok) {
			// Skip empty declarations (bare ';' tokens) - valid in C++
			if (peek() == ";"_tok) {
				advance();
				continue;
			}

			if (peek() == "template"_tok) {
				auto template_result = parse_member_template_or_function(member_struct_ref, current_access);
				if (template_result.is_error()) {
					return template_result;
				}
				continue;
			}

			// Check for access specifiers
			if (peek().is_keyword()) {
				std::string_view keyword = peek_info().value();
				if (keyword == "public" || keyword == "private" || keyword == "protected") {
					advance(); // consume access specifier
					if (!consume(":"_tok)) {
						return ParseResult::error("Expected ':' after access specifier", current_token_);
					}
					if (keyword == "public")
						current_access = AccessSpecifier::Public;
					else if (keyword == "private")
						current_access = AccessSpecifier::Private;
					else if (keyword == "protected")
						current_access = AccessSpecifier::Protected;
					continue;
				}
				// Handle static_assert inside member struct template body
				if (keyword == "static_assert") {
					auto static_assert_result = parse_static_assert();
					if (static_assert_result.is_error()) {
						return static_assert_result;
					}
					continue;
				}
				// Handle nested struct/class/union declarations inside a partial
				// specialization body. The nested body must be retained so the selected
				// instantiation can publish it and register its member functions.
				if (keyword == "struct" || keyword == "class" || keyword == "union") {
					SaveHandle nested_saved_pos = save_token_position();
					advance(); // consume the class-key
					skip_cpp_attributes();
					bool is_nested_declaration = false;
					if (peek().is_identifier()) {
						advance(); // consume the nested class name
						is_nested_declaration = peek() == "{"_tok ||
							peek() == ";"_tok || peek() == ":"_tok;
					}
					if (is_nested_declaration) {
						restore_token_position(nested_saved_pos);
						auto saved_delayed_bodies = std::move(delayed_function_bodies_);
						delayed_function_bodies_.clear();
						auto nested_result = parse_struct_declaration();
						delayed_function_bodies_ = std::move(saved_delayed_bodies);
						if (nested_result.is_error()) {
							return nested_result;
						}
						if (auto nested_node = nested_result.node()) {
							auto& nested_struct = nested_node->as<StructDeclarationNode>();
							nested_struct.set_enclosing_class(&member_struct_ref);
							member_struct_ref.add_nested_class(*nested_node);
						}
						continue;
					}
					restore_token_position(nested_saved_pos);
				}
				// Handle member type alias (using) declarations
				if (keyword == "using") {
					auto alias_result = parse_member_type_alias("using", &member_struct_ref, current_access);
					if (alias_result.is_error()) {
						return alias_result;
					}
					continue;
				}
				// Handle static members (including static constexpr with initializers)
				if (keyword == "static") {
					advance(); // consume 'static'

					// Check if it's const or constexpr
					CVQualifier cv_qual = CVQualifier::None;
					[[maybe_unused]] bool is_constexpr = false;
					while (peek().is_keyword()) {
						auto kw = peek();
						if (kw == "const"_tok) {
							cv_qual |= CVQualifier::Const;
							advance();
						} else if (kw == "constexpr"_tok) {
							is_constexpr = true;
							cv_qual |= CVQualifier::Const; // constexpr implies const
							advance();
						} else if (kw == "inline"_tok) {
							advance();
						} else {
							break;
						}
					}

					// Parse type and name
					auto type_and_name_result = parse_type_and_name(CVQualifier::None);
					if (type_and_name_result.is_error()) {
						return type_and_name_result;
					}

					// Check for initialization (e.g., = sizeof(T))
					std::optional<ASTNode> init_expr_opt;
					std::optional<SaveHandle> initializer_position;
					TemplateDefinitionLookupContext static_member_definition_lookup_context;
					const TemplateDefinitionLookupContext* initializer_definition_lookup_context =
						current_template_definition_lookup_context_;
					if ((initializer_definition_lookup_context == nullptr ||
						 !initializer_definition_lookup_context->is_valid()) &&
						type_and_name_result.node().has_value()) {
						const DeclarationNode& decl = type_and_name_result.node()->as<DeclarationNode>();
						static_member_definition_lookup_context =
							buildDefinitionLookupContextFromToken(
								decl.identifier_token(),
								qualified_pattern_name);
						if (static_member_definition_lookup_context.is_valid()) {
							initializer_definition_lookup_context =
								&static_member_definition_lookup_context;
						}
					}
					if (peek() == "="_tok) {
						initializer_position = save_token_position();
						advance(); // consume '='

						// Parse the initializer expression
						ScopedDefinitionLookupContext ctx_scope(
							current_template_definition_lookup_context_,
							initializer_definition_lookup_context);
						auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
						if (init_result.is_error()) {
							return init_result;
						}
						if (init_result.node().has_value()) {
							init_expr_opt = *init_result.node();
						}
					}

					// Check if this is a static member function (has '(')
					if (peek() == "("_tok) {
						FunctionDeclarationNode* parsed_func_decl = nullptr;
						DeclarationNode* parsed_decl_node = nullptr;
						auto parsed_member_result = parse_member_function_declarator_result(
							type_and_name_result,
							parsed_func_decl,
							parsed_decl_node);
						if (parsed_member_result.is_error()) {
							return parsed_member_result;
						}

						DeclarationNode& decl_node = *parsed_decl_node;
						FunctionDeclarationNode& func_decl = *parsed_func_decl;
						auto [member_func_node, member_func_ref] =
							emplace_node_ref<FunctionDeclarationNode>(decl_node, qualified_pattern_name);
						for (const auto& param : func_decl.parameter_nodes()) {
							member_func_ref.add_parameter_node(param);
						}
						member_func_ref.set_is_variadic(func_decl.is_variadic());
						member_func_ref.set_is_static(true);
						if (is_constexpr) {
							member_func_ref.set_is_constexpr(true);
						}

						FlashCpp::MemberQualifiers member_quals;
						FlashCpp::FunctionSpecifiers func_specs;
						auto specs_result = parse_function_trailing_specifiers(
							member_quals,
							func_specs,
							member_func_ref.parameter_nodes());
						if (specs_result.is_error()) {
							return specs_result;
						}
						auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
						if (trailing_return_result.is_error()) {
							return trailing_return_result;
						}
						applyParsedNoexcept(member_func_ref, func_specs);
						ParseResult tail_result =
							skipStaticMemberTemplateFunctionTail(member_func_ref);
						if (tail_result.is_error()) {
							return tail_result;
						}
						member_struct_ref.add_member_function(
							member_func_node,
							current_access,
							func_specs.is_virtual,
							func_specs.is_pure_virtual(),
							func_specs.is_override,
							func_specs.is_final,
							member_quals.cv_qualifier);
						continue;
					}

					// Expect semicolon (for static data member)
					if (!consume(";"_tok)) {
						return ParseResult::error("Expected ';' after static member declaration", current_token_);
					}

					// Store the static member in the struct (as a pattern for instantiation)
					if (type_and_name_result.node().has_value()) {
						const DeclarationNode& decl = type_and_name_result.node()->as<DeclarationNode>();
						const TypeSpecifierNode& type_spec = decl.type_specifier_node();

						// Calculate size and alignment for the static member, preserving array shape.
						auto [static_member_size, static_member_alignment] =
							calculateResolvedMemberSizeAndAlignment(type_spec, type_spec.type_index());
						bool is_array = decl.is_array() || type_spec.is_array();
						std::vector<size_t> array_dimensions;
						if (decl.is_array()) {
							for (const auto& dim_expr : decl.array_dimensions()) {
								ConstExpr::EvaluationContext ctx(gSymbolTable, *this);
								auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);
								if (eval_result.success() && eval_result.as_int() > 0) {
									size_t dim_size = static_cast<size_t>(eval_result.as_int());
									array_dimensions.push_back(dim_size);
									static_member_size *= dim_size;
								}
							}
						} else if (type_spec.is_array()) {
							for (size_t dim_size : type_spec.array_dimensions()) {
								if (dim_size == 0) {
									continue;
								}
								array_dimensions.push_back(dim_size);
								static_member_size *= dim_size;
							}
						}
						ReferenceQualifier ref_qual = type_spec.reference_qualifier();
						int ptr_depth = static_cast<int>(type_spec.runtime_pointer_depth());

						// Add to struct's static members
						StringHandle static_member_name_handle = decl.identifier_token().handle();
						member_struct_ref.addStaticMember(
							static_member_name_handle,
							type_spec.type_index(),
							static_member_size,
							static_member_alignment,
							current_access,
							init_expr_opt,
							cv_qual,
							ref_qual,
							ptr_depth,
							is_array,
							array_dimensions,
							/* declaration */ *type_and_name_result.node(),
							initializer_position,
							initializer_definition_lookup_context != nullptr
								? *initializer_definition_lookup_context
								: TemplateDefinitionLookupContext{},
							is_constexpr);
					}
					continue;
				}
			}
			// This ensures specifiers like constexpr, inline, static aren't lost for non-constructor members
			SaveHandle member_saved_pos = save_token_position();

			ExprId member_explicit_condition{};
			const auto member_specs = parse_member_leading_specifiers(&member_explicit_condition);
			const bool is_member_explicit = member_specs & FlashCpp::MLS_Explicit;

			// Check for constructor (identifier matching struct name followed by '(')
			// For member struct templates, struct_name is the simple name (e.g., "_Int")
			if (!peek().is_eof() && peek().is_identifier() &&
				peek_info().value() == struct_name) {
				// Save position after specifiers for constructor lookahead
				SaveHandle ctor_lookahead_pos = save_token_position();
				// Look ahead to see if this is a constructor (next token is '(')
				advance(); // consume struct name

				if (peek() == "("_tok) {
					discard_saved_token(ctor_lookahead_pos);
					discard_saved_token(member_saved_pos);
					StringHandle constructor_name =
						StringTable::getOrInternStringHandle(struct_name);
					auto [constructor_node, constructor_ref] =
						emplace_node_ref<ConstructorDeclarationNode>(
							qualified_pattern_name,
							constructor_name);
					FlashCpp::ParsedParameterList constructor_params;
					auto params_result = parse_parameter_list(constructor_params);
					if (params_result.is_error()) {
						return params_result;
					}
					for (const ASTNode& parameter : constructor_params.parameters) {
						constructor_ref.add_parameter_node(parameter);
					}
					constructor_ref.set_is_variadic(constructor_params.is_variadic);

					FlashCpp::MemberQualifiers constructor_quals;
					FlashCpp::FunctionSpecifiers constructor_specs;
					auto specs_result = parse_function_trailing_specifiers(
						constructor_quals,
						constructor_specs,
						constructor_ref.parameter_nodes());
					if (specs_result.is_error()) {
						return specs_result;
					}
					constructor_ref.set_explicit(is_member_explicit);
					constructor_ref.set_explicit_condition(member_explicit_condition);
					constructor_ref.set_constexpr(member_specs & FlashCpp::MLS_Constexpr);
					applyParsedNoexcept(constructor_ref, constructor_specs);
					if (constructor_specs.is_deleted()) {
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= delete'", peek_info());
						}
						CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
						const TypeId owner_type_id = canonicalOwnerTypeIdForStruct(canonical_types, *member_pattern_struct_info);
						DeletedConstructorFlags deleted_kind = classifyDeletedSpecialConstructor(
							canonical_types, constructor_ref.parameter_nodes(), owner_type_id);
						if (deleted_kind == DeletedConstructorFlags::None && !constructor_ref.parameter_nodes().empty() &&
							constructor_ref.parameter_nodes()[0].is<DeclarationNode>()) {
							// Member partial patterns have no published canonical parameter shape yet.
							// Keep the old lookup spelling as an explicitly local fallback so the
							// compact mask still suppresses implicit special members for patterns.
							const TypeSpecifierNode& type_spec = constructor_ref.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
							const std::string_view spelling = type_spec.token().value();
							if (computeMinRequiredArgs(constructor_ref.parameter_nodes()) <= 1 &&
								type_spec.pointer_depth() == 0 && !type_spec.is_array() &&
								(spelling == struct_name || spelling == qualified_pattern_name)) {
								deleted_kind = type_spec.is_rvalue_reference() ? DeletedConstructorFlags::Move
									: type_spec.is_lvalue_reference() ? DeletedConstructorFlags::Copy : DeletedConstructorFlags::None;
							}
						}
						if (deleted_kind == DeletedConstructorFlags::Copy) {
							member_struct_ref.mark_deleted_copy_constructor();
						} else if (deleted_kind == DeletedConstructorFlags::Move) {
							member_struct_ref.mark_deleted_move_constructor();
						} else if (deleted_kind == DeletedConstructorFlags::Default) {
							member_struct_ref.mark_deleted_default_constructor();
						}
						member_pattern_struct_info->markConstructorDeleted(deleted_kind);
						member_pattern_struct_info->deleted_constructors.push_back({&constructor_ref, current_access, deleted_kind});
						FLASH_LOG(Templates, Trace, "Marked deleted constructor in member partial specialization: ",
							qualified_pattern_name, " kind=", static_cast<int>(deleted_kind));
						continue;
					}
					if (constructor_specs.is_defaulted()) {
						if (!consume(";"_tok)) {
							return ParseResult::error("Expected ';' after '= default'", peek_info());
						}
						constructor_ref.set_is_implicit(true);
						constructor_ref.set_is_explicitly_defaulted(true);
						constructor_ref.set_was_defaulted_on_first_declaration(true);
						constructor_ref.set_is_inline(true);
						auto [block_node, block_ref] = create_node_ref(BlockNode());
						(void)block_ref;
						constructor_ref.set_definition(block_node);
						member_struct_ref.add_constructor(constructor_node, current_access);
						continue;
					}

					if (peek() == ":"_tok) {
						constructor_ref.set_template_initializer_list_position(save_token_position());
						skip_constructor_member_initializer_list();
					}
					if (peek() == "{"_tok || peek() == "try"_tok) {
						constructor_ref.set_is_inline(true);
						constructor_ref.set_template_body_position(save_token_position());
						skip_function_body();
					} else if (!consume(";"_tok)) {
						return ParseResult::error(
							"Expected constructor body or ';'",
							peek_info());
					}
					member_struct_ref.add_constructor(constructor_node, current_access);
					continue;
				} else {
					// Not a constructor, restore position to BEFORE specifiers so they get re-parsed
					discard_saved_token(ctor_lookahead_pos);
					restore_token_position(member_saved_pos);
				}
			} else if (!peek().is_eof() && peek() == "~"_tok) {
				discard_saved_token(member_saved_pos);
				if (auto result = parseMemberTemplateDestructor(member_struct_ref, struct_name, current_access, member_specs); result.is_error()) {
					return result;
				}
				continue;
			} else {
				// Not starting with struct name - restore position to BEFORE specifiers
				// so parse_type_and_name() can properly handle the specifiers
				restore_token_position(member_saved_pos);
			}

			// Parse member declaration (data member or function)
			auto member_result = parse_type_and_name(CVQualifier::None);
			if (member_result.is_error()) {
				return member_result;
			}

			if (!member_result.node().has_value()) {
				return ParseResult::error("Expected member declaration", peek_info());
			}

			// Check if this is a member function (either still needing parameter parsing or
			// already fully parsed by parse_declarator) or data member.
			if (member_result.node()->is<FunctionDeclarationNode>() || peek() == "("_tok) {
				// Member function
				FunctionDeclarationNode* parsed_func_decl = nullptr;
				DeclarationNode* parsed_decl_node = nullptr;
				auto parsed_member_result = parse_member_function_declarator_result(member_result, parsed_func_decl, parsed_decl_node);
				if (parsed_member_result.is_error()) {
					return parsed_member_result;
				}

				DeclarationNode& decl_node = *parsed_decl_node;
				FunctionDeclarationNode& func_decl = *parsed_func_decl;

				// Create member function node
				auto [member_func_node, member_func_ref] =
					emplace_node_ref<FunctionDeclarationNode>(decl_node, qualified_pattern_name);

				// Copy parameters
				for (const auto& param : func_decl.parameter_nodes()) {
					member_func_ref.add_parameter_node(param);
				}

				// Parse trailing specifiers
				FlashCpp::MemberQualifiers member_quals;
				FlashCpp::FunctionSpecifiers func_specs;
				auto specs_result = parse_function_trailing_specifiers(member_quals, func_specs, member_func_ref.parameter_nodes());
				if (specs_result.is_error()) {
					return specs_result;
				}

				auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
				if (trailing_return_result.is_error()) {
					return trailing_return_result;
				}
				if (auto signature_result = validateMemberOperatorSignature(member_func_ref);
					signature_result.is_error()) {
					return signature_result;
				}

				// Propagate cv-qualifiers and noexcept to the function declaration node immediately.
				member_func_ref.set_is_const_member_function(member_quals.is_const());
				member_func_ref.set_is_volatile_member_function(member_quals.is_volatile());
				member_func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);
				applyParsedNoexcept(member_func_ref, func_specs);

				// Handle function body or semicolon
				if (peek() == "{"_tok) {
					// Save position for re-parsing during instantiation
					SaveHandle body_start = save_token_position();
					member_func_ref.set_template_body_position(body_start);

					// Skip over the body
					skip_balanced_braces();
				} else if (peek() == ";"_tok) {
					advance(); // consume ';'
				}

				// Add member function to struct
				member_struct_ref.add_member_function(member_func_node, current_access,
													  func_specs.is_virtual, func_specs.is_pure_virtual(),
													  func_specs.is_override, func_specs.is_final,
													  member_quals.cv_qualifier);
			} else if (peek() == ":"_tok) {
				// Bitfield data member
				std::optional<size_t> bitfield_width;
				std::optional<ASTNode> bitfield_width_expr;
				if (auto width_result = parse_bitfield_width(bitfield_width, &bitfield_width_expr); width_result.is_error()) {
					return width_result;
				}

				std::optional<ASTNode> init;
				if (peek() == "="_tok) {
					advance(); // consume '='
					auto init_result = parse_expression(2, ExpressionContext::Normal);
					if (init_result.is_error()) {
						return init_result;
					}
					init = init_result.node();
				}

				if (!consume(";"_tok)) {
					return ParseResult::error("Expected ';' after bitfield member", current_token_);
				}
				member_struct_ref.add_member(*member_result.node(), current_access, init, bitfield_width, bitfield_width_expr);
			} else if (peek() == ";"_tok) {
				// Simple data member
				advance(); // consume ';'
				member_struct_ref.add_member(*member_result.node(), current_access, std::nullopt);
			} else if (peek() == "="_tok) {
				// Data member with initializer
				advance(); // consume '='
				// Parse initializer expression
				auto init_result = parse_expression(2, ExpressionContext::Normal);
				if (init_result.is_error()) {
					return init_result;
				}
				if (!consume(";"_tok)) {
					return ParseResult::error("Expected ';' after member initializer", current_token_);
				}
			member_struct_ref.add_member(*member_result.node(), current_access, init_result.node());
		} else if (peek() == "{"_tok) {
			// Brace-init default member initializer: _Tp _M_tp{};
			// Mirrors the primary-template body handling so partial specializations
			// don't silently drop brace-initialized members via the fallback below.
			const DeclarationNode& decl = member_result.node()->as<DeclarationNode>();
			const TypeSpecifierNode& type_spec = decl.type_specifier_node();
			auto init_result = parse_brace_initializer(type_spec);
			if (init_result.is_error()) {
				return init_result;
			}
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after member brace initializer", current_token_);
			}
			member_struct_ref.add_member(*member_result.node(), current_access, init_result.node());
		} else {
			// Skip other complex cases (e.g., friend declarations)
			int brace_depth = 0;
				while (!peek().is_eof()) {
					if (peek() == "{"_tok) {
						brace_depth++;
						advance();
					} else if (peek() == "}"_tok) {
						if (brace_depth == 0) {
							break;  // End of struct body
						}
						brace_depth--;
						advance();
					} else if (peek() == ";"_tok && brace_depth == 0) {
						advance();
						break;
					} else {
						advance();
					}
				}
			}
		}

		// ScopeGuard restore_template_context_partial handles restoration automatically

		// Expect '}' to close struct body
		if (peek() != "}"_tok) {
			return ParseResult::error("Expected '}' to close struct body", current_token_);
		}
		advance(); // consume '}'

		// Skip any attributes after struct/class definition (e.g., __attribute__((__deprecated__)))
		skip_cpp_attributes();

		// Expect ';' to end struct declaration
		if (!consume(";"_tok)) {
			return ParseResult::error("Expected ';' after struct declaration", current_token_);
		}

		// Register the partial specialization pattern FIRST (before moving template_params)
		// For member struct templates, we need to store the pattern with the parent struct name
		auto qualified_simple_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(struct_node.name()).append("::"sv).append(struct_name));

		// Create template struct node for the partial specialization
		auto template_struct_node = emplace_node<TemplateClassDeclarationNode>(
			template_param_nodes,	 // Copy, don't move yet
			template_param_names,  // Copy, don't move yet
			member_struct_node);

		// Register pattern under qualified name (MakeUnsigned::List)
		gTemplateRegistry.registerSpecializationPattern(
			QualifiedIdentifier::fromQualifiedName(
				StringTable::getStringView(qualified_simple_name),
				gSymbolTable.get_current_namespace_handle()),
			template_param_nodes,
			pattern_args.toVector(),
			template_struct_node,
			std::nullopt, requires_clause);

		// Also register pattern under simple name (List) for consistency with primary template
		// This ensures patterns are found regardless of whether qualified or simple name is used
		gTemplateRegistry.registerSpecializationPattern(
			QualifiedIdentifier{
				gSymbolTable.get_current_namespace_handle(),
				StringTable::getOrInternStringHandle(struct_name)},
			template_param_nodes,
			pattern_args.toVector(),
			template_struct_node,
			std::nullopt, requires_clause);

		// The primary registers a namespace-qualified bridge key, so the
		// partial must be reachable under that key too or a qualified-id would
		// match only the primary and lose this specialization's nested members.
		// An invalid namespace handle makes the registry use the handle itself
		// as the single key instead of adding a second spelling alias.
		const StringHandle namespace_qualified_name = namespaceQualifiedMemberKey(struct_node, struct_name);
		if (namespace_qualified_name.isValid() && namespace_qualified_name != qualified_simple_name) {
			gTemplateRegistry.registerSpecializationPattern(
				QualifiedIdentifier{NamespaceHandle{}, namespace_qualified_name},
				template_param_nodes,
				pattern_args.toVector(),
				template_struct_node,
				std::nullopt,
				requires_clause);
		}

		FLASH_LOG_FORMAT(Parser, Info, "Registered member struct template partial specialization: {} with pattern",
						 StringTable::getStringView(qualified_pattern_name));

		return saved_position.success();
	}

	// Not a partial specialization - continue with primary template parsing
	// Create the struct declaration node first so we can add base classes to it
	// Member structs are prefixed with parent struct name for uniqueness
	auto qualified_name = StringTable::getOrInternStringHandle(
		StringBuilder().append(struct_node.name()).append("::"sv).append(struct_name));

	auto [member_struct_node, member_struct_ref] = emplace_node_ref<StructDeclarationNode>(
		qualified_name,
		is_class,
		is_union);
	const std::optional<TemplateDeclId> member_template_decl =
		tryPublishMemberPrimaryClassTemplate(
			struct_node,
			member_struct_ref,
			struct_name_token.handle(),
			active_template_decl_id_);
	FlashCpp::ScopedStateCopy member_struct_context_guard(
		struct_parsing_context_stack_);
	struct_parsing_context_stack_.push_back({
		struct_name,
		&member_struct_ref,
		nullptr,
		gSymbolTable.get_current_namespace_handle(),
		{}});

	// Set template context before base parsing so dependent bases such as
	// _Category_base<_Const> see non-type and template-template parameter kinds.
	FlashCpp::ScopedState guard_tpn_body(currentTemplateParamState());
	FlashCpp::ScopedStateCopy guard_active_template_decl(active_template_decl_id_);
	// Fail closed: member-template parameter stamps must use this primary's
	// TemplateDeclId, never an enclosing class template's active id.
	active_template_decl_id_ = member_template_decl.value_or(TemplateDeclId{});
	pushMemberStructTemplateParameters();
	if (member_template_decl.has_value()) {
		bindCurrentUnpublishedTemplateParameters(*member_template_decl);
	}
	FlashCpp::TemplateDepthGuard guard_ptb_body(parsing_template_depth_);

	// Handle base class list if present (e.g., : true_type<T>)
	if (peek() == ":"_tok) {
		advance();  // consume ':'
		auto base_result = parse_member_struct_template_base_class_list(member_struct_ref, is_class);
		if (base_result.is_error()) {
			return base_result;
		}
	}

	// Expect '{' to start struct body
	if (peek() != "{"_tok) {
		return ParseResult::error("Expected '{' to start struct body", current_token_);
	}
	advance(); // consume '{'

	// Parse struct body (members, methods, etc.)
	// For template member structs, parse members but don't instantiate dependent types yet
	// This matches C++ semantics where template members are parsed but not instantiated until needed
	AccessSpecifier current_access = is_class ? AccessSpecifier::Private : AccessSpecifier::Public;

	while (!peek().is_eof() && peek() != "}"_tok) {
		// Skip empty declarations (bare ';' tokens) - valid in C++
		if (peek() == ";"_tok) {
			advance();
			continue;
		}

		// Check for access specifiers
		if (peek().is_keyword()) {
			std::string_view keyword = peek_info().value();
			if (keyword == "public" || keyword == "private" || keyword == "protected") {
				advance(); // consume access specifier
				if (!consume(":"_tok)) {
					return ParseResult::error("Expected ':' after access specifier", current_token_);
				}
				if (keyword == "public")
					current_access = AccessSpecifier::Public;
				else if (keyword == "private")
					current_access = AccessSpecifier::Private;
				else if (keyword == "protected")
					current_access = AccessSpecifier::Protected;
				continue;
			}
			// Handle static_assert inside member struct template body
			if (keyword == "static_assert") {
				auto static_assert_result = parse_static_assert();
				if (static_assert_result.is_error()) {
					return static_assert_result;
				}
				continue;
			}
			// Handle member templates inside the member struct template body.
			// These declarations must be recorded now so out-of-line definitions can
			// bind to the instantiated member later.
			if (keyword == "template") {
				auto template_result = parse_member_template_or_function(member_struct_ref, current_access);
				if (template_result.is_error()) {
					return template_result;
				}
				continue;
			}
			// Handle a named nested class/struct/union declaration. The enclosing
			// member template pattern must retain it so instantiation can publish
			// the nested owner. A member of a known struct type (`struct Name v;`)
			// is restored and handled by ordinary member parsing.
			if (keyword == "struct" || keyword == "class" || keyword == "union") {
				SaveHandle nested_saved_pos = save_token_position();
				advance(); // consume the class-key
				skip_cpp_attributes();
				bool is_nested_declaration = false;
				if (peek().is_identifier()) {
					advance(); // consume the nested class name
					is_nested_declaration = peek() == "{"_tok ||
						peek() == ";"_tok || peek() == ":"_tok;
				}
				if (is_nested_declaration) {
					restore_token_position(nested_saved_pos);
					auto saved_delayed_bodies = std::move(delayed_function_bodies_);
					delayed_function_bodies_.clear();
					auto nested_result = parse_struct_declaration();
					delayed_function_bodies_ = std::move(saved_delayed_bodies);
					if (nested_result.is_error()) {
						return nested_result;
					}
					if (auto nested_node = nested_result.node()) {
						auto& nested_struct = nested_node->as<StructDeclarationNode>();
						nested_struct.set_enclosing_class(&member_struct_ref);
						member_struct_ref.add_nested_class(*nested_node);
					}
					continue;
				}
				restore_token_position(nested_saved_pos);
			}
			// Handle static members (including static constexpr with initializers)
			if (keyword == "static") {
				advance(); // consume 'static'

				// Check if it's const or constexpr
				CVQualifier cv_qual = CVQualifier::None;
				bool is_static_constexpr = false;
				while (peek().is_keyword()) {
					auto kw = peek();
					if (kw == "const"_tok) {
						cv_qual |= CVQualifier::Const;
						advance();
					} else if (kw == "constexpr"_tok) {
						is_static_constexpr = true;
						cv_qual |= CVQualifier::Const;
						advance();
					} else if (kw == "inline"_tok) {
						advance();
					} else {
						break;
					}
				}

				// Parse type and name
				auto type_and_name_result = parse_type_and_name(CVQualifier::None);
				if (type_and_name_result.is_error()) {
					return type_and_name_result;
				}

				// Check if this is a static member function (has '(')
				if (peek() == "("_tok) {
					FunctionDeclarationNode* parsed_func_decl = nullptr;
					DeclarationNode* parsed_decl_node = nullptr;
					auto parsed_member_result = parse_member_function_declarator_result(
						type_and_name_result,
						parsed_func_decl,
						parsed_decl_node);
					if (parsed_member_result.is_error()) {
						return parsed_member_result;
					}

					DeclarationNode& decl_node = *parsed_decl_node;
					FunctionDeclarationNode& func_decl = *parsed_func_decl;
					auto [member_func_node, member_func_ref] =
						emplace_node_ref<FunctionDeclarationNode>(decl_node, qualified_name);
					for (const auto& param : func_decl.parameter_nodes()) {
						member_func_ref.add_parameter_node(param);
					}
					member_func_ref.set_is_variadic(func_decl.is_variadic());
					member_func_ref.set_is_static(true);
					if (is_static_constexpr) {
						member_func_ref.set_is_constexpr(true);
					}

					FlashCpp::MemberQualifiers member_quals;
					FlashCpp::FunctionSpecifiers func_specs;
					auto specs_result = parse_function_trailing_specifiers(
						member_quals,
						func_specs,
						member_func_ref.parameter_nodes());
					if (specs_result.is_error()) {
						return specs_result;
					}
					auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
					if (trailing_return_result.is_error()) {
						return trailing_return_result;
					}
					applyParsedNoexcept(member_func_ref, func_specs);
					ParseResult tail_result =
						skipStaticMemberTemplateFunctionTail(member_func_ref);
					if (tail_result.is_error()) {
						return tail_result;
					}
					member_struct_ref.add_member_function(
						member_func_node,
						current_access,
						func_specs.is_virtual,
						func_specs.is_pure_virtual(),
						func_specs.is_override,
						func_specs.is_final,
						member_quals.cv_qualifier);
					continue;
				}

				// Check for initialization (e.g., = sizeof(T))
				std::optional<ASTNode> init_expr_opt;
				std::optional<SaveHandle> initializer_position;
				TemplateDefinitionLookupContext static_member_definition_lookup_context;
				const TemplateDefinitionLookupContext* initializer_definition_lookup_context =
					current_template_definition_lookup_context_;
				if ((initializer_definition_lookup_context == nullptr ||
					 !initializer_definition_lookup_context->is_valid()) &&
					type_and_name_result.node().has_value()) {
					const DeclarationNode& decl = type_and_name_result.node()->as<DeclarationNode>();
					static_member_definition_lookup_context =
						buildDefinitionLookupContextFromToken(
							decl.identifier_token(),
							qualified_name);
					if (static_member_definition_lookup_context.is_valid()) {
						initializer_definition_lookup_context =
							&static_member_definition_lookup_context;
					}
				}
				if (peek() == "="_tok) {
					initializer_position = save_token_position();
					advance(); // consume '='

					// Parse the initializer expression
					ScopedDefinitionLookupContext ctx_scope(
						current_template_definition_lookup_context_,
						initializer_definition_lookup_context);
					auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (init_result.is_error()) {
						return init_result;
					}
					if (init_result.node().has_value()) {
						init_expr_opt = *init_result.node();
					}
				}

				// Expect semicolon (for static data member)
				if (!consume(";"_tok)) {
					return ParseResult::error("Expected ';' after static member declaration", current_token_);
				}

				if (type_and_name_result.node().has_value()) {
					const DeclarationNode& decl = type_and_name_result.node()->as<DeclarationNode>();
					const TypeSpecifierNode& type_spec = decl.type_specifier_node();

					auto [static_member_size, static_member_alignment] =
						calculateResolvedMemberSizeAndAlignment(type_spec, type_spec.type_index());
					bool is_array = decl.is_array() || type_spec.is_array();
					std::vector<size_t> array_dimensions;
					if (decl.is_array()) {
						for (const auto& dim_expr : decl.array_dimensions()) {
							ConstExpr::EvaluationContext ctx(gSymbolTable, *this);
							auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);
							if (eval_result.success() && eval_result.as_int() > 0) {
								size_t dim_size = static_cast<size_t>(eval_result.as_int());
								array_dimensions.push_back(dim_size);
								static_member_size *= dim_size;
							}
						}
					} else if (type_spec.is_array()) {
						for (size_t dim_size : type_spec.array_dimensions()) {
							if (dim_size == 0) {
								continue;
							}
							array_dimensions.push_back(dim_size);
							static_member_size *= dim_size;
						}
					}

					member_struct_ref.addStaticMember(
						decl.identifier_token().handle(),
						type_spec.type_index(),
						static_member_size,
						static_member_alignment,
						current_access,
						init_expr_opt,
						cv_qual,
						type_spec.reference_qualifier(),
						/* ptr_depth */ static_cast<int>(type_spec.runtime_pointer_depth()),
						is_array,
						array_dimensions,
						/* declaration */ *type_and_name_result.node(),
						initializer_position,
						initializer_definition_lookup_context != nullptr
							? *initializer_definition_lookup_context
							: TemplateDefinitionLookupContext{},
						is_static_constexpr);
				}
				continue;
			}
			// Handle 'using' type aliases: using type = T;
			if (keyword == "using") {
				auto alias_result = parse_member_type_alias("using", &member_struct_ref, current_access);
				if (alias_result.is_error()) {
					return alias_result;
				}
				continue;
			}
			// Handle 'typedef' type aliases: typedef T type;
			if (keyword == "typedef") {
				auto alias_result = parse_member_type_alias("typedef", &member_struct_ref, current_access);
				if (alias_result.is_error()) {
					return alias_result;
				}
				continue;
			}
			if (keyword == "friend") {
				auto friend_result = parse_friend_declaration();
				if (friend_result.is_error()) {
					return friend_result;
				}
				if (auto friend_node = friend_result.node()) {
					member_struct_ref.add_friend(*friend_node);
				}
				continue;
			}
		}

		// Save position BEFORE parsing specifiers so we can restore if needed
		// This ensures specifiers like constexpr, inline, static aren't lost for non-constructor members
		SaveHandle member_saved_pos2 = save_token_position();

		ExprId member_explicit_condition2{};
		const auto member_specs2 = parse_member_leading_specifiers(&member_explicit_condition2);
		const bool is_member_explicit2 = member_specs2 & FlashCpp::MLS_Explicit;

		// Check for constructor (identifier matching struct name followed by '(')
		// For member struct templates, struct_name is the simple name (e.g., "_Int")
		if (!peek().is_eof() && peek().is_identifier() &&
			peek_info().value() == struct_name) {
			// Save position after specifiers for constructor lookahead
			SaveHandle ctor_lookahead_pos2 = save_token_position();
			// Look ahead to see if this is a constructor (next token is '(')
			advance(); // consume struct name

			if (peek() == "("_tok) {
				discard_saved_token(ctor_lookahead_pos2);
				discard_saved_token(member_saved_pos2);
				StringHandle constructor_name =
					StringTable::getOrInternStringHandle(struct_name);
				auto [constructor_node, constructor_ref] =
					emplace_node_ref<ConstructorDeclarationNode>(
						qualified_name,
						constructor_name);
				FlashCpp::ParsedParameterList constructor_params;
				auto params_result = parse_parameter_list(constructor_params);
				if (params_result.is_error()) {
					return params_result;
				}
				for (const ASTNode& parameter : constructor_params.parameters) {
					constructor_ref.add_parameter_node(parameter);
				}
				constructor_ref.set_is_variadic(constructor_params.is_variadic);
				FlashCpp::MemberQualifiers constructor_quals;
				FlashCpp::FunctionSpecifiers constructor_specs;
				auto specs_result = parse_function_trailing_specifiers(
					constructor_quals,
					constructor_specs,
					constructor_ref.parameter_nodes());
				if (specs_result.is_error()) {
					return specs_result;
				}
				constructor_ref.set_explicit(is_member_explicit2);
				constructor_ref.set_explicit_condition(member_explicit_condition2);
				constructor_ref.set_constexpr(member_specs2 & FlashCpp::MLS_Constexpr);
				applyParsedNoexcept(constructor_ref, constructor_specs);
				if (constructor_specs.is_deleted()) {
					if (!consume(";"_tok)) {
						return ParseResult::error("Expected ';' after '= delete'", peek_info());
					}
					continue;
				}
				if (constructor_specs.is_defaulted()) {
					if (!consume(";"_tok)) {
						return ParseResult::error("Expected ';' after '= default'", peek_info());
					}
					constructor_ref.set_is_implicit(true);
					constructor_ref.set_is_explicitly_defaulted(true);
					constructor_ref.set_was_defaulted_on_first_declaration(true);
					constructor_ref.set_is_inline(true);
					auto [block_node, block_ref] = create_node_ref(BlockNode());
					(void)block_ref;
					constructor_ref.set_definition(block_node);
					member_struct_ref.add_constructor(constructor_node, current_access);
					continue;
				}
				if (peek() == ":"_tok) {
					constructor_ref.set_template_initializer_list_position(save_token_position());
					skip_constructor_member_initializer_list();
				}
				if (peek() == "{"_tok || peek() == "try"_tok) {
					constructor_ref.set_is_inline(true);
					constructor_ref.set_template_body_position(save_token_position());
					skip_function_body();
				} else if (!consume(";"_tok)) {
					return ParseResult::error("Expected constructor body or ';'", peek_info());
				}
				member_struct_ref.add_constructor(constructor_node, current_access);
				continue;
			} else {
				// Not a constructor, restore position to BEFORE specifiers so they get re-parsed
				discard_saved_token(ctor_lookahead_pos2);
				restore_token_position(member_saved_pos2);
			}
		} else if (!peek().is_eof() && peek() == "~"_tok) {
			discard_saved_token(member_saved_pos2);
			if (auto result = parseMemberTemplateDestructor(member_struct_ref, struct_name, current_access, member_specs2); result.is_error()) {
				return result;
			}
			continue;
		} else {
			// Not starting with struct name - restore position to BEFORE specifiers
			// so parse_type_and_name() can properly handle the specifiers
			restore_token_position(member_saved_pos2);
		}

		// Parse member declaration (data member or function)
		auto member_result = parse_type_and_name(CVQualifier::None);
		if (member_result.is_error()) {
			return member_result;
		}

		if (!member_result.node().has_value()) {
			return ParseResult::error("Expected member declaration", peek_info());
		}

		// Check if this is a member function (either still needing parameter parsing or
		// already fully parsed by parse_declarator) or data member.
		if (member_result.node()->is<FunctionDeclarationNode>() || peek() == "("_tok) {
			// Member function
			FunctionDeclarationNode* parsed_func_decl = nullptr;
			DeclarationNode* parsed_decl_node = nullptr;
			auto parsed_member_result = parse_member_function_declarator_result(member_result, parsed_func_decl, parsed_decl_node);
			if (parsed_member_result.is_error()) {
				return parsed_member_result;
			}

			DeclarationNode& decl_node = *parsed_decl_node;
			FunctionDeclarationNode& func_decl = *parsed_func_decl;

			// Create member function node
			auto [member_func_node, member_func_ref] =
				emplace_node_ref<FunctionDeclarationNode>(decl_node, qualified_name);

			// Copy parameters
			for (const auto& param : func_decl.parameter_nodes()) {
				member_func_ref.add_parameter_node(param);
			}

			// Parse trailing specifiers
			FlashCpp::MemberQualifiers member_quals;
			FlashCpp::FunctionSpecifiers func_specs;
			auto specs_result = parse_function_trailing_specifiers(member_quals, func_specs, member_func_ref.parameter_nodes());
			if (specs_result.is_error()) {
				return specs_result;
			}

			auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
			if (trailing_return_result.is_error()) {
				return trailing_return_result;
			}
			if (auto signature_result = validateMemberOperatorSignature(member_func_ref);
				signature_result.is_error()) {
				return signature_result;
			}

			// Propagate cv-qualifiers and noexcept to the function declaration node immediately.
			member_func_ref.set_is_const_member_function(member_quals.is_const());
			member_func_ref.set_is_volatile_member_function(member_quals.is_volatile());
			member_func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);
			applyParsedNoexcept(member_func_ref, func_specs);

			// Handle function body or semicolon
			// For member struct templates, we skip the body and save the position for later
			// re-parsing during template instantiation (similar to member function templates)
			if (peek() == "{"_tok) {
				// Save position for re-parsing during instantiation
				SaveHandle body_start = save_token_position();
				member_func_ref.set_template_body_position(body_start);

				// Skip over the body (skip_balanced_braces consumes the '{' and everything up to the matching '}')
				skip_balanced_braces();
			} else if (peek() == ";"_tok) {
				advance(); // consume ';'
			}

			// Add member function to struct
			member_struct_ref.add_member_function(member_func_node, current_access,
												  func_specs.is_virtual, func_specs.is_pure_virtual(),
												  func_specs.is_override, func_specs.is_final,
												  member_quals.cv_qualifier);
		} else if (peek() == ":"_tok) {
			// Bitfield data member
			std::optional<size_t> bitfield_width;
			std::optional<ASTNode> bitfield_width_expr;
			if (auto width_result = parse_bitfield_width(bitfield_width, &bitfield_width_expr); width_result.is_error()) {
				return width_result;
			}
			std::optional<ASTNode> init;
			if (peek() == "="_tok) {
				advance(); // consume '='
				auto init_result = parse_expression(2, ExpressionContext::Normal);
				if (init_result.is_error()) {
					return init_result;
				}
				init = init_result.node();
			}
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after bitfield member", peek_info());
			}
			member_struct_ref.add_member(*member_result.node(), current_access, init, bitfield_width, bitfield_width_expr);

		} else if (peek() == ";"_tok) {
			// Data member
			advance(); // consume ';'
			member_struct_ref.add_member(*member_result.node(), current_access, std::nullopt);
		} else if (peek() == "="_tok) {
			// Data member with initializer
			advance(); // consume '='
			auto init_result = parse_expression(2, ExpressionContext::Normal);
			if (init_result.is_error()) {
				return init_result;
			}
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after member initializer", peek_info());
			}
			member_struct_ref.add_member(*member_result.node(), current_access, init_result.node());
		} else if (peek() == "{"_tok) {
			// Brace-init default member initializer: _Tp _M_tp{};
			// This mirrors the partial-specialization body handling and is required
			// for MSVC STL patterns such as transform_view::_Iterator's
			// _Parent_t* _Parent{};
			const DeclarationNode& decl = member_result.node()->as<DeclarationNode>();
			const TypeSpecifierNode& type_spec = decl.type_specifier_node();
			auto init_result = parse_brace_initializer(type_spec);
			if (init_result.is_error()) {
				return init_result;
			}
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after member brace initializer", peek_info());
			}
			member_struct_ref.add_member(*member_result.node(), current_access, init_result.node());
		} else {
			return ParseResult::error("Expected '(' or ';' after member declaration", peek_info());
		}
	}

	// ScopeGuard restore_template_context_body handles restoration automatically

	// Expect '}' to close struct body
	if (peek() != "}"_tok) {
		return ParseResult::error("Expected '}' to close struct body", current_token_);
	}
	advance(); // consume '}'

	// Skip any attributes after struct/class definition (e.g., __attribute__((__deprecated__)))
	skip_cpp_attributes();

	// Expect ';' to end struct declaration
	if (!consume(";"_tok)) {
		return ParseResult::error("Expected ';' after struct declaration", current_token_);
	}

	// Create template struct node (using TemplateClassDeclarationNode which handles both struct and class)
	auto template_struct_node = emplace_node<TemplateClassDeclarationNode>(
		template_param_nodes,
		std::move(template_param_names),
		member_struct_node);
	if (member_struct_ref.has_template_decl_id()) {
		template_struct_node.as<TemplateClassDeclarationNode>().set_template_decl_id(
			member_struct_ref.template_decl_id());
		// Definition attach replaces the forward-declaration anchor, matching
		// the registry's forward-to-definition replace.
		requireFrontendContext().templateDecls().attachPrimaryClassTemplatePattern(
			member_struct_ref.template_decl_id(),
			template_struct_node);
	}

	// Register under the legacy owner-prefix key and the simple member name.
	// Qualified owner-chain spellings resolve through published EntityId
	// identity, not registry aliases. The namespace-qualified alias preserves
	// the enclosing namespace for an instantiation of a same-named owner in
	// another namespace, which the legacy `Owner::Member` key cannot express.
	gTemplateRegistry.registerTemplate(qualified_name, template_struct_node);
	gTemplateRegistry.registerTemplate(struct_name_token.handle(), template_struct_node);
	const StringHandle namespace_qualified_name = namespaceQualifiedMemberKey(struct_node, struct_name);
	if (namespace_qualified_name.isValid() && namespace_qualified_name != qualified_name) {
		gTemplateRegistry.registerTemplate(namespace_qualified_name, template_struct_node);
	}

		FLASH_LOG_FORMAT(Parser, Info, "Registered member struct template: {}", StringTable::getStringView(qualified_name));

	// template_scope automatically cleans up template parameters when it goes out of scope

	return saved_position.success();
}

// Parse member variable template: template<...> static constexpr Type var = ...;
// This handles variable templates declared inside struct/class bodies.
