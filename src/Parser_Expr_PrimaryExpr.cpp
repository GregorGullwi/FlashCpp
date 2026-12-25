#include "Parser.h"
#include "SemanticAnalysis.h"
#include "AstTraversal.h"
#include "CallNodeHelpers.h"
#include "ConstExprEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "ParserTemplateClassShared.h"
#include "StringLiteralTokenUtils.h"
#include "TemplateArgumentMaterialization.h"
#include "TypeTraitEvaluator.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <type_traits>
#include <vector>

std::optional<TypedNumeric> get_numeric_literal_type(std::string_view text);

void applyDeclarationArrayBoundsToTypeSpec(
	const DeclarationNode& decl,
	TypeSpecifierNode& type_spec,
	Parser& parser);

std::optional<TemplateTypeArg> Parser::tryMaterializeCanonicalTemplateTypeBinding(
	CanonicalTypeTable& canonical_types,
	const TypeSpecifierNode& target_type,
	TypeId target_type_id,
	TypeId target_binding) {
	if (target_type_id == target_binding) {
		return TemplateTypeArg::makeTypeSpecifier(target_type);
	}
	std::vector<TypeSpecifierNode> pending{target_type};
	std::vector<TypeId> visited;
	while (!pending.empty()) {
		TypeSpecifierNode current = std::move(pending.back());
		pending.pop_back();
		tryBindPublishedTypeEntity(current);
		const CanonicalTypeImport imported =
			importCanonicalType(canonical_types, current);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			if (imported.type == target_binding) {
				return TemplateTypeArg::makeTypeSpecifier(current);
			}
			if (std::ranges::find(visited, imported.type) != visited.end()) {
				continue;
			}
			visited.push_back(imported.type);
		}

		const TypeInfo* type_info = tryGetTypeInfo(current.type_index());
		if (type_info == nullptr || !type_info->isTemplateInstantiation()) {
			continue;
		}
		for (const TypeInfo::TemplateArgInfo& argument : type_info->templateArgs()) {
			if (std::optional<TypeSpecifierNode> nested =
					makeTypeSpecifierFromTemplateArgInfo(argument, Token{});
				nested.has_value()) {
				pending.push_back(std::move(*nested));
			}
		}
	}
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(canonical_types, target_binding);
	if (exported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const TypeId base = canonical_types.withoutTopLevelQualifiers(exported.base);
	const CanonicalTypeKind base_kind = canonical_types.node(base).kind;
	if (base_kind != CanonicalTypeKind::Builtin && base_kind != CanonicalTypeKind::Record && base_kind != CanonicalTypeKind::Enum &&
		base_kind != CanonicalTypeKind::TemplateSpecialization) {
		return std::nullopt;
	}
	TypeSpecifierNode materialized;
	if (base_kind == CanonicalTypeKind::TemplateSpecialization) {
		const TypeInfo* info = tryFindCanonicalOverloadClassTypeInfo(canonical_types, base);
		if (info == nullptr) {
			return std::nullopt;
		}
		materialized.set_type_index(info->registeredTypeIndex().withCategory(TypeCategory::Struct));
	}
	applyCanonicalDeclaratorBase(materialized, canonical_types, exported.base);
	materialized.set_ordered_declarator(exported.components);
	materialized.set_size_in_bits(getTypeSpecSizeBits(materialized));
	if (tryImportSupportedCanonical(canonical_types, materialized) != target_binding) {
		return std::nullopt;
	}
	return TemplateTypeArg::makeTypeSpecifier(materialized);
}

namespace {
struct QualifiedMemberFunctionAddressOverloadSet {
	const QualifiedIdentifierNode* qualified_identifier = nullptr;
	const StructTypeInfo* owner = nullptr;
	std::vector<const FunctionDeclarationNode*> functions;
	std::vector<const FunctionDeclarationNode*> direct_functions;
	std::vector<const TemplateFunctionDeclarationNode*> function_templates;
};

struct FreeFunctionAddressOverloadSet {
	std::vector<const FunctionDeclarationNode*> direct_functions;
	std::vector<const TemplateFunctionDeclarationNode*> function_templates;
};

const QualifiedIdentifierNode* tryGetQualifiedMemberFunctionAddress(
	const ASTNode* argument_node) {
	if (argument_node == nullptr || !argument_node->is<ExpressionNode>()) {
		return nullptr;
	}
	const auto* address = std::get_if<UnaryOperatorNode>(
		&argument_node->as<ExpressionNode>());
	if (address == nullptr || address->op() != "&" ||
		address->is_builtin_addressof() ||
		!address->get_operand().is<ExpressionNode>()) {
		return nullptr;
	}
	return std::get_if<QualifiedIdentifierNode>(
		&address->get_operand().as<ExpressionNode>());
}

QualifiedMemberFunctionAddressOverloadSet tryCollectQualifiedMemberFunctionAddressOverloads(
	const ASTNode* argument_node) {
	QualifiedMemberFunctionAddressOverloadSet result;
	result.qualified_identifier =
		tryGetQualifiedMemberFunctionAddress(argument_node);
	if (result.qualified_identifier == nullptr) {
		return result;
	}
	const QualifiedIdentifierNode& qualified = *result.qualified_identifier;
	const NamespaceHandle namespace_handle = qualified.namespace_handle();
	if (!namespace_handle.isValid() || namespace_handle.isGlobal()) {
		return result;
	}

	if (qualified.hasDependentQualifiedName()) {
		const TypeIndex owner_type_index =
			qualified.dependentQualifiedName()->owner_type;
		if (owner_type_index.is_valid()) {
			result.owner = tryGetStructTypeInfo(owner_type_index);
		}
	}

	const TypeInfo* owner_type_info = nullptr;
	if (result.owner == nullptr) {
		auto find_type_info = [](StringHandle name) -> const TypeInfo* {
			if (!name.isValid()) {
				return nullptr;
			}
			const auto found = getTypesByNameMap().find(name);
			return found == getTypesByNameMap().end() ? nullptr : found->second;
		};
		if (gNamespaceRegistry.getDepth(namespace_handle) > 1) {
			owner_type_info = find_type_info(
				gNamespaceRegistry.getQualifiedNameHandle(namespace_handle));
		}
		if (owner_type_info == nullptr) {
			owner_type_info = find_type_info(
				StringTable::getOrInternStringHandle(
					gNamespaceRegistry.getName(namespace_handle)));
		}
		if (owner_type_info == nullptr) {
			return result;
		}
		result.owner = owner_type_info->getStructInfo();
		if (result.owner == nullptr &&
			owner_type_info->registeredTypeIndex().is_valid()) {
			result.owner = tryGetStructTypeInfo(
				owner_type_info->registeredTypeIndex());
		}
	}
	if (result.owner == nullptr) {
		return result;
	}

	for (const StructMemberFunction& member_function : result.owner->member_functions) {
		if (member_function.is_constructor || member_function.is_destructor ||
			member_function.getName() != qualified.nameHandle()) {
			continue;
		}
		if (member_function.function_decl.is<TemplateFunctionDeclarationNode>()) {
			const TemplateFunctionDeclarationNode& function_template =
				member_function.function_decl.as<TemplateFunctionDeclarationNode>();
			result.functions.push_back(&function_template.function_decl_node());
			result.function_templates.push_back(&function_template);
			continue;
		}
		if (member_function.function_decl.is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& function =
				member_function.function_decl.as<FunctionDeclarationNode>();
			result.functions.push_back(&function);
			result.direct_functions.push_back(&function);
		}
	}
	return result;
}

FreeFunctionAddressOverloadSet tryCollectFreeFunctionAddressOverloads(
	const ASTNode* argument_node) {
	FreeFunctionAddressOverloadSet result;
	if (argument_node == nullptr || !argument_node->is<ExpressionNode>()) {
		return result;
	}
	const auto* address = std::get_if<UnaryOperatorNode>(
		&argument_node->as<ExpressionNode>());
	if (address == nullptr || address->op() != "&" ||
		address->is_builtin_addressof() ||
		!address->get_operand().is<ExpressionNode>()) {
		return result;
	}
	const ExpressionNode& operand = address->get_operand().as<ExpressionNode>();
	std::vector<ASTNode> overloads;
	if (const auto* identifier = std::get_if<IdentifierNode>(&operand)) {
		if (identifier->binding() != IdentifierBinding::Unresolved &&
			identifier->binding() != IdentifierBinding::Function) {
			return result;
		}
		overloads = gSymbolTable.lookup_all(identifier->name());
	} else if (const auto* qualified =
			   std::get_if<QualifiedIdentifierNode>(&operand)) {
		if (qualified->has_template_arguments() ||
			!qualified->namespace_handle().isValid() ||
			tryCollectQualifiedMemberFunctionAddressOverloads(argument_node)
				.owner != nullptr) {
			return result;
		}
		overloads = gSymbolTable.lookup_qualified_all(
			qualified->namespace_handle(),
			qualified->nameHandle());
	} else {
		return result;
	}

	for (const ASTNode& overload : overloads) {
		if (overload.is<TemplateFunctionDeclarationNode>()) {
			const TemplateFunctionDeclarationNode& function_template =
				overload.as<TemplateFunctionDeclarationNode>();
			if (!function_template.has_template_decl_id() ||
				function_template.has_requires_clause() ||
				std::ranges::any_of(
					function_template.template_parameters(),
					[](const TemplateParameterNode& parameter) {
						return parameter.kind() != TemplateParameterKind::Type ||
							parameter.is_variadic() ||
							parameter.has_concept_constraint();
					})) {
				return {};
			}
			result.function_templates.push_back(&function_template);
		} else if (overload.is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& function =
				overload.as<FunctionDeclarationNode>();
			if (!function.is_template_pattern()) {
				result.direct_functions.push_back(&function);
			}
		}
	}
	return result;
}

CanonicalTypeImport importFunctionDeclarationCanonicalType(
	CanonicalTypeTable& table,
	const FunctionDeclarationNode& function_decl) {
	TypeSpecifierNode return_type =
		function_decl.decl_node().type_specifier_node();
	tryBindPublishedTypeEntity(return_type);
	const CanonicalTypeImport return_import =
		importCanonicalType(table, return_type);
	if (return_import.status != CanonicalTypeImportStatus::Supported) {
		return return_import;
	}
	std::vector<TypeId> parameter_types;
	parameter_types.reserve(function_decl.parameter_nodes().size());
	for (const ASTNode& parameter_node : function_decl.parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>()) {
			throw InternalError(
				"free function address canonical import: expected parameter declaration");
		}
		TypeSpecifierNode parameter_type =
			parameter_node.as<DeclarationNode>().type_specifier_node();
		tryBindPublishedTypeEntity(parameter_type);
		const CanonicalTypeImport parameter_import = importCanonicalTypeImpl(
			table,
			parameter_type,
			CanonicalTypeImportContext::FunctionParameter);
		if (parameter_import.status != CanonicalTypeImportStatus::Supported) {
			return parameter_import;
		}
		parameter_types.push_back(parameter_import.type);
	}
	bool is_noexcept = function_decl.is_noexcept();
	ExprId dependent_noexcept{};
	if (function_decl.has_noexcept_expression()) {
		is_noexcept = false;
		dependent_noexcept = requireFrontendContext().dependentExpressions().intern(
			function_decl.noexcept_expression()->node());
	}
	return {
		table.function(
			return_import.type,
			parameter_types,
			function_decl.is_variadic(),
			CVQualifier::None,
			function_decl.function_reference_qualifier(),
			is_noexcept,
			toCanonicalCallingConvention(function_decl.calling_convention()),
			toCanonicalDllLinkage(function_decl.linkage()),
			dependent_noexcept),
		CanonicalTypeImportStatus::Supported};
}

std::optional<ArgumentConversionInfo>
tryBuildFreeFunctionTemplateAddressArgumentConversion(
	const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node,
	const TemplateFunctionDeclarationNode*& selected_template_out) {
	selected_template_out = nullptr;
	const FreeFunctionAddressOverloadSet overload_set =
		tryCollectFreeFunctionAddressOverloads(argument_node);
	if (overload_set.function_templates.empty() &&
		overload_set.direct_functions.empty()) {
		return std::nullopt;
	}

	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const std::optional<TypeId> target_import = tryImportSupportedCanonical(table, parameter_type);
	if (!target_import.has_value()) {
		return ArgumentConversionInfo::no_match();
	}
	const TypeId target_type = stripCanonicalTopCv(
		table,
		canonicalTypeWithoutReference(table, *target_import)).first;
	const CanonicalTypeNode target_node = table.node(target_type);
	if (target_node.kind != CanonicalTypeKind::Pointer) {
		return ArgumentConversionInfo::no_match();
	}
	const TypeId target_function = stripCanonicalTopCv(
		table,
		target_node.child).first;
	if (table.node(target_function).kind != CanonicalTypeKind::Function) {
		return ArgumentConversionInfo::no_match();
	}

	std::optional<ConversionPlan> best_direct_function_conversion;
	bool direct_function_ambiguous = false;
	for (const FunctionDeclarationNode* function : overload_set.direct_functions) {
		if (function == nullptr) {
			continue;
		}
		const CanonicalTypeImport function_import =
			importFunctionDeclarationCanonicalType(table, *function);
		if (function_import.status != CanonicalTypeImportStatus::Supported) {
			continue;
		}
		const ConversionPlan conversion = buildCanonicalStructuralConversionPlan(
			table,
			table.pointer(function_import.type),
			target_type);
		if (!conversion.is_valid) {
			continue;
		}
		if (!best_direct_function_conversion.has_value() ||
			conversion.rank < best_direct_function_conversion->rank) {
			best_direct_function_conversion = conversion;
			direct_function_ambiguous = false;
		} else if (conversion.rank == best_direct_function_conversion->rank) {
			direct_function_ambiguous = true;
		}
	}

	struct ViableTemplateAddress {
		TypeId function_type;
		TemplateDeclId template_decl;
		const TemplateFunctionDeclarationNode* function_template;
	};
	std::vector<ViableTemplateAddress> viable_templates;
	viable_templates.reserve(overload_set.function_templates.size());
	for (const TemplateFunctionDeclarationNode* function_template :
		overload_set.function_templates) {
		if (function_template == nullptr) {
			return ArgumentConversionInfo::no_match();
		}
		const CanonicalTypeImport candidate_import =
			importFunctionDeclarationCanonicalType(
				table,
				function_template->function_decl_node());
		if (candidate_import.status != CanonicalTypeImportStatus::Supported) {
			continue;
		}
		const TypeId candidate_function = stripCanonicalTopCv(
			table,
			canonicalTypeWithoutReference(table, candidate_import.type)).first;
		if (table.node(candidate_function).kind != CanonicalTypeKind::Function) {
			continue;
		}
		const CanonicalTemplateTypeDeduction deduction =
			deduceCanonicalFunctionTemplateType(
				table,
				candidate_function,
				target_function,
				function_template->template_decl_id());
		if (deduction.status == CanonicalTemplateDeductionStatus::Match) {
			viable_templates.push_back(ViableTemplateAddress{
				candidate_function,
				function_template->template_decl_id(),
				function_template});
		}
	}
	const auto exact_function_address_conversion = [&]() {
		return ArgumentConversionInfo{
			ConversionRank::ExactMatch,
			&parameter_type,
			true,
			ConversionRank::ExactMatch};
	};
	if (best_direct_function_conversion.has_value() &&
		best_direct_function_conversion->rank == ConversionRank::ExactMatch &&
		!direct_function_ambiguous) {
		return exact_function_address_conversion();
	}
	if (best_direct_function_conversion.has_value() &&
		best_direct_function_conversion->rank == ConversionRank::ExactMatch &&
		direct_function_ambiguous) {
		return ArgumentConversionInfo::no_match();
	}
	if (viable_templates.empty()) {
		if (best_direct_function_conversion.has_value() &&
			!direct_function_ambiguous) {
			return exact_function_address_conversion();
		}
		return ArgumentConversionInfo::no_match();
	}
	size_t selected_template_index = 0;
	if (viable_templates.size() > 1) {
		std::vector<bool> is_maximal(viable_templates.size(), true);
		bool ordering_is_determinate = true;
		for (size_t first = 0; first < viable_templates.size(); ++first) {
			for (size_t second = first + 1;
				 second < viable_templates.size();
				 ++second) {
				const CanonicalTemplatePartialOrdering ordering =
					compareCanonicalFunctionTemplateTypes(
						table,
						viable_templates[first].function_type,
						viable_templates[first].template_decl,
						viable_templates[second].function_type,
						viable_templates[second].template_decl);
				if (ordering == CanonicalTemplatePartialOrdering::Unsupported) {
					ordering_is_determinate = false;
				}
				if (ordering ==
					CanonicalTemplatePartialOrdering::FirstMoreSpecialized) {
					is_maximal[second] = false;
				} else if (ordering ==
					CanonicalTemplatePartialOrdering::SecondMoreSpecialized) {
					is_maximal[first] = false;
				}
			}
		}
		const size_t maximal_count = static_cast<size_t>(std::ranges::count(
			is_maximal,
			true));
		if (!ordering_is_determinate || maximal_count != 1) {
			return ArgumentConversionInfo::no_match();
		}
		selected_template_index = static_cast<size_t>(std::ranges::find(
			is_maximal,
			true) - is_maximal.begin());
	}
	selected_template_out =
		viable_templates[selected_template_index].function_template;
	return exact_function_address_conversion();
}

enum class FreeFunctionTemplateAddressMaterialization : uint8_t {
	NotSelected,
	Materialized,
	Failed,
};

FreeFunctionTemplateAddressMaterialization
tryMaterializeSelectedFreeFunctionTemplateAddress(
	Parser& parser,
	const TypeSpecifierNode& parameter_type,
	ASTNode* argument_node) {
	const TemplateFunctionDeclarationNode* selected_template = nullptr;
	const std::optional<ArgumentConversionInfo> conversion =
		tryBuildFreeFunctionTemplateAddressArgumentConversion(
			parameter_type,
			argument_node,
			selected_template);
	if (!conversion.has_value() || !conversion->is_valid ||
		selected_template == nullptr) {
		return FreeFunctionTemplateAddressMaterialization::NotSelected;
	}
	if (!argument_node->is<ExpressionNode>() ||
		!parameter_type.has_function_signature()) {
		return FreeFunctionTemplateAddressMaterialization::Failed;
	}
	auto* address = std::get_if<UnaryOperatorNode>(
		&argument_node->as<ExpressionNode>());
	if (address == nullptr) {
		return FreeFunctionTemplateAddressMaterialization::Failed;
	}

	const FunctionSignature& target_signature =
		parameter_type.function_signature();
	std::vector<TypeSpecifierNode> target_parameter_types;
	target_parameter_types.reserve(target_signature.parameter_types().size());
	for (const FunctionType& parameter : target_signature.parameter_types()) {
		target_parameter_types.push_back(typeSpecifierFromFunctionType(parameter));
	}
	TypeSpecifierNode target_return_type =
		typeSpecifierFromFunctionType(target_signature.return_type());
	tryBindPublishedTypeEntity(target_return_type);
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const std::optional<TypeId> target_return_import = tryImportSupportedCanonical(table, target_return_type);
	if (!target_return_import.has_value()) {
		return FreeFunctionTemplateAddressMaterialization::Failed;
	}
	const std::optional<ASTNode> instantiated =
		parser.tryInstantiateFreeFunctionTemplateForAddress(
			*selected_template,
			std::span<const TypeSpecifierNode>(
				target_parameter_types.data(),
				target_parameter_types.size()),
			target_return_type,
			*target_return_import);
	const FunctionDeclarationNode* instantiated_function =
		get_function_decl_node(instantiated);
	if (instantiated_function == nullptr) {
		return FreeFunctionTemplateAddressMaterialization::Failed;
	}
	address->set_resolved_addressed_function(instantiated_function);
	return FreeFunctionTemplateAddressMaterialization::Materialized;
}

bool tryMaterializeSelectedFreeFunctionTemplateAddresses(
	Parser& parser,
	const FunctionDeclarationNode& function,
	ChunkedVector<ASTNode>& arguments) {
	const std::span<const ASTNode> parameters = function.parameter_nodes();
	for (size_t argument_index = 0;
		 argument_index < std::min(arguments.size(), parameters.size());
		 ++argument_index) {
		const ASTNode& parameter_node = parameters[argument_index];
		if (!parameter_node.is<DeclarationNode>()) {
			continue;
		}
		const FreeFunctionTemplateAddressMaterialization materialization =
			tryMaterializeSelectedFreeFunctionTemplateAddress(
				parser,
				parameter_node.as<DeclarationNode>().type_specifier_node(),
				&arguments[argument_index]);
		if (materialization ==
			FreeFunctionTemplateAddressMaterialization::Failed) {
			return false;
		}
	}
	return true;
}

template <typename ArgumentNodeContainer>
OverloadResolutionResult resolveParserOverloadWithArgumentNodes(
	Parser& parser,
	std::span<const ASTNode> overloads,
	std::span<const TypeSpecifierNode> argument_types,
	const ArgumentNodeContainer& argument_nodes) {
	return resolve_overload_with_argument_nodes_using_conversion(
		overloads,
		argument_types,
		argument_nodes,
		[&parser](
			const TypeSpecifierNode& argument_type,
			const TypeSpecifierNode& parameter_type,
			const ASTNode* argument_node) {
			if (argument_type.category() == TypeCategory::Invalid) {
				const TemplateFunctionDeclarationNode* selected_template = nullptr;
				if (std::optional<ArgumentConversionInfo> function_address =
						tryBuildFreeFunctionTemplateAddressArgumentConversion(
							parameter_type,
							argument_node,
							selected_template);
					function_address.has_value()) {
					return *function_address;
				}
			}
			return parser.semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
		});
}

bool isMemberFunctionPointerType(const TypeSpecifierNode& type) {
	if (type.category() == TypeCategory::MemberFunctionPointer) {
		return true;
	}
	return type.has_ordered_declarator() &&
		std::any_of(
			type.declarator_components().begin(),
			type.declarator_components().end(),
			[](const DeclaratorComponent& component) {
				return component.kind ==
					DeclaratorComponentKind::MemberFunctionPointer;
			});
}

void bindPublishedEntitiesInTemplateTypeArguments(TypeSpecifierNode& type) {
	std::vector<TypeSpecifierNode*> pending{&type};
	while (!pending.empty()) {
		TypeSpecifierNode* const current = pending.back();
		pending.pop_back();
		if (current->has_template_specialization()) {
			for (size_t index = 0;
				 index < current->specialization_arg_count();
				 ++index) {
				if (current->specialization_arg_is_type(index)) {
					pending.push_back(&current->specialization_arg_type(index));
				}
			}
		}
		tryBindPublishedTypeEntity(*current);
	}
}

bool bindCanonicalClassSpecializationInFunctionType(
	CanonicalTypeTable& table,
	FunctionType& function_type,
	CanonicalTypeImportContext context) {
	if (function_type.canonical_type_id ||
		!function_type.type_index.is_valid()) {
		return false;
	}
	const TypeInfo* const type_info =
		tryGetTypeInfo(function_type.type_index);
	if (type_info == nullptr) {
		return false;
	}
	const CanonicalTypeImport imported_base =
		importCanonicalClassTypeInfo(table, *type_info);
	if (imported_base.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	const TypeSpecifierNode function_type_shape =
		typeSpecifierFromFunctionType(function_type);
	const CanonicalTypeImport imported_shape = importCanonicalShapedBase(
		table,
		function_type_shape,
		context,
		imported_base.type);
	if (imported_shape.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	function_type.canonical_type_id = imported_shape.type;
	return true;
}

void bindCanonicalClassSpecializationsInFunctionSignature(
	CanonicalTypeTable& table,
	TypeSpecifierNode& type) {
	if (!type.has_function_signature()) {
		return;
	}
	FunctionSignature signature = type.function_signature();
	if (!signature.hasStructuredTypes()) {
		return;
	}
	FunctionType return_type = signature.return_type();
	bool changed = bindCanonicalClassSpecializationInFunctionType(
		table,
		return_type,
		CanonicalTypeImportContext::Exact);
	const std::span<const FunctionType> parameter_types =
		signature.parameter_types();
	OverloadVector<FunctionType, 4> bound_parameter_types;
	bound_parameter_types.reserve(parameter_types.size());
	for (const FunctionType& parameter_type : parameter_types) {
		FunctionType bound_parameter_type = parameter_type;
		changed |= bindCanonicalClassSpecializationInFunctionType(
			table,
			bound_parameter_type,
			CanonicalTypeImportContext::FunctionParameter);
		bound_parameter_types.push_back(std::move(bound_parameter_type));
	}
	if (changed) {
		signature.setReturnType(std::move(return_type));
		signature.setParameterTypes(std::move(bound_parameter_types));
		type.set_function_signature(signature);
	}
}

std::optional<TypeSpecifierNode> tryBuildMatchingMemberAddressTemplateType(
	CanonicalTypeTable& table,
	const FunctionDeclarationNode& function,
	bool target_is_member_pointer,
	bool return_type_was_deduced,
	TypeId target_return_type,
	TypeId target_function) {
	if (function.is_static() == target_is_member_pointer) {
		return std::nullopt;
	}
	TypeSpecifierNode candidate_type = target_is_member_pointer
		? FlashCpp::ParserFunctionTypeHelpers::
			  buildMemberFunctionPointerTypeFromFunctionDeclaration(function)
		: FlashCpp::ParserFunctionTypeHelpers::
			  buildFunctionPointerTypeFromFunctionDeclaration(function);
	if (return_type_was_deduced) {
		FunctionSignature candidate_signature =
			candidate_type.function_signature();
		FunctionType candidate_return_type =
			candidate_signature.return_type();
		candidate_return_type.canonical_type_id = target_return_type;
		candidate_signature.setReturnType(std::move(candidate_return_type));
		candidate_type.set_function_signature(std::move(candidate_signature));
	}
	const std::optional<TypeId> candidate_import = tryImportSupportedCanonical(table, candidate_type);
	if (!candidate_import.has_value()) {
		return std::nullopt;
	}
	TypeId candidate_type_id = canonicalTypeWithoutReference(
		table,
		*candidate_import);
	candidate_type_id = stripCanonicalTopCv(table, candidate_type_id).first;
	const CanonicalTypeNode candidate_node = table.node(candidate_type_id);
	TypeId candidate_function{};
	if (target_is_member_pointer) {
		if (candidate_node.kind != CanonicalTypeKind::MemberFunctionPointer) {
			return std::nullopt;
		}
		candidate_function = candidate_node.child;
	} else {
		if (candidate_node.kind != CanonicalTypeKind::Pointer) {
			return std::nullopt;
		}
		candidate_function = stripCanonicalTopCv(
			table,
			candidate_node.child).first;
		if (table.node(candidate_function).kind != CanonicalTypeKind::Function) {
			return std::nullopt;
		}
	}
	const ConversionPlan function_type_match =
		buildCanonicalStructuralConversionPlan(
			table,
			table.pointer(candidate_function),
			table.pointer(target_function));
	if (!function_type_match.is_valid) {
		return std::nullopt;
	}
	return candidate_type;
}

ArgumentConversionInfo buildQualifiedMemberFunctionAddressArgumentConversion(
	Parser& parser,
	const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node) {
	const QualifiedMemberFunctionAddressOverloadSet address_overloads =
		tryCollectQualifiedMemberFunctionAddressOverloads(argument_node);
	if (address_overloads.qualified_identifier == nullptr ||
		address_overloads.owner == nullptr ||
		(address_overloads.direct_functions.empty() &&
			address_overloads.function_templates.empty())) {
		return ArgumentConversionInfo::no_match();
	}

	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_parameter_type = parameter_type;
	bindPublishedEntitiesInTemplateTypeArguments(canonical_parameter_type);
	bindCanonicalClassSpecializationsInFunctionSignature(
		table,
		canonical_parameter_type);
	const std::optional<TypeId> target_import = tryImportSupportedCanonical(table, canonical_parameter_type);
	if (!target_import.has_value()) {
		return ArgumentConversionInfo::no_match();
	}
	TypeId target_type = canonicalTypeWithoutReference(
		table,
		*target_import);
	target_type = stripCanonicalTopCv(table, target_type).first;
	const CanonicalTypeNode target_node = table.node(target_type);
	const bool target_is_member_pointer =
		target_node.kind == CanonicalTypeKind::MemberFunctionPointer;
	TypeId target_function{};
	if (target_is_member_pointer) {
		target_function = target_node.child;
	} else if (target_node.kind == CanonicalTypeKind::Pointer) {
		const TypeId pointee = stripCanonicalTopCv(
			table,
			target_node.child).first;
		if (table.node(pointee).kind != CanonicalTypeKind::Function) {
			return ArgumentConversionInfo::no_match();
		}
		target_function = pointee;
	} else {
		return ArgumentConversionInfo::no_match();
	}
	const TypeId target_return_type_id = table.node(target_function).child;

	const FunctionDeclarationNode* instantiated_function_template = nullptr;
	bool instantiated_return_type_was_deduced = false;
	if ((address_overloads.function_templates.size() == 1 ||
			address_overloads.qualified_identifier->has_template_arguments()) &&
		parameter_type.has_function_signature()) {
		const FunctionSignature& target_signature =
			parameter_type.function_signature();
		std::vector<TypeSpecifierNode> target_argument_types;
		for (const FunctionType& target_argument_type :
			target_signature.parameter_types()) {
			target_argument_types.push_back(
				typeSpecifierFromFunctionType(target_argument_type));
		}
		const TypeSpecifierNode target_return_type =
			typeSpecifierFromFunctionType(target_signature.return_type());
		std::optional<ASTNode> instantiated =
			parser.tryInstantiateMemberFunctionTemplateForAddress(
				*address_overloads.owner,
				*address_overloads.qualified_identifier,
				std::span<const TypeSpecifierNode>(
					target_argument_types.data(),
					target_argument_types.size()),
				target_return_type,
				target_return_type_id,
				instantiated_return_type_was_deduced);
		if (instantiated.has_value() &&
			instantiated->is<FunctionDeclarationNode>()) {
			instantiated_function_template =
				&instantiated->as<FunctionDeclarationNode>();
		}
	}

	TypeSpecifierNode selected_function_type;
	TypeSpecifierNode selected_direct_function_type;
	int matching_direct_functions = 0;
	for (const FunctionDeclarationNode* candidate : address_overloads.direct_functions) {
		if (candidate == nullptr || candidate->is_template_pattern() ||
			candidate->is_static() == target_is_member_pointer) {
			continue;
		}
		TypeSpecifierNode candidate_type = target_is_member_pointer
			? FlashCpp::ParserFunctionTypeHelpers::
				  buildMemberFunctionPointerTypeFromFunctionDeclaration(*candidate)
			: FlashCpp::ParserFunctionTypeHelpers::
				  buildFunctionPointerTypeFromFunctionDeclaration(*candidate);
		const std::optional<TypeId> candidate_import = tryImportSupportedCanonical(table, candidate_type);
		if (!candidate_import.has_value()) {
			continue;
		}
		TypeId candidate_type_id = canonicalTypeWithoutReference(
			table,
			*candidate_import);
		candidate_type_id = stripCanonicalTopCv(table, candidate_type_id).first;
		const CanonicalTypeNode candidate_node = table.node(candidate_type_id);
		TypeId candidate_function{};
		if (target_is_member_pointer) {
			if (candidate_node.kind != CanonicalTypeKind::MemberFunctionPointer) {
				continue;
			}
			candidate_function = candidate_node.child;
		} else {
			if (candidate_node.kind != CanonicalTypeKind::Pointer) {
				continue;
			}
			candidate_function = stripCanonicalTopCv(
				table,
				candidate_node.child).first;
			if (table.node(candidate_function).kind !=
				CanonicalTypeKind::Function) {
				continue;
			}
		}
		// [over.over]/2 matches the function type independently of its
		// member class; the selected member pointer is converted afterward.
		const ConversionPlan function_type_match =
			buildCanonicalStructuralConversionPlan(
				table,
				table.pointer(candidate_function),
				table.pointer(target_function));
		if (!function_type_match.is_valid) {
			continue;
		}
		selected_direct_function_type = std::move(candidate_type);
		++matching_direct_functions;
	}
	if (matching_direct_functions > 1) {
		return ArgumentConversionInfo::no_match();
	}
	if (matching_direct_functions == 1) {
		selected_function_type = std::move(selected_direct_function_type);
	} else {
		if (instantiated_function_template != nullptr) {
			std::optional<TypeSpecifierNode> candidate_type =
				tryBuildMatchingMemberAddressTemplateType(
					table,
					*instantiated_function_template,
					target_is_member_pointer,
					instantiated_return_type_was_deduced,
					target_return_type_id,
					target_function);
			if (!candidate_type.has_value()) {
				return ArgumentConversionInfo::no_match();
			}
			selected_function_type = std::move(*candidate_type);
		} else if (!address_overloads.qualified_identifier->has_template_arguments() &&
			address_overloads.function_templates.size() > 1 &&
			parameter_type.has_function_signature()) {
			const FunctionSignature& target_signature =
				parameter_type.function_signature();
			std::vector<TypeSpecifierNode> target_argument_types;
			target_argument_types.reserve(target_signature.parameter_types().size());
			for (const FunctionType& target_argument_type :
				target_signature.parameter_types()) {
				target_argument_types.push_back(
					typeSpecifierFromFunctionType(target_argument_type));
			}
			const TypeSpecifierNode target_return_type =
				typeSpecifierFromFunctionType(target_signature.return_type());
			std::optional<TypeSpecifierNode> matching_template_function_type;
			size_t matching_template_function_count = 0;
			for (const TemplateFunctionDeclarationNode* function_template :
				address_overloads.function_templates) {
				if (function_template == nullptr) {
					continue;
				}
				bool return_type_was_deduced = false;
				std::optional<ASTNode> instantiated =
					parser.tryInstantiateMemberFunctionTemplateCandidateForAddress(
						*address_overloads.owner,
						*address_overloads.qualified_identifier,
						*function_template,
						std::span<const TypeSpecifierNode>(
							target_argument_types.data(),
							target_argument_types.size()),
						target_return_type,
						target_return_type_id,
						return_type_was_deduced);
				if (!instantiated.has_value() ||
					!instantiated->is<FunctionDeclarationNode>()) {
					continue;
				}
				std::optional<TypeSpecifierNode> candidate_type =
					tryBuildMatchingMemberAddressTemplateType(
						table,
						instantiated->as<FunctionDeclarationNode>(),
						target_is_member_pointer,
						return_type_was_deduced,
						target_return_type_id,
						target_function);
				if (candidate_type.has_value()) {
					++matching_template_function_count;
					if (matching_template_function_count == 1) {
						matching_template_function_type =
							std::move(*candidate_type);
					}
				}
			}
			if (matching_template_function_count != 1 ||
				!matching_template_function_type.has_value()) {
				return ArgumentConversionInfo::no_match();
			}
			selected_function_type =
				std::move(*matching_template_function_type);
		} else {
			return ArgumentConversionInfo::no_match();
		}
	}

	const bool parameter_is_reference =
		parameter_type.is_reference() ||
		parameter_type.is_rvalue_reference() ||
		orderedDeclaratorIsReference(parameter_type);
	// The selected function type is synthesized by overload selection, so there
	// is no expression result to publish. An address of an overload set is a
	// prvalue; peel a legacy lvalue marker before the by-value projection.
	TypeSpecifierNode selected_function_value = selected_function_type;
	if (selected_function_value.is_lvalue_reference()) {
		selected_function_value.set_reference_qualifier(ReferenceQualifier::None);
	}
	const std::optional<ConversionPlan> conversion = parameter_is_reference
		? tryBuildCanonicalReferenceBindingPlan(selected_function_type, canonical_parameter_type, CanonicalReferenceBindingContext::Argument)
		: tryBuildCanonicalProjectableConversionPlan(selected_function_value, canonical_parameter_type, ValueCategory::PRValue);
	if (!conversion.has_value() || !conversion->is_valid) {
		return ArgumentConversionInfo::no_match();
	}
	return makeArgumentConversionInfoFromPlan(*conversion, parameter_type);
}

void appendQualifiedMemberFunctionAddressAssociatedTypes(
	const ASTNode* argument_node,
	std::vector<TypeSpecifierNode>& types) {
	const QualifiedMemberFunctionAddressOverloadSet address_overloads =
		tryCollectQualifiedMemberFunctionAddressOverloads(argument_node);
	for (const FunctionDeclarationNode* function : address_overloads.functions) {
		if (function == nullptr) {
			continue;
		}
		types.push_back(function->decl_node().type_specifier_node());
		for (const ASTNode& parameter : function->parameter_nodes()) {
			if (parameter.is<DeclarationNode>()) {
				types.push_back(
					parameter.as<DeclarationNode>().type_specifier_node());
			}
		}
	}
}
} // namespace

const FunctionDeclarationNode* Parser::resolveFreeFunctionAddressForTarget(
	ASTNode& argument,
	const TypeSpecifierNode& target_type) {
	if (!argument.is<ExpressionNode>()) {
		return nullptr;
	}
	auto* address = std::get_if<UnaryOperatorNode>(&argument.as<ExpressionNode>());
	if (address == nullptr || address->op() != "&" || address->is_builtin_addressof()) {
		return nullptr;
	}
	const FreeFunctionAddressOverloadSet overload_set = tryCollectFreeFunctionAddressOverloads(&argument);
	if (overload_set.direct_functions.empty()) {
		return nullptr;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const std::optional<TypeId> target_import = tryImportSupportedCanonical(table, target_type);
	if (!target_import.has_value()) {
		return nullptr;
	}
	const TypeId target = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, *target_import)).first;
	const CanonicalTypeNode target_node = table.node(target);
	if (target_node.kind != CanonicalTypeKind::Pointer ||
		table.node(stripCanonicalTopCv(table, target_node.child).first).kind != CanonicalTypeKind::Function) {
		return nullptr;
	}
	const FunctionDeclarationNode* selected = nullptr;
	std::optional<ConversionRank> best_rank;
	for (const FunctionDeclarationNode* function : overload_set.direct_functions) {
		if (function == nullptr) {
			continue;
		}
		const CanonicalTypeImport function_import = importFunctionDeclarationCanonicalType(table, *function);
		if (function_import.status != CanonicalTypeImportStatus::Supported) {
			continue;
		}
		const ConversionPlan conversion = buildCanonicalStructuralConversionPlan(table, table.pointer(function_import.type), target);
		if (!conversion.is_valid) {
			continue;
		}
		if (!best_rank.has_value() || conversion.rank < *best_rank) {
			best_rank = conversion.rank;
			selected = function;
		} else if (conversion.rank == *best_rank) {
			selected = nullptr;
		}
	}
	if (selected == nullptr) {
		return nullptr;
	}
	transaction.commit();
	address->set_resolved_addressed_function(selected);
	return selected;
}

std::optional<ASTNode> Parser::tryInstantiateMemberFunctionTemplateForAddress(
	const StructTypeInfo& owner,
	const QualifiedIdentifierNode& member_id,
	std::span<const TypeSpecifierNode> target_parameter_types,
	const TypeSpecifierNode& target_return_type,
	TypeId target_return_type_id,
	bool& return_type_deduced) {
	return_type_deduced = false;
	const std::string_view owner_name = StringTable::getStringView(owner.name);
	const std::string_view member_name =
		StringTable::getStringView(member_id.nameHandle());
	if (member_id.has_template_arguments()) {
		std::optional<TemplateArgumentVector> explicit_arguments =
			materializeConcreteCallTemplateArguments(
				member_id.template_arguments());
		if (!explicit_arguments.has_value()) {
			return std::nullopt;
		}
		return try_instantiate_member_function_template_explicit(owner_name, member_name,
			std::span<const TemplateTypeArg>(explicit_arguments->data(), explicit_arguments->size()), std::nullopt);
	}

	if (!target_return_type_id && !target_return_type.type_index().is_valid()) {
		return try_instantiate_member_function_template(owner_name, member_name, target_parameter_types, std::nullopt, nullptr);
	}

	const TemplateFunctionDeclarationNode* function_template = nullptr;
	for (const StructMemberFunction& member_function : owner.member_functions) {
		if (member_function.is_constructor || member_function.is_destructor ||
			member_function.getName() != member_id.nameHandle() ||
			!member_function.function_decl.is<TemplateFunctionDeclarationNode>()) {
			continue;
		}
		if (function_template != nullptr) {
			return try_instantiate_member_function_template(owner_name, member_name, target_parameter_types, std::nullopt, nullptr);
		}
		function_template =
			&member_function.function_decl.as<TemplateFunctionDeclarationNode>();
	}
	if (function_template == nullptr) {
		return try_instantiate_member_function_template(owner_name, member_name, target_parameter_types, std::nullopt, nullptr);
	}

	bool deduced_from_return_type = false;
	std::optional<TemplateArgumentVector> template_args =
		tryDeduceFunctionTemplateAddressArguments(
			*function_template,
			target_parameter_types,
			target_return_type,
			target_return_type_id,
			deduced_from_return_type);
	if (!template_args.has_value()) {
		return try_instantiate_member_function_template(owner_name, member_name, target_parameter_types, std::nullopt, nullptr);
	}

	FlashCpp::ScopedState guard_explicit_call_arg_types(
		current_explicit_call_arg_types_);
	current_explicit_call_arg_types_ = &target_parameter_types;
	std::optional<ASTNode> return_deduced =
		try_instantiate_member_function_template_explicit(owner_name, member_name,
			std::span<const TemplateTypeArg>(template_args->data(), template_args->size()), std::nullopt);
	if (return_deduced.has_value()) {
		return_type_deduced = deduced_from_return_type;
		return return_deduced;
	}
	return try_instantiate_member_function_template(owner_name, member_name, target_parameter_types, std::nullopt, nullptr);
}

std::optional<ASTNode>
Parser::tryInstantiateMemberFunctionTemplateCandidateForAddress(
	const StructTypeInfo& owner,
	const QualifiedIdentifierNode& member_id,
	const TemplateFunctionDeclarationNode& function_template,
	std::span<const TypeSpecifierNode> target_parameter_types,
	const TypeSpecifierNode& target_return_type,
	TypeId target_return_type_id,
	bool& return_type_deduced) {
	return_type_deduced = false;
	const std::string_view owner_name = StringTable::getStringView(owner.name);
	const std::string_view member_name =
		StringTable::getStringView(member_id.nameHandle());
	bool deduced_from_return_type = false;
	std::optional<TemplateArgumentVector> template_args;
	if (member_id.has_template_arguments()) {
		template_args = materializeConcreteCallTemplateArguments(member_id.template_arguments());
	} else {
		template_args = tryDeduceFunctionTemplateAddressArguments(
			function_template,
			target_parameter_types,
			target_return_type,
			target_return_type_id,
			deduced_from_return_type);
	}
	if (!template_args.has_value()) {
		return std::nullopt;
	}

	FlashCpp::ScopedState guard_explicit_call_arg_types(
		current_explicit_call_arg_types_);
	current_explicit_call_arg_types_ = &target_parameter_types;
	std::optional<ASTNode> instantiated = try_instantiate_member_function_template_explicit_candidate(owner_name, member_name,
		*template_args, FunctionTemplateInstantiation::Definition, &function_template, std::nullopt);
	if (instantiated.has_value()) {
		return_type_deduced = deduced_from_return_type;
	}
	return instantiated;
}

std::optional<TemplateArgumentVector>
Parser::tryDeduceFunctionTemplateAddressArguments(
	const TemplateFunctionDeclarationNode& function_template,
	std::span<const TypeSpecifierNode> target_parameter_types,
	const TypeSpecifierNode& target_return_type,
	TypeId target_return_type_id,
	bool& return_type_deduced) {
	return_type_deduced = false;
	const TemplateParameterVector& template_params =
		function_template.template_parameters();
	const FunctionDeclarationNode& function_decl =
		function_template.function_decl_node();

	NamedTemplateTypeDeductionVector return_deductions;
	NamedTemplateArgPackDeductionVector return_pack_deductions;
	const TypeSpecifierNode& pattern_return_type =
		function_decl.decl_node().type_specifier_node();
	const StringHandle direct_return_parameter =
		getStructuredTypeName(pattern_return_type);
	const TemplateParameterNode* direct_return_parameter_node = nullptr;
	for (const TemplateParameterNode& template_param : template_params) {
		if (template_param.nameHandle() == direct_return_parameter) {
			direct_return_parameter_node = &template_param;
			break;
		}
	}
	if (direct_return_parameter_node != nullptr &&
		direct_return_parameter_node->kind() == TemplateParameterKind::Type) {
		if (pattern_return_type.pointer_depth() >
			target_return_type.pointer_depth()) {
			return std::nullopt;
		}
		TemplateTypeArg deduced_return =
			TemplateTypeArg::makeTypeSpecifier(target_return_type);
		const size_t removed_pointer_depth =
			pattern_return_type.pointer_depth();
		deduced_return.pointer_depth = static_cast<uint8_t>(
			deduced_return.pointer_depth - removed_pointer_depth);
		if (!deduced_return.pointer_cv_qualifiers.empty()) {
			TemplateVector<CVQualifier, 4> remaining_pointer_qualifiers;
			for (size_t index = removed_pointer_depth;
				 index < deduced_return.pointer_cv_qualifiers.size();
				 ++index) {
				remaining_pointer_qualifiers.push_back(
					deduced_return.pointer_cv_qualifiers[index]);
			}
			deduced_return.pointer_cv_qualifiers =
				std::move(remaining_pointer_qualifiers);
		}
		const uint8_t target_cv =
			static_cast<uint8_t>(deduced_return.cv_qualifier);
		const uint8_t pattern_cv =
			static_cast<uint8_t>(pattern_return_type.cv_qualifier());
		deduced_return.cv_qualifier =
			static_cast<CVQualifier>(target_cv & ~pattern_cv);
		if (pattern_return_type.reference_qualifier() !=
			ReferenceQualifier::None) {
			if (pattern_return_type.reference_qualifier() ==
					ReferenceQualifier::LValueReference &&
				target_return_type.reference_qualifier() !=
					ReferenceQualifier::LValueReference) {
				return std::nullopt;
			}
			if (pattern_return_type.reference_qualifier() ==
					ReferenceQualifier::RValueReference &&
				target_return_type.reference_qualifier() ==
					ReferenceQualifier::LValueReference) {
				deduced_return.ref_qualifier =
					ReferenceQualifier::LValueReference;
			} else if (pattern_return_type.reference_qualifier() ==
				   target_return_type.reference_qualifier()) {
				deduced_return.ref_qualifier = ReferenceQualifier::None;
			} else {
				return std::nullopt;
			}
		}
		return_deductions.push_back(NamedTemplateTypeDeduction{
			direct_return_parameter,
			std::move(deduced_return)});
	} else {
		bool used_canonical_return_deduction = false;
		if (function_template.has_template_decl_id() && target_return_type_id) {
			CanonicalTypeTable& canonical_types =
				requireFrontendContext().canonicalTypes();
			CanonicalTypeTransaction transaction(canonical_types);
			TypeSpecifierNode canonical_pattern_return = pattern_return_type;
			TypeSpecifierNode canonical_target_return = target_return_type;
			tryBindPublishedTypeEntity(canonical_pattern_return);
			tryBindPublishedTypeEntity(canonical_target_return);
			const CanonicalTypeImport pattern_return_import =
				importCanonicalType(canonical_types, canonical_pattern_return);
			if (pattern_return_import.status ==
				CanonicalTypeImportStatus::Supported) {
				const std::span<const TypeId> no_parameters;
				const TypeId pattern_return_function = canonical_types.function(
					pattern_return_import.type,
					no_parameters,
					false,
					CVQualifier::None,
					ReferenceQualifier::None,
					false,
					CanonicalCallingConvention::Default,
					CanonicalDllLinkage::None,
					ExprId{});
				const TypeId target_return_function = canonical_types.function(
					target_return_type_id,
					no_parameters,
					false,
					CVQualifier::None,
					ReferenceQualifier::None,
					false,
					CanonicalCallingConvention::Default,
					CanonicalDllLinkage::None,
					ExprId{});
				const CanonicalTemplateTypeDeduction canonical_deduction =
					deduceCanonicalFunctionTemplateType(
						canonical_types,
						pattern_return_function,
						target_return_function,
						function_template.template_decl_id());
				if (canonical_deduction.status ==
						CanonicalTemplateDeductionStatus::Match &&
					!canonical_deduction.bindings.empty()) {
					NamedTemplateTypeDeductionVector materialized_deductions;
					materialized_deductions.reserve(
						canonical_deduction.bindings.size());
					bool all_bindings_materialized = true;
					for (const CanonicalTemplateTypeBinding& binding :
						 canonical_deduction.bindings) {
						if (binding.parameter_index >= template_params.size()) {
							all_bindings_materialized = false;
							break;
						}
						const TemplateParameterNode& parameter =
							template_params[binding.parameter_index];
						if (parameter.kind() != TemplateParameterKind::Type ||
							parameter.is_variadic()) {
							all_bindings_materialized = false;
							break;
						}
						const std::optional<TemplateTypeArg> argument =
							tryMaterializeCanonicalTemplateTypeBinding(
								canonical_types,
								canonical_target_return,
								target_return_type_id,
								binding.argument);
						if (!argument.has_value()) {
							all_bindings_materialized = false;
							break;
						}
						materialized_deductions.push_back(
							NamedTemplateTypeDeduction{
								parameter.nameHandle(),
								*argument});
					}
					if (all_bindings_materialized) {
						return_deductions = std::move(materialized_deductions);
						transaction.commit();
						used_canonical_return_deduction = true;
					}
				}
			}
		}
		if (!used_canonical_return_deduction) {
			const std::optional<bool> nested_deduction =
				preDeduceTemplateArgsFromMatchingTypes(
					pattern_return_type,
					target_return_type,
					std::span<const TemplateParameterNode>(
						template_params.data(),
						template_params.size()),
					return_deductions,
					return_pack_deductions,
					0);
			if (!nested_deduction.has_value()) {
				return std::nullopt;
			}
		}
	}
	return_type_deduced = !return_deductions.empty();
	if (!functionTemplateAcceptsCallArgumentCount(
			function_decl,
			target_parameter_types.size())) {
		return std::nullopt;
	}

	std::optional<CallArgDeductionInfo> deduction_info =
		buildDeductionMapFromCallArgs(
			template_params,
			function_decl,
			target_parameter_types,
			0,
			std::span<const NamedTemplateTypeDeduction>{});
	if (!deduction_info.has_value()) {
		return std::nullopt;
	}
	for (const NamedTemplateTypeDeduction& return_deduction : return_deductions) {
		auto [position, inserted] = deduction_info->param_name_to_arg.emplace(
			return_deduction.name,
			return_deduction.argument);
		if (!inserted && !(position->second == return_deduction.argument)) {
			return std::nullopt;
		}
	}
	for (NamedTemplateArgPackDeduction& pack_deduction :
		 return_pack_deductions) {
		auto existing = deduction_info->param_name_to_pack_args.find(
			pack_deduction.name);
		if (existing != deduction_info->param_name_to_pack_args.end()) {
			if (existing->second != pack_deduction.arguments) {
				return std::nullopt;
			}
			continue;
		}
		deduction_info->param_name_to_pack_args.emplace(
			pack_deduction.name,
			std::move(pack_deduction.arguments));
	}
	return deduceTemplateArgsFromCall(
		template_params,
		target_parameter_types,
		*deduction_info,
		deduction_info->function_pack_call_arg_start,
		0,
		function_decl.namespace_handle());
}

std::optional<ASTNode> Parser::tryInstantiateFreeFunctionTemplateForAddress(
	const TemplateFunctionDeclarationNode& function_template,
	std::span<const TypeSpecifierNode> target_parameter_types,
	const TypeSpecifierNode& target_return_type,
	TypeId target_return_type_id) {
	bool return_type_deduced = false;
	std::optional<TemplateArgumentVector> template_arguments =
		tryDeduceFunctionTemplateAddressArguments(
			function_template,
			target_parameter_types,
			target_return_type,
			target_return_type_id,
			return_type_deduced);
	if (!template_arguments.has_value()) {
		return std::nullopt;
	}

	const FunctionDeclarationNode& pattern_function =
		function_template.function_decl_node();
	const std::string_view simple_name =
		pattern_function.decl_node().identifier_token().value();
	std::string_view qualified_name = simple_name;
	const NamespaceHandle namespace_handle =
		pattern_function.namespace_handle();
	if (namespace_handle.isValid() && !namespace_handle.isGlobal()) {
		qualified_name = StringBuilder()
						.append(gNamespaceRegistry.getQualifiedName(namespace_handle))
						.append("::"sv)
						.append(simple_name)
						.commit();
	}
	std::optional<ASTNode> instantiated =
		try_instantiate_template_explicit(
			qualified_name,
			std::span<const TemplateTypeArg>(
				template_arguments->data(),
				template_arguments->size()),
			target_parameter_types);
	if (!instantiated.has_value() && qualified_name != simple_name) {
		instantiated = try_instantiate_template_explicit(
			simple_name,
			std::span<const TemplateTypeArg>(
				template_arguments->data(),
				template_arguments->size()),
			target_parameter_types);
	}
	return get_function_decl_node(instantiated) != nullptr
		? instantiated
		: std::nullopt;
}

bool Parser::expressionReferencesKnownEmptyFunctionParameterPack(
	const ASTNode& expression) const {
	return AstTraversal::visitASTUntil(
		expression,
		[&](const ASTNode& node) {
			if (!node.is<IdentifierNode>()) {
				return false;
			}
			const std::string_view identifier_name =
				node.as<IdentifierNode>().name();
			return std::any_of(
				pack_param_info_.begin(),
				pack_param_info_.end(),
				[&](const PackParamInfo& pack_info) {
					return pack_info.pack_size == 0 &&
						identifier_name == pack_info.original_name;
				});
		});
}

namespace {
bool expressionYieldsOrdinaryCallLValue(const ExpressionNode& arg_expr) {
	return std::visit([](const auto& inner) -> bool {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			return inner.op() == "*" || inner.op() == "++" || inner.op() == "--";
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			return true;
		} else {
			return false;
		}
	},
					  arg_expr);
}

void applyOrdinaryCallLValueReference(
	const ASTNode& arg_node,
	TypeSpecifierNode& arg_type_node) {
	if (!arg_node.is<ExpressionNode>()) {
		return;
	}
	if (expressionYieldsOrdinaryCallLValue(arg_node.as<ExpressionNode>())) {
		arg_type_node.set_reference_qualifier(ReferenceQualifier::LValueReference);
	}
}

bool explicitTemplateArgsRequireDeferredInstantiation(const TemplateArgumentVector& template_args) {
	return std::any_of(template_args.begin(), template_args.end(), [](const TemplateTypeArg& arg) {
		return arg.is_pack || templateArgIsStructurallyDependent(arg);
	});
}

bool isNestedOwnerExtension(
	std::string_view owner_name,
	std::string_view resolved_owner_name) {
	return resolved_owner_name.size() > owner_name.size() + 2 &&
		resolved_owner_name.ends_with(owner_name) &&
		resolved_owner_name.substr(
			resolved_owner_name.size() - owner_name.size() - 2,
			2) == "::";
}

struct ExpressionDependentMemberSegmentInfo {
	StringHandle name;
	bool has_template_keyword = false;
	std::optional<TemplateArgInfoVector> template_args;
};

TypeInfo::DependentQualifiedNameRecord makeExpressionDependentQualifiedNameRecord(
	StringHandle owner_name,
	TypeIndex owner_type,
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
	TemplateArgInfoVector owner_template_arguments,
	std::span<const StringHandle> member_names) {
	TypeInfo::DependentQualifiedNameRecord record;
	record.owner_kind = owner_kind;
	record.owner_name = owner_name;
	record.owner_type = owner_type;
	record.owner_template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(std::move(owner_template_arguments));
	record.names_current_instantiation =
		owner_kind == TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
	for (StringHandle member_name : member_names) {
		TypeInfo::DependentQualifiedNameRecord::Member member;
		member.name = member_name;
		record.member_chain.push_back(std::move(member));
	}
	return record;
}

TypeInfo::DependentQualifiedNameRecord makeExpressionDependentQualifiedNameRecord(
	StringHandle owner_name,
	TypeIndex owner_type,
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
	TemplateArgInfoVector owner_template_arguments,
	std::span<const ExpressionDependentMemberSegmentInfo> member_segments) {
	TypeInfo::DependentQualifiedNameRecord record;
	record.owner_kind = owner_kind;
	record.owner_name = owner_name;
	record.owner_type = owner_type;
	record.owner_template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(std::move(owner_template_arguments));
	record.names_current_instantiation =
		owner_kind == TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
	for (const ExpressionDependentMemberSegmentInfo& segment_info : member_segments) {
		TypeInfo::DependentQualifiedNameRecord::Member member;
		member.name = segment_info.name;
		member.has_template_keyword = segment_info.has_template_keyword;
		if (segment_info.template_args.has_value()) {
			member.template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(*segment_info.template_args);
			member.has_template_arguments = true;
		}
		record.member_chain.push_back(std::move(member));
	}
	return record;
}

TypeIndex lookupRecordedDependentOwnerType(StringHandle owner_handle) {
	if (!owner_handle.isValid()) {
		return {};
	}
	auto owner_it = getTypesByNameMap().find(owner_handle);
	if (owner_it == getTypesByNameMap().end() || owner_it->second == nullptr) {
		return {};
	}
	return owner_it->second->registeredTypeIndex();
}

NamespaceHandle rebindConcreteQualifiedExpressionOwner(
	std::span<const StringType<32>> owner_components,
	NamespaceHandle original_owner) {
	if (owner_components.size() != 1) {
		return original_owner;
	}
	StringHandle owner_handle = StringTable::getOrInternStringHandle(
		owner_components.front().c_str());
	const TypeInfo* owner_type = lookupTypeInCurrentContext(owner_handle);
	if (owner_type == nullptr || !owner_type->isTypeAlias()) {
		return original_owner;
	}
	ResolvedAliasTypeInfo resolved_owner = resolveAliasTypeInfo(
		owner_type->registeredTypeIndex().withCategory(owner_type->typeEnum()));
	const TypeInfo* concrete_owner = resolved_owner.terminal_type_info;
	if (concrete_owner == nullptr && resolved_owner.type_index.is_valid()) {
		concrete_owner = tryGetTypeInfo(resolved_owner.type_index);
	}
	const bool owner_has_dependent_template_args =
		concrete_owner != nullptr &&
		std::any_of(
			concrete_owner->templateArgs().begin(),
			concrete_owner->templateArgs().end(),
			[](const TypeInfo::TemplateArgInfo& arg) {
				return templateArgInfoContainsDependentPlaceholder(arg);
			});
	if (concrete_owner == nullptr || !concrete_owner->name().isValid() ||
		concrete_owner->isDependentPlaceholder() ||
		owner_has_dependent_template_args) {
		return original_owner;
	}
	return gNamespaceRegistry.getOrCreateNamespace(
		NamespaceRegistry::GLOBAL_NAMESPACE,
		concrete_owner->name());
}

void appendDependentTemplateArgSpelling(
	StringBuilder& builder,
	const TypeInfo::TemplateArgInfo& template_arg) {
	if (template_arg.is_template_template_arg) {
		if (template_arg.template_name.isValid()) {
			builder.append(StringTable::getStringView(template_arg.template_name));
		} else {
			builder.append("template");
		}
		return;
	}
	if (template_arg.dependent_name.isValid()) {
		builder.append(StringTable::getStringView(template_arg.dependent_name));
		return;
	}
	if (template_arg.is_value) {
		std::visit(
			[&](const auto& value) {
				using ValueType = std::decay_t<decltype(value)>;
				if constexpr (std::is_same_v<ValueType, int64_t>) {
					builder.append(value);
				} else if constexpr (std::is_same_v<ValueType, double>) {
					char buffer[64];
					auto [end_ptr, err] = std::to_chars(
						std::begin(buffer),
						std::end(buffer),
						value);
					if (err == std::errc{}) {
						builder.append(std::string_view(
							buffer,
							static_cast<size_t>(end_ptr - buffer)));
					}
				} else if constexpr (std::is_same_v<ValueType, StringHandle>) {
					if (value.isValid()) {
						builder.append(StringTable::getStringView(value));
					} else {
						builder.append("0");
					}
				}
			},
			template_arg.value);
		return;
	}
	if (template_arg.type_index.is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(template_arg.type_index)) {
			builder.append(StringTable::getStringView(type_info->name()));
			return;
		}
	}
	builder.append("auto");
}

std::string_view buildDependentQualifiedCallName(
	std::string_view owner_name,
	std::span<const ExpressionDependentMemberSegmentInfo> member_segments) {
	StringBuilder qualified_name_builder;
	qualified_name_builder.append(owner_name);
	for (const ExpressionDependentMemberSegmentInfo& member_segment : member_segments) {
		qualified_name_builder.append("::");
		qualified_name_builder.append(StringTable::getStringView(member_segment.name));
		if (member_segment.template_args.has_value() &&
			!member_segment.template_args->empty()) {
			qualified_name_builder.append("<");
			bool is_first = true;
			for (const TypeInfo::TemplateArgInfo& template_arg : *member_segment.template_args) {
				if (!is_first) {
					qualified_name_builder.append(", ");
				}
				appendDependentTemplateArgSpelling(qualified_name_builder, template_arg);
				is_first = false;
			}
			qualified_name_builder.append(">");
		}
	}
	return qualified_name_builder.commit();
}

std::string_view buildDependentQualifiedLookupName(
	std::string_view owner_name,
	std::span<const ExpressionDependentMemberSegmentInfo> member_segments) {
	StringBuilder qualified_name_builder;
	qualified_name_builder.append(owner_name);
	for (const ExpressionDependentMemberSegmentInfo& member_segment : member_segments) {
		qualified_name_builder.append("::");
		qualified_name_builder.append(StringTable::getStringView(member_segment.name));
	}
	return qualified_name_builder.commit();
}

const std::vector<ASTNode>* lookupDeferredQualifiedMemberTemplateOverloads(
	std::string_view owner_name,
	std::span<const ExpressionDependentMemberSegmentInfo> member_segments) {
	if (owner_name.empty() || member_segments.empty()) {
		return nullptr;
	}
	const std::string_view qualified_lookup_name =
		buildDependentQualifiedLookupName(owner_name, member_segments);
	return gTemplateRegistry.lookupAllTemplates(qualified_lookup_name);
}

template <typename LookupRecordT>
void initializeCallLookupRecordCommon(
	LookupRecordT& record,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token) {
	if (definition_context != nullptr && definition_context->is_valid()) {
		record.definition_context = *definition_context;
	}
	record.callee_name = callee_token.handle();
}

void setDefinitionBoundFunction(
	DependentUnqualifiedCallLookupRecord& record,
	const FunctionDeclarationNode* definition_bound_function) {
	if (definition_bound_function == nullptr) {
		return;
	}
	record.definition_bound_function = definition_bound_function;
	if (definition_bound_function->has_mangled_name()) {
		record.definition_bound_mangled_name =
			StringTable::getOrInternStringHandle(
				definition_bound_function->mangled_name());
	}
}

void attachResolvedOrdinaryDirectCallMetadata(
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

	if (qualified_name_override.has_value() && !qualified_name_override->empty()) {
		setCallQualifiedName(call_expr, *qualified_name_override);
	} else if (std::optional<std::string_view> member_qualified_name =
				   tryBuildQualifiedCallNameOverride(func_decl);
			   member_qualified_name.has_value()) {
		setCallQualifiedName(
			call_expr,
			*member_qualified_name);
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

void attachDeferredOrdinaryDirectCallHints(
	ExpressionNode& call_expr,
	const FunctionDeclarationNode& func_decl,
	std::optional<std::string_view> qualified_name_override) {
	if (qualified_name_override.has_value() && !qualified_name_override->empty()) {
		setCallQualifiedName(call_expr, *qualified_name_override);
	} else if (std::optional<std::string_view> member_qualified_name =
				   tryBuildQualifiedCallNameOverride(func_decl);
			   member_qualified_name.has_value()) {
		setCallQualifiedName(
			call_expr,
			*member_qualified_name);
	}
	setCallParserReturnTypeHint(
		call_expr,
		func_decl.decl_node().type_specifier_node());
}

void attachResolvedOrdinaryDirectCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl,
	bool ordinary_lookup_included,
	bool argument_dependent_lookup_included) {
	attachResolvedOrdinaryDirectCallMetadata(
		call_expr,
		definition_context,
		callee_token,
		arg_types,
		has_deferred_template_call_args,
		func_decl,
		ordinary_lookup_included,
		argument_dependent_lookup_included,
		std::nullopt);
}

void attachResolvedQualifiedDirectCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl,
	std::string_view qualified_name) {
	attachResolvedOrdinaryDirectCallMetadata(
		call_expr,
		definition_context,
		callee_token,
		arg_types,
		has_deferred_template_call_args,
		func_decl,
		true,
		false,
		qualified_name);
}

void attachDeferredQualifiedDirectCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::string_view qualified_name,
	const void* definition_bound_template_declaration) {
	setCallQualifiedName(call_expr, qualified_name);
	if (std::optional<FunctionCallDefinitionLookupRecord> record =
			tryBuildDeferredFunctionCallDefinitionLookupRecord(
				definition_context,
				callee_token,
				true,
				false);
		record.has_value()) {
		record->definition_bound_template_declaration =
			definition_bound_template_declaration;
		setCallDefinitionLookupRecord(call_expr, *record);
	}
}

void attachResolvedReceiverDirectCallMetadata(
	ExpressionNode& call_expr,
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	std::span<const TypeSpecifierNode> arg_types,
	bool has_deferred_template_call_args,
	const FunctionDeclarationNode& func_decl,
	std::string_view receiver_owner_fallback) {
	std::string_view qualified_owner = func_decl.parent_struct_name();
	if (qualified_owner.empty()) {
		qualified_owner = receiver_owner_fallback;
	}
	attachResolvedOrdinaryDirectCallMetadata(
		call_expr,
		definition_context,
		callee_token,
		arg_types,
		has_deferred_template_call_args,
		func_decl,
		true,
		false,
		tryBuildQualifiedCallNameOverride(
			qualified_owner,
			func_decl.decl_node().identifier_token().value()));
}

std::optional<DependentUnqualifiedCallLookupRecord> makeDependentUnqualifiedCallLookupRecord(
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	bool argument_dependent_lookup_included,
	const FunctionDeclarationNode* definition_bound_function) {
	if (callee_token.type() != Token::Type::Identifier) {
		return std::nullopt;
	}

	DependentUnqualifiedCallLookupRecord record;
	initializeCallLookupRecordCommon(record, definition_context, callee_token);
	record.argument_dependent_lookup_included = argument_dependent_lookup_included;
	setDefinitionBoundFunction(record, definition_bound_function);
	return record;
}

std::optional<DependentUnqualifiedCallLookupRecord> makeDependentUnqualifiedCallLookupRecordFromResolvedDecl(
	const TemplateDefinitionLookupContext* definition_context,
	const Token& callee_token,
	bool argument_dependent_lookup_included,
	const ASTNode& resolved_decl) {
	if (const FunctionDeclarationNode* definition_bound_function =
			FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(resolved_decl);
		definition_bound_function != nullptr) {
		return makeDependentUnqualifiedCallLookupRecord(
			definition_context,
			callee_token,
			argument_dependent_lookup_included,
			definition_bound_function);
	}
	return makeDependentUnqualifiedCallLookupRecord(
		definition_context,
		callee_token,
		argument_dependent_lookup_included,
		nullptr);
}

void appendUniqueOverloads(std::vector<ASTNode>& target, std::span<const ASTNode> source) {
	std::unordered_set<const void*> seen;
	seen.reserve(target.size() + source.size());
	for (const ASTNode& existing : target) {
		if (const void* ptr = existing.raw_pointer(); ptr != nullptr) {
			seen.insert(ptr);
		}
	}
	for (const ASTNode& candidate : source) {
		const void* ptr = candidate.raw_pointer();
		if (ptr != nullptr && !seen.insert(ptr).second) {
			continue;
		}
		target.push_back(candidate);
	}
}

std::vector<ASTNode> lookupDefinitionContextOrdinaryCandidates(
	const TemplateDefinitionLookupContext& definition_context,
	StringHandle name) {
	if (!definition_context.is_valid() || !name.isValid()) {
		return {};
	}
	return gSymbolTable.lookup_all_in_namespace_chain(definition_context.definition_namespace, name);
}

}

std::optional<ASTNode> Parser::tryInstantiateAdlTemplateCandidates(
	StringHandle callee_name,
	bool argument_dependent_lookup_included,
	std::span<const TypeSpecifierNode> arg_types,
	std::span<const ASTNode> overload_candidates) {
	if (!argument_dependent_lookup_included ||
		!callee_name.isValid() ||
		arg_types.empty() ||
		isTemplateInstantiationLimitTripped()) {
		return std::nullopt;
	}

	std::unordered_set<NamespaceHandle> adl_template_namespaces;
	const std::unordered_set<NamespaceHandle> eligible_namespaces =
		gSymbolTable.get_adl_eligible_namespaces(arg_types);
	for (NamespaceHandle ns : eligible_namespaces) {
		if (!ns.isValid() || ns.isGlobal()) {
			continue;
		}
		adl_template_namespaces.insert(ns);
	}
	for (const ASTNode& candidate : overload_candidates) {
		const FunctionDeclarationNode* candidate_function = get_function_decl_node(candidate);
		if (candidate_function == nullptr) {
			continue;
		}
		NamespaceHandle ns = candidate_function->namespace_handle();
		if (!ns.isValid() || ns.isGlobal()) {
			continue;
		}
		adl_template_namespaces.insert(ns);
	}

	if (adl_template_namespaces.empty()) {
		return std::nullopt;
	}

	// ADL completes dependent lookup at the point of instantiation. Do not let
	// the caller template's definition-time ordinary-lookup cutoff hide an ADL
	// function template found in an associated namespace.
	ScopedDefinitionLookupContext adl_lookup_context(
		current_template_definition_lookup_context_,
		nullptr);

	std::vector<NamespaceHandle> ordered_namespaces(
		adl_template_namespaces.begin(),
		adl_template_namespaces.end());
	std::sort(ordered_namespaces.begin(), ordered_namespaces.end());

	for (NamespaceHandle ns : ordered_namespaces) {
		StringHandle qualified_name =
			gNamespaceRegistry.buildQualifiedIdentifier(ns, callee_name);
		if (!qualified_name.isValid()) {
			continue;
		}
		if (std::optional<ASTNode> instantiated =
				try_instantiate_template(
					StringTable::getStringView(qualified_name),
					arg_types);
			instantiated.has_value()) {
			return instantiated;
		}
	}

	std::unordered_set<StringHandle> attempted_names;
	for (NamespaceHandle ns : ordered_namespaces) {
		StringHandle qualified_name =
			gNamespaceRegistry.buildQualifiedIdentifier(ns, callee_name);
		if (qualified_name.isValid()) {
			attempted_names.insert(qualified_name);
		}
	}

	for (const TypeSpecifierNode& arg_type : arg_types) {
		const TypeInfo* type_info = tryGetTypeInfo(arg_type.type_index());
		if (type_info == nullptr) {
			continue;
		}
		const NamespaceHandle type_namespace = type_info->namespaceHandle();
		if (type_namespace.isValid() && !type_namespace.isGlobal()) {
			StringHandle qualified_name =
				gNamespaceRegistry.buildQualifiedIdentifier(type_namespace, callee_name);
			if (qualified_name.isValid() &&
				attempted_names.insert(qualified_name).second) {
				if (std::optional<ASTNode> instantiated =
						try_instantiate_template(
							StringTable::getStringView(qualified_name),
							arg_types);
					instantiated.has_value()) {
					return instantiated;
				}
			}
		}
		const std::string_view type_name = StringTable::getStringView(type_info->name());
		const size_t scope_pos = type_name.rfind("::");
		if (scope_pos == std::string_view::npos || scope_pos == 0) {
			continue;
		}
		StringHandle qualified_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(type_name.substr(0, scope_pos))
				.append("::")
				.append(StringTable::getStringView(callee_name))
				.commit());
		if (!qualified_name.isValid() ||
			!attempted_names.insert(qualified_name).second) {
			continue;
		}
		if (std::optional<ASTNode> instantiated =
				try_instantiate_template(
					StringTable::getStringView(qualified_name),
					arg_types);
			instantiated.has_value()) {
			return instantiated;
		}
	}

	return std::nullopt;
}

std::optional<ASTNode> Parser::resolveDependentUnqualifiedCallAtPointOfInstantiation(
	const DependentUnqualifiedCallLookupRecord& record,
	const ChunkedVector<ASTNode>& arguments,
	std::span<const TypeSpecifierNode> arg_types) {
	if (!record.callee_name.isValid()) {
		return std::nullopt;
	}
	for (const TypeSpecifierNode& arg_type : arg_types) {
		if (typeSpecStillUsesDependentPlaceholder(arg_type)) {
			FLASH_LOG_FORMAT(
				Templates,
				Trace,
				"Deferring dependent unqualified call '{}' until substitution",
				record.callee_name.view());
			return std::nullopt;
		}
	}

	ScopedDefinitionLookupContext ctx_scope(
		current_template_definition_lookup_context_,
		record.definition_context.is_valid() ? &record.definition_context : nullptr);

	std::vector<ASTNode> all_overloads;
	if (record.definition_bound_function != nullptr) {
		all_overloads.emplace_back(record.definition_bound_function);
	} else if (record.definition_context.is_valid()) {
		all_overloads = lookupDefinitionContextOrdinaryCandidates(
			record.definition_context,
			record.callee_name);
	}
	if (all_overloads.empty()) {
		all_overloads =
			gSymbolTable.lookup_all(StringTable::getStringView(record.callee_name));
	}
	for (ASTNode& overload : all_overloads) {
		if (const FunctionDeclarationNode* function_decl =
				FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(overload);
			function_decl != nullptr) {
			overload = ASTNode(function_decl);
		}
	}
	filterPhase1OrdinaryFunctionOverloads(all_overloads);
	bool has_conflicting_return_deduction = false;
	const QualifiedIdentifierNode* conflicting_member_address = nullptr;
	auto build_argument_conversion = [this,
								  &has_conflicting_return_deduction,
								  &conflicting_member_address](
		const TypeSpecifierNode& argument_type,
		const TypeSpecifierNode& parameter_type,
		const ASTNode* argument_node) {
		const QualifiedIdentifierNode* member_address =
			tryGetQualifiedMemberFunctionAddress(argument_node);
		const QualifiedMemberFunctionAddressOverloadSet address_overloads =
			member_address != nullptr
				? tryCollectQualifiedMemberFunctionAddressOverloads(argument_node)
				: QualifiedMemberFunctionAddressOverloadSet{};
		if (argument_type.category() == TypeCategory::Invalid ||
			(member_address != nullptr &&
			 !address_overloads.function_templates.empty())) {
			if (member_address != nullptr &&
				address_overloads.function_templates.size() == 1 &&
				parameter_type.has_function_signature()) {
				const TemplateFunctionDeclarationNode& function_template =
					*address_overloads.function_templates.front();
				const FunctionDeclarationNode& function_decl =
					function_template.function_decl_node();
				const StringHandle direct_return_parameter = getStructuredTypeName(
					function_decl.decl_node().type_specifier_node());
				const bool return_is_member_template_parameter = std::any_of(
					function_template.template_parameters().begin(),
					function_template.template_parameters().end(),
					[&](const TemplateParameterNode& template_parameter) {
						return template_parameter.nameHandle() == direct_return_parameter &&
							template_parameter.kind() == TemplateParameterKind::Type;
					});
				if (return_is_member_template_parameter) {
					CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
					const CanonicalTypeImport target_import =
						importCanonicalType(table, parameter_type);
					if (target_import.status == CanonicalTypeImportStatus::Supported) {
						TypeId target_id = canonicalTypeWithoutReference(
							table,
							target_import.type);
						target_id = stripCanonicalTopCv(table, target_id).first;
						if (table.node(target_id).kind ==
							CanonicalTypeKind::MemberFunctionPointer) {
							const FunctionSignature& target_signature =
								parameter_type.function_signature();
							std::vector<TypeSpecifierNode> target_argument_types;
							for (const FunctionType& target_argument_type :
								target_signature.parameter_types()) {
								target_argument_types.push_back(
									typeSpecifierFromFunctionType(target_argument_type));
							}
							const TypeSpecifierNode target_return_type =
								typeSpecifierFromFunctionType(target_signature.return_type());
							bool return_type_deduced = false;
							const TypeId target_function =
								table.node(target_id).child;
							const TypeId target_return_type_id =
								table.node(target_function).child;
							if (!tryDeduceFunctionTemplateAddressArguments(
									function_template,
									target_argument_types,
									target_return_type,
									target_return_type_id,
									return_type_deduced)
								.has_value()) {
								has_conflicting_return_deduction = true;
								conflicting_member_address = member_address;
							}
						}
					}
				}
			}
			return buildQualifiedMemberFunctionAddressArgumentConversion(
				*this,
				parameter_type,
				argument_node);
		}
		return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
	};

	std::vector<TypeSpecifierNode> adl_argument_types;
	if (record.argument_dependent_lookup_included) {
		for (size_t index = 0; index < arg_types.size(); ++index) {
			if (arg_types[index].category() != TypeCategory::Invalid) {
				adl_argument_types.push_back(arg_types[index]);
				continue;
			}
			const ASTNode* argument_node =
				getOverloadArgumentNodeOrNull(arguments, index);
			appendQualifiedMemberFunctionAddressAssociatedTypes(
				argument_node,
				adl_argument_types);
		}
	}
	if (record.argument_dependent_lookup_included && !arg_types.empty()) {
		// At the point of instantiation ADL also sees namespace-scope declarations
		// that postdate the template definition. The ordinary candidates above are
		// already cut at the definition location, so collect the full associated
		// namespace set here rather than only hidden friends.
		std::vector<ASTNode> adl_candidates =
			gSymbolTable.lookup_adl(
				StringTable::getStringView(record.callee_name),
				adl_argument_types);
		appendUniqueOverloads(all_overloads, adl_candidates);
	}

	if (!all_overloads.empty()) {
		OverloadResolutionResult resolution =
			resolve_overload_with_argument_nodes_using_conversion(
				all_overloads,
				arg_types,
				arguments,
				build_argument_conversion);
		if (resolution.is_ambiguous) {
			return std::nullopt;
		}
		if (resolution.has_match &&
			resolution.selected_overload != nullptr) {
			return *resolution.selected_overload;
		}
	}

	if (std::optional<ASTNode> adl_template_instantiated =
			tryInstantiateAdlTemplateCandidates(
				record.callee_name,
				record.argument_dependent_lookup_included,
				arg_types,
				all_overloads);
		adl_template_instantiated.has_value()) {
		return adl_template_instantiated;
	}

	if (std::optional<ASTNode> instantiated =
			tryInstantiateFunctionTemplateFromArgTypes(
				{},
				StringTable::getStringView(record.callee_name),
				arg_types);
		instantiated.has_value()) {
		return instantiated;
	}

	if (has_conflicting_return_deduction &&
		conflicting_member_address != nullptr) {
		const std::string message = std::string(StringBuilder()
			.append("No matching function for call to '")
			.append(record.callee_name.view())
			.append("'")
			.commit());
		DiagnosticEngine& diagnostics_engine = context_.diagnostics();
		const uint32_t diagnostic_index = diagnostics_engine.report(
			DiagnosticId::NoViableFunctionCall,
			DiagnosticSeverity::Error,
			lexer_.getSourceLocation(
				conflicting_member_address->identifier_token()),
			message,
			{});
		throw CompileError::fromStructuredDiagnostic(diagnostics_engine, diagnostic_index);
	}

	return std::nullopt;
}

std::optional<ASTNode> Parser::resolveDefinitionBoundOrdinaryCall(
	const FunctionCallDefinitionLookupRecord& record,
	std::span<const TypeSpecifierNode> arg_types, const ChunkedVector<ASTNode>& arguments) {
	if (!record.callee_name.isValid()) {
		return std::nullopt;
	}

	ScopedDefinitionLookupContext ctx_scope(
		current_template_definition_lookup_context_,
		record.definition_context.is_valid() ? &record.definition_context : nullptr);

	std::vector<ASTNode> all_overloads =
		gSymbolTable.lookup_all(StringTable::getStringView(record.callee_name));
	filterPhase1OrdinaryFunctionOverloads(all_overloads);
	if (record.argument_dependent_lookup_included && !arg_types.empty()) {
		std::vector<ASTNode> adl_candidates =
			gSymbolTable.lookup_adl_only(
				StringTable::getStringView(record.callee_name),
				arg_types);
		appendUniqueOverloads(all_overloads, adl_candidates);
	}

	if (all_overloads.empty()) {
		return std::nullopt;
	}

	const auto resolution = resolveParserOverloadWithArgumentNodes(*this, all_overloads, arg_types, arguments);
	if (resolution.is_ambiguous ||
		!resolution.has_match ||
		resolution.selected_overload == nullptr) {
		return std::nullopt;
	}
	return *resolution.selected_overload;
}

std::optional<ASTNode> Parser::resolveDefinitionBoundQualifiedTemplateCall(
	const FunctionCallDefinitionLookupRecord& record,
	std::string_view qualified_name,
	std::span<const ASTNode> template_argument_nodes,
	const ChunkedVector<ASTNode>& arguments,
	std::span<const TypeSpecifierNode> arg_types) {
	ScopedDefinitionLookupContext ctx_scope(
		current_template_definition_lookup_context_,
		record.definition_context.is_valid() ? &record.definition_context : nullptr);
	FlashCpp::ScopedState guard_preferred_definition_bound_template(
		preferred_definition_bound_template_declaration_);
	preferred_definition_bound_template_declaration_ =
		record.definition_bound_template_declaration;
	return resolveDeferredQualifiedTemplateCall(
		qualified_name,
		template_argument_nodes,
		arguments,
		arg_types);
}

std::optional<TemplateArgumentVector> Parser::materializeConcreteCallTemplateArguments(
	std::span<const ASTNode> template_argument_nodes) {
	TemplateArgumentVector concrete_args;
	concrete_args.reserve(template_argument_nodes.size());

	for (const ASTNode& template_arg_node : template_argument_nodes) {
		if (template_arg_node.is<TypeSpecifierNode>()) {
			TemplateTypeArg template_arg(template_arg_node.as<TypeSpecifierNode>());
			if (template_arg.is_dependent) {
				return std::nullopt;
			}
			concrete_args.push_back(std::move(template_arg));
			continue;
		}

		if (!template_arg_node.is<ExpressionNode>()) {
			return std::nullopt;
		}

		std::optional<ConstantValue> constant_value =
			tryEvaluateConstantExpression(template_arg_node, ConstantEvaluationMode::Speculative);
		if (!constant_value.has_value()) {
			return std::nullopt;
		}

		TemplateTypeArg template_arg =
			constant_value->type_index.is_valid()
				? TemplateTypeArg::makeValue(
					constant_value->value,
					constant_value->type_index)
				: TemplateTypeArg(
					constant_value->value,
					constant_value->type);
		if (constant_value->identity.kind !=
			FlashCpp::NonTypeValueIdentityKind::Integral) {
			template_arg.setValueIdentity(constant_value->identity);
		}
		concrete_args.push_back(std::move(template_arg));
	}

	return concrete_args;
}

std::optional<ASTNode> Parser::resolveDeferredQualifiedTemplateCall(
	std::string_view qualified_name,
	std::span<const ASTNode> template_argument_nodes,
	const ChunkedVector<ASTNode>& arguments,
	std::span<const TypeSpecifierNode> arg_types) {
	FLASH_LOG_FORMAT(
		Templates,
		Debug,
		"resolveDeferredQualifiedTemplateCall: name='{}' template_args={} call_args={} typed_args={}",
		qualified_name,
		template_argument_nodes.size(),
		arguments.size(),
		arg_types.size());
	if (qualified_name.empty()) {
		return std::nullopt;
	}
	for (const TypeSpecifierNode& arg_type : arg_types) {
		if (typeSpecStillUsesDependentPlaceholder(arg_type)) {
			FLASH_LOG_FORMAT(
				Templates,
				Trace,
				"Deferring dependent qualified call '{}' until substitution",
				qualified_name);
			return std::nullopt;
		}
	}

	std::optional<TemplateArgumentVector> explicit_template_args;
	if (!template_argument_nodes.empty()) {
		explicit_template_args =
			materializeConcreteCallTemplateArguments(template_argument_nodes);
		if (!explicit_template_args.has_value()) {
			return std::nullopt;
		}
	}

	const size_t scope_sep = qualified_name.rfind("::");
	if (scope_sep != std::string_view::npos) {
		std::string_view owner_name = qualified_name.substr(0, scope_sep);
		const std::string_view member_name = qualified_name.substr(scope_sep + 2);
		ResolvedQualifiedOwner resolved_owner =
			resolveQualifiedOwnerForLookup(owner_name);
		if (!resolved_owner.lookup_name.empty() &&
			(!resolved_owner.resolved_from_current_context ||
			 resolved_owner.resolved_as_nested_owner_extension ||
			 (resolved_owner.type_info != nullptr &&
			  resolved_owner.type_info->getStructInfo() != nullptr))) {
			owner_name = resolved_owner.lookup_name;
		}

		StringHandle owner_name_handle =
			StringTable::getOrInternStringHandle(owner_name);
		instantiateLazyClassToPhase(
			owner_name_handle,
			ClassInstantiationPhase::Full);
		const TypeInfo* owner_type_info =
			resolved_owner.type_info != nullptr
				? resolved_owner.type_info
				: findTypeByName(owner_name_handle);
		FLASH_LOG_FORMAT(
			Templates,
			Debug,
			"resolveDeferredQualifiedTemplateCall: owner='{}' found={} has_struct={}",
			owner_name,
			owner_type_info != nullptr,
			owner_type_info != nullptr &&
				owner_type_info->getStructInfo() != nullptr);
		if (owner_type_info != nullptr &&
			owner_type_info->getStructInfo() != nullptr) {
			if (std::optional<ASTNode> resolved_member =
					tryInstantiateMemberFunctionTemplateCall(owner_name, member_name, explicit_template_args, arg_types, !arguments.empty(), false, std::nullopt, nullptr);
				resolved_member.has_value()) {
				return resolved_member;
			}
		}
	}

	if (explicit_template_args.has_value()) {
		if (arguments.empty()) {
			return try_instantiate_template_explicit(
				qualified_name,
				*explicit_template_args,
				arguments.size());
		}
		return try_instantiate_template_explicit(
			qualified_name,
			*explicit_template_args,
			arg_types);
	}

	if (!arguments.empty()) {
		const std::string_view simple_name =
			scope_sep == std::string_view::npos
				? qualified_name
				: qualified_name.substr(scope_sep + 2);
		return tryInstantiateTemplateFromCallArguments(
			qualified_name,
			simple_name,
			arguments);
	}

	return std::nullopt;
}

std::optional<ParseResult> Parser::tryQualifiedPhase1Lookup(
	const QualifiedIdentifierNode& qual_id,
	std::string_view display_name,
	const std::optional<TemplateArgumentVector>& template_args,
	bool has_deferred_qualified_call_args,
	const std::vector<TypeSpecifierNode>& arg_types,
	const ChunkedVector<ASTNode>& arguments,
	std::optional<ASTNode>& identifierType) {
	if ((!template_args.has_value() || template_args->empty()) &&
		!has_deferred_qualified_call_args) {
		std::vector<ASTNode> qualified_overloads =
			gSymbolTable.lookup_qualified_all(qual_id.namespace_handle(), qual_id.nameHandle());
		const bool had_qualified_overloads = !qualified_overloads.empty();
		filterPhase1OrdinaryFunctionOverloads(qualified_overloads);
		if (!qualified_overloads.empty()) {
			const auto resolution = resolveParserOverloadWithArgumentNodes(*this, qualified_overloads, arg_types, arguments);
			if (resolution.is_ambiguous) {
				return ParseResult::error(
					"Ambiguous call to qualified function '" +
						std::string(display_name) + "'",
					qual_id.identifier_token());
			}
			if (resolution.has_match && resolution.selected_overload != nullptr) {
				identifierType = *resolution.selected_overload;
			}
		} else if (had_qualified_overloads &&
			current_template_definition_lookup_context_ != nullptr &&
			current_template_definition_lookup_context_->is_valid()) {
			// All overloads were filtered out by the phase-1 cutoff, but the name IS
			// visible at instantiation time.  C++20 [temp.res]/9 declares this
			// "ill-formed, no diagnostic required" — GCC, Clang, and MSVC all accept
			// it silently.  Additionally, FlashCpp's preprocessor can order header
			// content differently from standard preprocessors (e.g. stl_algobase.h
			// delivered after stl_tree.h's class body), producing false-positive
			// phase-1 violations for names that would pass under GCC/Clang.
			// Resolution: fall back to the unfiltered overloads so the call succeeds.
			// We deliberately do NOT set phase1_violation_token_ here.
			if (!phase1_violation_token_.has_value()) {
				const std::vector<ASTNode> all_qualified_overloads =
					gSymbolTable.lookup_qualified_all(qual_id.namespace_handle(), qual_id.nameHandle());
				const auto resolution = resolveParserOverloadWithArgumentNodes(*this, all_qualified_overloads, arg_types, arguments);
				if (!resolution.is_ambiguous && resolution.has_match &&
					resolution.selected_overload != nullptr) {
					identifierType = *resolution.selected_overload;
				}
			}
		}
	}
	return std::nullopt;
}

// Helper function to check if a template name is a template-template parameter
bool Parser::isTemplateTemplateParameter(StringHandle template_name_handle) const {
	// During function-template body reparse, parsing_template_depth_ is 0 but
	// template_param_substitutions_ holds live TTP bindings.  Check it first so
	// C<T,N>::member is correctly recognised as TTP-dependent.  This mirrors the
	// existing check in parse_type_specifier (Parser_TypeSpecifiers.cpp) which
	// already queries template_param_substitutions_ without a depth guard.
	for (const auto& subst : template_param_substitutions_) {
		if (subst.is_template_template_param && subst.param_name == template_name_handle) {
			return true;
		}
	}
	if (parsing_template_depth_ == 0) {
		return false;
	}
	if (auto param_kind = currentTemplateParamKind(template_name_handle)) {
		return *param_kind == TemplateParameterKind::Template;
	}
	// A missing kind may still mean the name is active in a names-only context.
	const auto& current_template_param_names = currentTemplateParamNames();
	if (std::find(current_template_param_names.begin(), current_template_param_names.end(), template_name_handle) != current_template_param_names.end()) {
		if (const TypeInfo* type_info = findTypeByName(template_name_handle)) {
			return type_info->type_index_.category() == TypeCategory::Template;
		}
		return false;
	}
	return false;
}

bool Parser::templateArgMatchesCurrentInstantiationSlot(
	const TemplateTypeArg& parsed_arg,
	StringHandle current_param_name,
	const TypeInfo::TemplateArgInfo* concrete_arg) const {
	if (parsed_arg.is_template_template_arg) {
		return parsed_arg.template_name_handle == current_param_name;
	}

	if (parsed_arg.is_dependent) {
		return parsed_arg.dependent_name == current_param_name;
	}

	if (concrete_arg == nullptr) {
		return false;
	}

	if (parsed_arg.is_value != concrete_arg->is_value) {
		return false;
	}

	if (parsed_arg.is_value) {
		if (parsed_arg.category() != concrete_arg->category()) {
			return false;
		}
		if (std::holds_alternative<int64_t>(concrete_arg->value)) {
			return parsed_arg.value == std::get<int64_t>(concrete_arg->value);
		}
		return false;
	}

	bool type_index_match = true;
	if (parsed_arg.type_index.needsTypeIndex() || concrete_arg->type_index.needsTypeIndex()) {
		type_index_match = parsed_arg.type_index == concrete_arg->type_index;
	}

	if (parsed_arg.hasFunctionSignature() != concrete_arg->function_signature().has_value()) {
		return false;
	}
	if (parsed_arg.hasFunctionSignature() &&
		!FlashCpp::equalFunctionSignatureIdentity(
			parsed_arg.functionSignature(),
			*concrete_arg->function_signature())) {
		return false;
	}

	return type_index_match &&
		parsed_arg.category() == concrete_arg->category() &&
		parsed_arg.ref_qualifier == concrete_arg->ref_qualifier &&
		parsed_arg.pointer_depth == concrete_arg->pointer_depth &&
		parsed_arg.pointer_cv_qualifiers == concrete_arg->pointer_cv_qualifiers &&
		parsed_arg.cv_qualifier == concrete_arg->cv_qualifier &&
		parsed_arg.is_array == concrete_arg->is_array &&
		parsed_arg.array_size() == concrete_arg->array_size();
}

bool Parser::templateArgumentsMatchCurrentInstantiation(
	std::span<const TemplateTypeArg> parsed_args,
	const TypeInfo* current_type_info) const {
	const TemplateParamNameVector* current_param_names = nullptr;
	const TemplateArgInfoVector* current_concrete_args = nullptr;
	if (current_function_ != nullptr && current_function_->has_outer_template_bindings()) {
		current_param_names = &current_function_->outer_template_param_names();
		current_concrete_args = &current_function_->outer_template_args();
	} else if (current_type_info != nullptr &&
			   current_type_info->hasInstantiationContext()) {
		current_param_names = &current_type_info->instantiationContext()->param_names;
		current_concrete_args = &current_type_info->instantiationContext()->param_args();
	}

	if (current_param_names != nullptr && !current_param_names->empty()) {
		if (parsed_args.size() != current_param_names->size()) {
			return false;
		}
		for (size_t i = 0; i < parsed_args.size(); ++i) {
			const TypeInfo::TemplateArgInfo* concrete_arg =
				current_concrete_args != nullptr && i < current_concrete_args->size()
					? &(*current_concrete_args)[i]
					: nullptr;
			if (!templateArgMatchesCurrentInstantiationSlot(
					parsed_args[i],
					(*current_param_names)[i],
					concrete_arg)) {
				return false;
			}
		}
		return true;
	}

	if (!isTemplateBodyWithActiveParameters()) {
		return false;
	}
	const auto& active_param_names = currentTemplateParamNames();
	if (parsed_args.size() != active_param_names.size()) {
		return false;
	}
	for (size_t i = 0; i < parsed_args.size(); ++i) {
		if (!templateArgMatchesCurrentInstantiationSlot(
				parsed_args[i],
				active_param_names[i],
				nullptr)) {
			return false;
		}
	}
	return true;
}

std::optional<Parser::AliasTemplateMaterializationResult> Parser::tryResolveCurrentInstantiationTemplateOwner(
	std::string_view primary_template_name,
	std::span<const TemplateTypeArg> template_args) {
	const TypeInfo* current_type_info = nullptr;
	StringHandle current_struct_name{};
	const StructDeclarationNode* current_struct_node = nullptr;

	if (!member_function_context_stack_.empty()) {
		const auto& member_ctx = member_function_context_stack_.back();
		current_type_info = tryGetTypeInfo(member_ctx.struct_type_index);
		current_struct_name = member_ctx.struct_name;
		current_struct_node = member_ctx.struct_node;
	} else if (!struct_parsing_context_stack_.empty()) {
		const auto& struct_ctx = struct_parsing_context_stack_.back();
		current_struct_name = StringTable::getOrInternStringHandle(struct_ctx.struct_name);
		current_struct_node = struct_ctx.struct_node;
		if (current_struct_name.isValid()) {
			current_type_info = findTypeByName(current_struct_name);
		}
	}

	if (!current_struct_name.isValid()) {
		return std::nullopt;
	}

	StringHandle primary_template_name_handle =
		primary_template_name.empty()
		? StringHandle{}
		: StringTable::getOrInternStringHandle(primary_template_name);
	StringHandle current_base_template_name{};
	if (current_type_info != nullptr && current_type_info->isTemplateInstantiation()) {
		current_base_template_name = current_type_info->baseTemplateName();
	}

	if (primary_template_name_handle != current_struct_name &&
		(!primary_template_name_handle.isValid() || primary_template_name_handle != current_base_template_name)) {
		return std::nullopt;
	}

	const TemplateArgInfoVector* current_concrete_args = nullptr;
	if (current_function_ != nullptr && current_function_->has_outer_template_bindings()) {
		current_concrete_args = &current_function_->outer_template_args();
	} else if (current_type_info != nullptr &&
			   current_type_info->hasInstantiationContext()) {
		current_concrete_args = &current_type_info->instantiationContext()->param_args();
	}

	if (!templateArgumentsMatchCurrentInstantiation(
			template_args,
			current_type_info)) {
		return std::nullopt;
	}

	AliasTemplateMaterializationResult result;
	StringHandle base_instantiated_name =
		current_type_info != nullptr
		? current_type_info->name()
		: current_struct_name;
	StringHandle instantiated_name = base_instantiated_name;
	result.resolved_type_info = current_type_info;
	if (current_concrete_args != nullptr && !current_concrete_args->empty()) {
		std::vector<TemplateTypeArg> exact_args;
		exact_args.reserve(current_concrete_args->size());
		for (const auto& arg_info : *current_concrete_args) {
			exact_args.push_back(toTemplateTypeArg(arg_info));
		}

		StringHandle concrete_template_name =
			current_base_template_name.isValid()
			? current_base_template_name
			: (primary_template_name_handle.isValid()
				? primary_template_name_handle
				: current_struct_name);
		instantiated_name = StringTable::getOrInternStringHandle(
			get_instantiated_class_name(StringTable::getStringView(concrete_template_name), exact_args));
		if (const TypeInfo* exact_type_info = findTypeByName(
				instantiated_name)) {
			result.resolved_type_info = exact_type_info;
		}
	}
	result.instantiated_name = StringTable::getStringView(instantiated_name);
	if (current_struct_node != nullptr) {
		result.instantiated_struct_node = ASTNode(current_struct_node);
	}
	return result;
}

std::optional<Parser::AliasTemplateMaterializationResult> Parser::tryResolveQualifiedTypeOwnerFromCurrentContext(
	std::string_view owner_name) {
	if (owner_name.empty()) {
		return std::nullopt;
	}

	auto owner_matches_current_type =
		[&](const TypeInfo& owner_type_info) {
			if (owner_name == StringTable::getStringView(owner_type_info.name())) {
				return true;
			}
			if (!owner_type_info.isTemplateInstantiation()) {
				return false;
			}

			const std::string_view base_template_name =
				StringTable::getStringView(owner_type_info.baseTemplateName());
			if (owner_name == base_template_name) {
				return true;
			}

			StringHandle qualified_base_handle =
				gNamespaceRegistry.buildQualifiedIdentifier(
					owner_type_info.sourceNamespace(),
					owner_type_info.baseTemplateName());
			const std::string_view qualified_base_name =
				StringTable::getStringView(qualified_base_handle);
			return !qualified_base_name.empty() &&
				owner_name == qualified_base_name;
		};

	auto try_resolve_owner_chain =
		[&](StringHandle base_owner_handle) -> const TypeInfo* {
			if (!base_owner_handle.isValid()) {
				return nullptr;
			}

			const std::vector<QualifiedTypeMemberAccess> owner_chain =
				buildQualifiedTypeMemberChain(owner_name);
			if (owner_chain.empty()) {
				return nullptr;
			}

			if (owner_chain.size() == 1 &&
				!owner_chain.front().has_template_arguments) {
				instantiateLazyNestedType(
					base_owner_handle,
					owner_chain.front().member_name);
			}

			return resolveBaseClassMemberTypeChain(
				StringTable::getStringView(base_owner_handle),
				std::span<const QualifiedTypeMemberAccess>(
					owner_chain.data(),
					owner_chain.size()));
		};

	auto try_resolve_from_current_owner =
		[&](const TypeInfo* current_type_info) -> std::optional<AliasTemplateMaterializationResult> {
			if (current_type_info == nullptr) {
				return std::nullopt;
			}

			if (owner_matches_current_type(*current_type_info)) {
				return materializeCanonicalOwnerTypeForLookup(
					*current_type_info,
					std::span<const TemplateTypeArg>{});
			}

			if (const TypeInfo* nested_owner =
					try_resolve_owner_chain(current_type_info->name());
				nested_owner != nullptr &&
				nested_owner->name().isValid()) {
				return materializeCanonicalOwnerTypeForLookup(
					*nested_owner,
					std::span<const TemplateTypeArg>{});
			}

			if (std::optional<StringHandle> pattern_owner =
					gTemplateRegistry.get_instantiation_pattern(
						current_type_info->name());
				pattern_owner.has_value()) {
				if (const TypeInfo* nested_owner =
						try_resolve_owner_chain(*pattern_owner);
					nested_owner != nullptr &&
					nested_owner->name().isValid()) {
					return materializeCanonicalOwnerTypeForLookup(
						*nested_owner,
						std::span<const TemplateTypeArg>{});
				}
			}

			return std::nullopt;
		};

	if (active_template_body_substitution_ != nullptr &&
		active_template_body_substitution_->owner_type_index.is_valid()) {
		if (std::optional<AliasTemplateMaterializationResult> active_owner =
			try_resolve_from_current_owner(
				tryGetTypeInfo(
					active_template_body_substitution_->owner_type_index));
		active_owner.has_value()) {
			return active_owner;
		}
	}

	for (auto member_ctx_it = member_function_context_stack_.rbegin();
		 member_ctx_it != member_function_context_stack_.rend();
		 ++member_ctx_it) {
		if (std::optional<AliasTemplateMaterializationResult> current_owner =
				try_resolve_from_current_owner(
					tryGetTypeInfo(member_ctx_it->struct_type_index));
			current_owner.has_value()) {
			return current_owner;
		}
	}

	for (auto struct_ctx_it = struct_parsing_context_stack_.rbegin();
		 struct_ctx_it != struct_parsing_context_stack_.rend();
		 ++struct_ctx_it) {
		StringHandle active_struct_handle =
			StringTable::getOrInternStringHandle(
				struct_ctx_it->struct_name);
		if (auto active_struct_it = getTypesByNameMap().find(active_struct_handle);
			active_struct_it != getTypesByNameMap().end() &&
			active_struct_it->second != nullptr) {
			if (std::optional<AliasTemplateMaterializationResult> current_owner =
					try_resolve_from_current_owner(active_struct_it->second);
				current_owner.has_value()) {
				return current_owner;
			}
		}
	}

	if (const TypeInfo* owner_type_info =
			findTypeByName(StringTable::getOrInternStringHandle(owner_name));
		owner_type_info != nullptr) {
		return materializeCanonicalOwnerTypeForLookup(
			*owner_type_info,
			std::span<const TemplateTypeArg>{});
	}

	return std::nullopt;
}

Parser::ResolvedQualifiedOwner Parser::resolveQualifiedOwnerForLookup(
	std::string_view owner_name) {
	ResolvedQualifiedOwner result;
	result.requested_name = owner_name;
	result.lookup_name = owner_name;
	if (owner_name.empty()) {
		return result;
	}

	if (std::optional<AliasTemplateMaterializationResult> current_owner =
			tryResolveQualifiedTypeOwnerFromCurrentContext(owner_name);
		current_owner.has_value()) {
		result.resolved_from_current_context = true;
		if (std::string_view current_owner_name =
				current_owner->canonicalName();
			!current_owner_name.empty()) {
			result.lookup_name = current_owner_name;
		}
		result.type_info = current_owner->resolved_type_info;
		const bool nested_owner_extension =
			isNestedOwnerExtension(owner_name, current_owner->instantiated_name);
		if (nested_owner_extension) {
			result.resolved_as_nested_owner_extension = true;
		}
		return result;
	}

	AliasTemplateMaterializationResult canonical_owner =
		resolveCanonicalInstantiatedOwnerForLookup(owner_name);
	if (!canonical_owner.instantiated_name.empty()) {
		result.lookup_name = canonical_owner.instantiated_name;
		result.type_info = canonical_owner.resolved_type_info;
		return result;
	}

	if (const TypeInfo* owner_type_info =
			findTypeByName(StringTable::getOrInternStringHandle(owner_name));
		owner_type_info != nullptr) {
		result.type_info = owner_type_info;
	}
	return result;
}

// Helper to build an interned placeholder name for TTP instantiation.
// Argument encodings are separated by ';':
//   t<cat>:<index>  -> type template argument
//   v<cat>:<value>  -> non-type template argument
//   p<handle>       -> template-template template argument
StringHandle Parser::buildTTPPlaceholderName(
	std::string_view ttp_name,
	std::span<const TemplateTypeArg> template_args) {
	StringBuilder placeholder_name;
	placeholder_name.append(ttp_name);
	placeholder_name.append("$"sv);
	for (size_t i = 0; i < template_args.size(); ++i) {
		if (i > 0) {
			placeholder_name.append(";"sv);
		}
		const TemplateTypeArg& arg = template_args[i];
		if (arg.is_template_template_arg) {
			placeholder_name.append('p');
			placeholder_name.append(static_cast<uint64_t>(arg.template_name_handle.handle));
		} else if (arg.is_value) {
			placeholder_name.append('v');
			placeholder_name.append(static_cast<uint64_t>(static_cast<uint8_t>(arg.typeEnum())));
			placeholder_name.append(":"sv);
			placeholder_name.append(static_cast<int64_t>(arg.value));
		} else {
			placeholder_name.append('t');
			placeholder_name.append(static_cast<uint64_t>(static_cast<uint8_t>(arg.typeEnum())));
			placeholder_name.append(":"sv);
			TypeIndex encoded_index = arg.type_index;
			if (is_builtin_type(arg.typeEnum())) {
				encoded_index = nativeTypeIndex(arg.typeEnum());
			}
			placeholder_name.append(static_cast<uint64_t>(encoded_index.index()));
		}
	}
	return StringTable::getOrInternStringHandle(placeholder_name.commit());
}

// Helper to create a QualifiedIdentifierNode for a TTP-qualified expression like W<int>::id
// Returns ParseResult::success with the expression node on success, or ParseResult::error if parsing fails
ParseResult Parser::buildTTPQualifiedIdentifier(StringHandle ttp_placeholder_name) {
	std::string_view ttp_name_view = StringTable::getStringView(ttp_placeholder_name);
	// Register the placeholder as a dependent type
	auto type_it = getTypesByNameMap().find(ttp_placeholder_name);
	if (type_it == getTypesByNameMap().end()) {
		TypeInfo& placeholder_type = add_empty_type_entry();
		placeholder_type.fallback_size_bits_ = 0;
		placeholder_type.name_ = ttp_placeholder_name;
		placeholder_type.is_incomplete_instantiation_ = true;
		placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
		getTypesByNameMap()[ttp_placeholder_name] = &placeholder_type;
	}

	// Create a namespace for the placeholder
	std::vector<StringType<32>> namespaces;
	namespaces.emplace_back(StringType<32>(ttp_name_view));

	// Consume :: and get the member name
	if (!consume("::"_tok)) {
		return ParseResult::error("Expected '::' after template-template parameter instantiation",
								  peek_info());
	}

	// Handle ::template syntax for dependent names
	if (peek() == "template"_tok) {
		advance();
	}

	// Get the member identifier
	if (!peek().is_identifier()) {
		return ParseResult::error("Expected identifier after '::'", peek_info());
	}
	Token member_token = peek_info();
	advance();

	// Create namespace handle for the placeholder
	NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces);

	// Create a QualifiedIdentifierNode for the dependent expression
	QualifiedIdentifierNode& qual_id =
		gChunkedAnyStorage.emplace_back<QualifiedIdentifierNode>(ns_handle, member_token);

	FLASH_LOG_FORMAT(Parser, Debug,
		"Created dependent TTP qualified identifier: {}::{}",
		ttp_name_view, member_token.value());

	auto result = emplace_node<ExpressionNode>(qual_id);
	return ParseResult::success(result);
}

void Parser::applyIdentifierArgumentArrayBounds(const ASTNode& arg_node, TypeSpecifierNode& arg_type_node) {
	if (!arg_node.is<ExpressionNode>()) {
		return;
	}
	const ExpressionNode& arg_expr = arg_node.as<ExpressionNode>();
	if (!std::holds_alternative<IdentifierNode>(arg_expr)) {
		return;
	}
	auto sym = lookup_symbol(StringTable::getOrInternStringHandle(
		std::get<IdentifierNode>(arg_expr).name()));
	if (!sym.has_value()) {
		return;
	}
	const DeclarationNode* decl = get_decl_from_symbol(*sym);
	if (decl == nullptr) {
		return;
	}
	if (decl->has_outer_array_extents() ||
		decl->type_specifier_node().has_pointee_array_declarator()) {
		applyDeclarationArrayBoundsToTypeSpec(*decl, arg_type_node, *this);
	}
}

const FunctionDeclarationNode* Parser::trySelectUnambiguousParserReturnTypeHint(
	std::span<const ASTNode> overloads) const {
	const FunctionDeclarationNode* hint_function = nullptr;
	for (const ASTNode& overload : overloads) {
		const FunctionDeclarationNode* candidate =
			get_function_decl_node(overload);
		if (candidate == nullptr) {
			continue;
		}
		if (hint_function == nullptr) {
			hint_function = candidate;
			continue;
		}
		if (!types_equivalent(
				hint_function->decl_node().type_specifier_node(),
				candidate->decl_node().type_specifier_node())) {
			return nullptr;
		}
		if (!hint_function->get_definition().has_value() &&
			candidate->get_definition().has_value()) {
			hint_function = candidate;
		}
	}
	return hint_function;
}

bool Parser::tryCollectOrdinaryDirectCallArgTypes(
	const ChunkedVector<ASTNode>& args,
	std::vector<TypeSpecifierNode>* arg_types_out) {
	if (arg_types_out == nullptr) {
		return false;
	}
	arg_types_out->clear();
	arg_types_out->reserve(args.size());

	bool needs_structured_fallback = false;
	for (const ASTNode& arg : args) {
		std::optional<TypeSpecifierNode> arg_type = get_expression_type(arg);
		if (!arg_type.has_value()) {
			const FreeFunctionAddressOverloadSet address_overloads =
				tryCollectFreeFunctionAddressOverloads(&arg);
			if (address_overloads.function_templates.empty() &&
				address_overloads.direct_functions.size() == 1) {
				arg_types_out->push_back(
					FlashCpp::ParserFunctionTypeHelpers::
						buildFunctionPointerTypeFromFunctionDeclaration(
						*address_overloads.direct_functions.front()));
				continue;
			}
			if (!address_overloads.function_templates.empty() ||
				!address_overloads.direct_functions.empty()) {
				arg_types_out->push_back(TypeSpecifierNode(
					TypeCategory::Invalid,
					TypeQualifier::None,
					0,
					Token{},
					CVQualifier::None));
				continue;
			}
			needs_structured_fallback = true;
			break;
		}

		TypeSpecifierNode arg_type_node = *arg_type;
		applyIdentifierArgumentArrayBounds(arg, arg_type_node);
		applyOrdinaryCallLValueReference(arg, arg_type_node);
		arg_types_out->push_back(arg_type_node);
	}
	if (!needs_structured_fallback) {
		return arg_types_out->size() == args.size();
	}

	std::vector<TypeSpecifierNode> primary_arg_types = *arg_types_out;
	arg_types_out->clear();
	arg_types_out->reserve(args.size());
	for (const ASTNode& arg : args) {
		const size_t before = arg_types_out->size();
		appendFunctionCallArgType(arg, arg_types_out);
		if (arg_types_out->size() != before + 1 ||
			arg_types_out->back().category() == TypeCategory::Invalid) {
			*arg_types_out = std::move(primary_arg_types);
			return false;
		}
		applyIdentifierArgumentArrayBounds(arg, arg_types_out->back());
		applyOrdinaryCallLValueReference(arg, arg_types_out->back());
	}
	return arg_types_out->size() == args.size();
}

ExpressionNode Parser::makeDeferredOrdinaryDirectCallExpr(
	const ASTNode& resolved_decl,
	ChunkedVector<ASTNode>&& arguments,
	Token called_from_token) {
	auto has_unprojectable_ordered_dereference_argument = [&]() {
		for (const ASTNode& argument : arguments) {
			if (!argument.is<ExpressionNode>()) {
				continue;
			}
			const auto* dereference =
				std::get_if<UnaryOperatorNode>(&argument.as<ExpressionNode>());
			if (dereference == nullptr || dereference->op() != "*") {
				continue;
			}
			const std::optional<TypeSpecifierNode> operand_type =
				get_expression_type(dereference->get_operand());
			if (!operand_type.has_value() ||
				!operand_type->has_ordered_declarator() ||
				operand_type->ordered_declarator_has_legacy_projection() ||
				operand_type->declarator_components().empty() ||
				operand_type->declarator_components().front().kind !=
					DeclaratorComponentKind::Pointer) {
				continue;
			}
			return true;
		}
		return false;
	};
	const bool defer_ordered_overload_resolution =
		has_unprojectable_ordered_dereference_argument();

	if (resolved_decl.is<FunctionDeclarationNode>()) {
		const FunctionDeclarationNode& func_decl =
			resolved_decl.as<FunctionDeclarationNode>();
		auto type_node = emplace_node<TypeSpecifierNode>(
			TypeIndex{}.withCategory(TypeCategory::Auto),
			0,
			called_from_token,
			CVQualifier::None,
			ReferenceQualifier::None);
		auto placeholder_decl =
			emplace_node<DeclarationNode>(type_node, called_from_token);
		ExpressionNode call_expr = makeDirectCallExpr(
			placeholder_decl.as<DeclarationNode>(),
			std::move(arguments),
			called_from_token);
		if (defer_ordered_overload_resolution) {
			std::get<CallExprNode>(call_expr).set_deferred_overload_resolution();
		}
		setCallParserReturnTypeHint(
			call_expr,
			func_decl.decl_node().type_specifier_node());
		return call_expr;
	}

	if (resolved_decl.is<DeclarationNode>()) {
		CallExprNode call_expr = makeDirectCallExpr(
			resolved_decl.as<DeclarationNode>(),
			std::move(arguments),
			called_from_token);
		if (defer_ordered_overload_resolution) {
			call_expr.set_deferred_overload_resolution();
		}
		return ExpressionNode(std::move(call_expr));
	}

	if (resolved_decl.is<VariableDeclarationNode>()) {
		CallExprNode call_expr = makeDirectCallExpr(
			resolved_decl.as<VariableDeclarationNode>().declaration(),
			std::move(arguments),
			called_from_token);
		if (defer_ordered_overload_resolution) {
			call_expr.set_deferred_overload_resolution();
		}
		return ExpressionNode(std::move(call_expr));
	}

	if (resolved_decl.is<TemplateFunctionDeclarationNode>()) {
		const ASTNode& function_decl =
			resolved_decl.as<TemplateFunctionDeclarationNode>()
				.function_declaration();
		if (function_decl.is<FunctionDeclarationNode>()) {
			return makeDeferredOrdinaryDirectCallExpr(
				function_decl,
				std::move(arguments),
				called_from_token);
		}
	}

	throw InternalError(
		"Unsupported call target node type in makeDeferredOrdinaryDirectCallExpr");
}

ExpressionNode Parser::makeDeferredDependentQualifiedCallExpr(
	std::string_view qualified_call_name,
	const Token& called_from_token,
	ChunkedVector<ASTNode>&& arguments,
	const TypeInfo::DependentQualifiedNameRecord* dependent_record,
	std::vector<ASTNode>&& template_argument_nodes,
	const TypeSpecifierNode* parser_return_type_hint) {
	auto type_node = emplace_node<TypeSpecifierNode>(
		TypeIndex{}.withCategory(TypeCategory::Auto),
		0,
		called_from_token,
		CVQualifier::None,
		ReferenceQualifier::None);
	auto placeholder_decl =
		emplace_node<DeclarationNode>(type_node, called_from_token);
	Token deferred_call_token(
		Token::Type::Identifier,
		qualified_call_name,
		called_from_token.line(),
		called_from_token.column(),
		called_from_token.file_index());
	ExpressionNode call_expr = makeDirectCallExpr(
		placeholder_decl.as<DeclarationNode>(),
		std::move(arguments),
		deferred_call_token);
	setCallQualifiedName(call_expr, qualified_call_name);
	if (dependent_record != nullptr) {
		setCallDependentQualifiedLookupRecord(call_expr, *dependent_record);
	}
	if (!template_argument_nodes.empty()) {
		setCallTemplateArguments(call_expr, std::move(template_argument_nodes));
	}
	if (parser_return_type_hint != nullptr) {
		setCallParserReturnTypeHint(call_expr, *parser_return_type_hint);
	}
	return call_expr;
}

namespace {
bool astNodeHasDeferredTemplateDependency(
	const ASTNode& node,
	const TemplateParamNameVector& current_template_param_names);

bool identifierRefersToCurrentTemplateParam(
	StringHandle identifier,
	const TemplateParamNameVector& current_template_param_names) {
	return identifier.isValid() &&
		   std::find(current_template_param_names.begin(), current_template_param_names.end(), identifier) != current_template_param_names.end();
}

bool identifierRefersToCurrentTemplateParam(
	const Token& identifier,
	const TemplateParamNameVector& current_template_param_names) {
	return identifierRefersToCurrentTemplateParam(identifier.handle(), current_template_param_names);
}

bool typeRefersToCurrentTemplateParam(
	const TypeSpecifierNode& type_spec,
	const TemplateParamNameVector& current_template_param_names) {
	const TypeCategory category = type_spec.category();
	if (category == TypeCategory::Template) {
		return true;
	}
	const bool is_named_type =
		category == TypeCategory::UserDefined || category == TypeCategory::TypeAlias;
	const bool has_current_template_params = !current_template_param_names.empty();
	if (!type_spec.has_function_signature() && !is_named_type) {
		return false;
	}
	if (!has_current_template_params && !is_named_type) {
		return false;
	}
	enum class DeferredTypeWorkKind : uint8_t {
		TypeSpecifier,
		FunctionSignature,
		FunctionType,
	};
	struct DeferredTypeWorkItem {
		const void* pointer;
		DeferredTypeWorkKind kind;
	};
	std::vector<DeferredTypeWorkItem> worklist;
	worklist.push_back({&type_spec, DeferredTypeWorkKind::TypeSpecifier});
	auto already_queued = [&](DeferredTypeWorkItem item) {
		return std::any_of(
			worklist.begin(),
			worklist.end(),
			[&](DeferredTypeWorkItem queued) {
				return queued.kind == item.kind && queued.pointer == item.pointer;
			});
	};
	auto enqueue_work = [&](DeferredTypeWorkItem item) {
		if (!already_queued(item)) {
			worklist.push_back(item);
		}
	};
	for (size_t next_work = 0; next_work < worklist.size(); ++next_work) {
		const DeferredTypeWorkItem item = worklist[next_work];
		switch (item.kind) {
		case DeferredTypeWorkKind::TypeSpecifier: {
			const TypeSpecifierNode& current_type_spec =
				*static_cast<const TypeSpecifierNode*>(item.pointer);
			if (current_type_spec.category() == TypeCategory::Template) {
				return true;
			}
			if (has_current_template_params &&
				((current_type_spec.has_template_parameter_identity() &&
					!current_type_spec.has_function_signature()) ||
				 isPlaceholderAutoType(current_type_spec.type()) ||
				 current_type_spec.is_pack_expansion() ||
				 !current_type_spec.sizeBits().is_set() ||
				 typeIndexContainsDependentPlaceholder(current_type_spec.type_index()))) {
				return true;
			}
			if (current_type_spec.has_function_signature()) {
				enqueue_work({
					&current_type_spec.function_signature(),
					DeferredTypeWorkKind::FunctionSignature});
			}
			if (current_type_spec.category() != TypeCategory::UserDefined &&
				current_type_spec.category() != TypeCategory::TypeAlias) {
				break;
			}
			if (!current_type_spec.type_index().is_valid()) {
				return true;
			}
			const TypeInfo* type_info = tryGetTypeInfo(current_type_spec.type_index());
			if (type_info != nullptr) {
				if (type_info->isTypeAlias()) {
					if (const TypeSpecifierNode* alias_type_spec = type_info->aliasTypeSpecifier()) {
						enqueue_work({alias_type_spec, DeferredTypeWorkKind::TypeSpecifier});
					}
					if (type_info->type_index_.is_valid() &&
						typeIndexContainsDependentPlaceholder(type_info->type_index_)) {
						return true;
					}
				}
			}
			const StringHandle token_handle = current_type_spec.token().handle();
			if (token_handle.isValid() &&
				std::find(
					current_template_param_names.begin(),
					current_template_param_names.end(),
					token_handle) != current_template_param_names.end()) {
				return true;
			}
			if (type_info != nullptr &&
				std::find(
					current_template_param_names.begin(),
					current_template_param_names.end(),
					type_info->name()) != current_template_param_names.end()) {
				return true;
			}
			break;
		}
		case DeferredTypeWorkKind::FunctionSignature: {
			const FunctionSignature& signature =
				*static_cast<const FunctionSignature*>(item.pointer);
			if (has_current_template_params &&
				signature.noexcept_expression.has_value() &&
				astNodeHasDeferredTemplateDependency(
					signature.noexcept_expression->node(),
					current_template_param_names)) {
				return true;
			}
			if (has_current_template_params &&
				(typeIndexContainsDependentPlaceholder(signature.return_type_index) ||
				 std::any_of(
					signature.parameter_type_indices.begin(),
					signature.parameter_type_indices.end(),
					[](TypeIndex parameter_type_index) {
						return typeIndexContainsDependentPlaceholder(parameter_type_index);
					}))) {
				return true;
			}
			if (signature.hasStructuredTypes()) {
				enqueue_work({&signature.return_type(), DeferredTypeWorkKind::FunctionType});
			}
			for (const FunctionType& parameter_type : signature.parameter_types()) {
				enqueue_work({&parameter_type, DeferredTypeWorkKind::FunctionType});
			}
			break;
		}
		case DeferredTypeWorkKind::FunctionType: {
			const FunctionType& function_type =
				*static_cast<const FunctionType*>(item.pointer);
			if (has_current_template_params &&
				(function_type.template_parameter_name.isValid() ||
				 function_type.is_pack_expansion ||
				 typeIndexContainsDependentPlaceholder(function_type.type_index))) {
				return true;
			}
			if (function_type.callable_signature) {
				enqueue_work({
					function_type.callable_signature,
					DeferredTypeWorkKind::FunctionSignature});
			}
			break;
		}
	}
	}
	return false;
}

bool identifierExpressionHasDeferredTemplateDependency(
	const IdentifierNode& identifier,
	const TemplateParamNameVector& current_template_param_names) {
	if (identifierRefersToCurrentTemplateParam(identifier.nameHandle(), current_template_param_names)) {
		return true;
	}
	std::optional<ASTNode> symbol = gSymbolTable.lookup(
		identifier.getOrInternNameHandle(),
		gSymbolTable.get_current_scope_handle(),
		&current_template_param_names);
	if (!symbol.has_value()) {
		return false;
	}
	if (symbol->is<TemplateParameterReferenceNode>()) {
		return true;
	}
	if (symbol->is<DeclarationNode>()) {
		return typeRefersToCurrentTemplateParam(
			symbol->as<DeclarationNode>().type_specifier_node(),
			current_template_param_names);
	}
	if (symbol->is<VariableDeclarationNode>()) {
		return typeRefersToCurrentTemplateParam(
			symbol->as<VariableDeclarationNode>().declaration().type_specifier_node(),
			current_template_param_names);
	}
	return false;
}

bool argTypesAreDeferredTemplateDependent(
	std::span<const TypeSpecifierNode> arg_types,
	const TemplateParamNameVector& current_template_param_names) {
	return std::any_of(
		arg_types.begin(),
		arg_types.end(),
		[&](const TypeSpecifierNode& arg_type) {
			return typeRefersToCurrentTemplateParam(arg_type, current_template_param_names);
		});
}

bool callTemplateArgumentsAreDependent(
	std::span<const ASTNode> template_args,
	const TemplateParamNameVector& current_template_param_names) {
	for (const ASTNode& template_arg : template_args) {
		if (astNodeHasDeferredTemplateDependency(template_arg, current_template_param_names)) {
			return true;
		}
	}
	return false;
}

bool optionalAstNodeHasDeferredTemplateDependency(
	const std::optional<ASTNode>& node,
	const TemplateParamNameVector& current_template_param_names) {
	return node.has_value() && astNodeHasDeferredTemplateDependency(*node, current_template_param_names);
}

bool astNodesHaveDeferredTemplateDependency(
	std::span<const ASTNode> nodes,
	const TemplateParamNameVector& current_template_param_names) {
	return std::any_of(
		nodes.begin(),
		nodes.end(),
		[&](const ASTNode& node) {
			return astNodeHasDeferredTemplateDependency(node, current_template_param_names);
		});
}

template <uint32_t ChunkSize, uint32_t InternalBufferSize>
bool astNodesHaveDeferredTemplateDependency(
	const ChunkedVector<ASTNode, ChunkSize, InternalBufferSize>& nodes,
	const TemplateParamNameVector& current_template_param_names) {
	bool has_dependent_node = false;
	nodes.visit([&](ASTNode node) {
		if (!has_dependent_node && astNodeHasDeferredTemplateDependency(node, current_template_param_names)) {
			has_dependent_node = true;
		}
	});
	return has_dependent_node;
}

template <size_t N>
bool astNodesHaveDeferredTemplateDependency(
	const TemplateVector<ASTNode, N>& nodes,
	const TemplateParamNameVector& current_template_param_names) {
	return std::any_of(
		nodes.begin(),
		nodes.end(),
		[&](const ASTNode& node) {
			return astNodeHasDeferredTemplateDependency(node, current_template_param_names);
		});
}

bool expressionHasDeferredTemplateDependency(
	const ExpressionNode& expr,
	const TemplateParamNameVector& current_template_param_names) {
	return std::visit(
		[&](const auto& inner) -> bool {
			using T = std::decay_t<decltype(inner)>;
			if constexpr (std::is_same_v<T, TemplateParameterReferenceNode>) {
				return true;
			} else if constexpr (std::is_same_v<T, IdentifierNode>) {
				return identifierExpressionHasDeferredTemplateDependency(
					inner,
					current_template_param_names);
			} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
				if (astNodesHaveDeferredTemplateDependency(
						inner.template_arguments(), current_template_param_names)) {
					return true;
				}
				const std::string_view owner_name =
					gNamespaceRegistry.getQualifiedName(inner.namespace_handle());
				const StringHandle owner_handle =
					StringTable::getOrInternStringHandle(owner_name);
				if (identifierRefersToCurrentTemplateParam(
						owner_handle, current_template_param_names)) {
					return true;
				}
				const auto owner = getTypesByNameMap().find(owner_handle);
				if (owner != getTypesByNameMap().end() && owner->second != nullptr) {
					return owner->second->isDependentPlaceholder() ||
						owner->second->is_incomplete_instantiation_;
				}
				return inner.hasDependentQualifiedName();
			} else if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
				return astNodeHasDeferredTemplateDependency(inner.get_lhs(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.get_rhs(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
				return astNodeHasDeferredTemplateDependency(inner.get_operand(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, TernaryOperatorNode>) {
				return astNodeHasDeferredTemplateDependency(inner.condition(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.true_expr(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.false_expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
				return typeRefersToCurrentTemplateParam(inner.type_node(), current_template_param_names) ||
					   astNodesHaveDeferredTemplateDependency(inner.arguments(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
				return astNodeHasDeferredTemplateDependency(inner.object(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, PointerToMemberAccessNode>) {
				return astNodeHasDeferredTemplateDependency(inner.object(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.member_pointer(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
				return astNodeHasDeferredTemplateDependency(inner.array_expr(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.index_expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, SizeofExprNode> ||
								 std::is_same_v<T, AlignofExprNode>) {
				return astNodeHasDeferredTemplateDependency(inner.type_or_expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, TypeidNode>) {
				return astNodeHasDeferredTemplateDependency(inner.operand(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, SizeofPackNode>) {
				return identifierRefersToCurrentTemplateParam(
					StringTable::getOrInternStringHandle(inner.pack_name()),
					current_template_param_names);
			} else if constexpr (std::is_same_v<T, OffsetofExprNode>) {
				return typeRefersToCurrentTemplateParam(inner.type_node(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, TypeTraitExprNode>) {
				return astNodeHasDeferredTemplateDependency(inner.type_node(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.second_type_node(), current_template_param_names) ||
					   astNodesHaveDeferredTemplateDependency(inner.additional_type_nodes(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, NewExpressionNode>) {
				return astNodeHasDeferredTemplateDependency(inner.type_node(), current_template_param_names) ||
					   optionalAstNodeHasDeferredTemplateDependency(inner.size_expr(), current_template_param_names) ||
					   astNodesHaveDeferredTemplateDependency(inner.constructor_args(), current_template_param_names) ||
					   astNodesHaveDeferredTemplateDependency(inner.placement_args(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, DeleteExpressionNode>) {
				return astNodeHasDeferredTemplateDependency(inner.expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, StaticCastNode> ||
								 std::is_same_v<T, DynamicCastNode> ||
								 std::is_same_v<T, ConstCastNode> ||
								 std::is_same_v<T, ReinterpretCastNode>) {
				return typeRefersToCurrentTemplateParam(inner.target_type(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, LambdaExpressionNode>) {
				return std::any_of(
						   inner.captures().begin(),
						   inner.captures().end(),
						   [&](const LambdaCaptureNode& capture) {
							   return capture.has_initializer() &&
									  optionalAstNodeHasDeferredTemplateDependency(capture.initializer(), current_template_param_names);
						   }) ||
					   optionalAstNodeHasDeferredTemplateDependency(inner.return_type(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, FoldExpressionNode>) {
				if (identifierRefersToCurrentTemplateParam(
						StringTable::getOrInternStringHandle(inner.pack_name()),
						current_template_param_names)) {
					return true;
				}
				return (inner.init_expr().has_value() &&
						astNodeHasDeferredTemplateDependency(*inner.init_expr(), current_template_param_names)) ||
					   (inner.pack_expr().has_value() &&
						astNodeHasDeferredTemplateDependency(*inner.pack_expr(), current_template_param_names));
			} else if constexpr (std::is_same_v<T, PackExpansionExprNode>) {
				return astNodeHasDeferredTemplateDependency(inner.pattern(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, PseudoDestructorCallNode>) {
				return astNodeHasDeferredTemplateDependency(inner.object(), current_template_param_names) ||
					   identifierRefersToCurrentTemplateParam(inner.type_name_token(), current_template_param_names) ||
					   identifierRefersToCurrentTemplateParam(inner.qualified_type_name(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, NoexceptExprNode>) {
				return astNodeHasDeferredTemplateDependency(inner.expr(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, InitializerListConstructionNode>) {
				return astNodeHasDeferredTemplateDependency(inner.element_type(), current_template_param_names) ||
					   astNodeHasDeferredTemplateDependency(inner.target_type(), current_template_param_names) ||
					   astNodesHaveDeferredTemplateDependency(inner.elements(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, ThrowExpressionNode>) {
				return optionalAstNodeHasDeferredTemplateDependency(inner.expression(), current_template_param_names);
			} else if constexpr (std::is_same_v<T, CallExprNode>) {
				const ASTNode callee_type_node = inner.callee().declaration().type_node();
				if (callee_type_node.template is<TypeSpecifierNode>()) {
					const TypeSpecifierNode& callee_type = callee_type_node.template as<TypeSpecifierNode>();
					if (typeRefersToCurrentTemplateParam(callee_type, current_template_param_names) ||
						(callee_type.category() == TypeCategory::Template) ||
						((callee_type.category() == TypeCategory::UserDefined ||
						  callee_type.category() == TypeCategory::TypeAlias) &&
						 !callee_type.type_index().is_valid())) {
						return true;
					}
				}
				if (callTemplateArgumentsAreDependent(inner.template_arguments(), current_template_param_names)) {
					return true;
				}
				if (inner.has_receiver() && astNodeHasDeferredTemplateDependency(inner.receiver(), current_template_param_names)) {
					return true;
				}
				return astNodesHaveDeferredTemplateDependency(inner.arguments(), current_template_param_names);
			} else {
				return false;
			}
		},
		expr);
}

bool astNodeHasDeferredTemplateDependency(
	const ASTNode& node,
	const TemplateParamNameVector& current_template_param_names) {
	if (!node.has_value()) {
		return false;
	}
	if (node.is<ExpressionNode>()) {
		return expressionHasDeferredTemplateDependency(node.as<ExpressionNode>(), current_template_param_names);
	}
	if (node.is<TypeSpecifierNode>()) {
		return typeRefersToCurrentTemplateParam(node.as<TypeSpecifierNode>(), current_template_param_names);
	}
	return false;
}

template <uint32_t ChunkSize, uint32_t InternalBufferSize>
bool argsHaveDeferredTemplateDependency(
	const ChunkedVector<ASTNode, ChunkSize, InternalBufferSize>& args,
	const TemplateParamNameVector& current_template_param_names) {
	return astNodesHaveDeferredTemplateDependency(args, current_template_param_names);
}

void maybeAttachDependentUnqualifiedLookupRecord(
	ExpressionNode& call_expr,
	const Token& callee_token,
	bool has_deferred_template_call_args,
	const TemplateDefinitionLookupContext* definition_context,
	bool argument_dependent_lookup_included,
	const FunctionDeclarationNode* definition_bound_function) {
	if (!has_deferred_template_call_args) {
		return;
	}
	if (std::optional<DependentUnqualifiedCallLookupRecord> record =
			makeDependentUnqualifiedCallLookupRecord(
				definition_context,
				callee_token,
				argument_dependent_lookup_included,
				definition_bound_function);
		record.has_value()) {
		setCallDependentUnqualifiedLookupRecord(call_expr, *record);
	}
}

void maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
	ExpressionNode& call_expr,
	const Token& callee_token,
	bool has_deferred_template_call_args,
	const TemplateDefinitionLookupContext* definition_context,
	bool argument_dependent_lookup_included,
	const ASTNode& resolved_decl) {
	if (const FunctionDeclarationNode* definition_bound_function =
			FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(resolved_decl);
		definition_bound_function != nullptr) {
		maybeAttachDependentUnqualifiedLookupRecord(
			call_expr,
			callee_token,
			has_deferred_template_call_args,
			definition_context,
			argument_dependent_lookup_included,
			definition_bound_function);
		return;
	}
	maybeAttachDependentUnqualifiedLookupRecord(
		call_expr,
		callee_token,
		has_deferred_template_call_args,
		definition_context,
		argument_dependent_lookup_included,
		nullptr);
}

template <typename TemplateArgumentNodes>
void syncTemplateArgumentNodeMetadata(
	TemplateArgumentNodes& template_arg_nodes,
	std::span<const TemplateTypeArg> template_args) {
	size_t count = std::min(template_arg_nodes.size(), template_args.size());
	for (size_t i = 0; i < count; ++i) {
		if (!template_args[i].is_pack) {
			continue;
		}
		if (template_arg_nodes[i].template is<TypeSpecifierNode>()) {
			template_arg_nodes[i].template as<TypeSpecifierNode>().set_pack_expansion(true);
		}
	}
}

template <typename TemplateArgumentNodes>
void attachQualifiedIdentifierTemplateArguments(
	QualifiedIdentifierNode& qual_id,
	const std::optional<TemplateArgumentVector>& template_args,
	TemplateArgumentNodes& template_arg_nodes) {
	if (!template_args.has_value() || template_args->empty()) {
		return;
	}
	if (template_arg_nodes.empty()) {
		template_arg_nodes =
			materializeTemplateArgumentNodes(*template_args, qual_id.identifier_token());
	} else {
		syncTemplateArgumentNodeMetadata(template_arg_nodes, *template_args);
	}
	if (!template_arg_nodes.empty()) {
		if constexpr (std::is_same_v<TemplateArgumentNodes, TemplateAstNodeVector>) {
			qual_id.set_template_arguments(std::move(template_arg_nodes).toVector());
		} else {
			qual_id.set_template_arguments(std::move(template_arg_nodes));
		}
	}
}

ASTNode makeDeferredFunctionTemplateIdentifier(
	const Token& identifier_token,
	const std::optional<TemplateArgumentVector>& template_args,
	std::vector<ASTNode>& template_arg_nodes) {
	QualifiedIdentifierNode deferred_function_id(
		gSymbolTable.get_current_namespace_handle(),
		identifier_token);
	attachQualifiedIdentifierTemplateArguments(
		deferred_function_id,
		template_args,
		template_arg_nodes);
	ExpressionNode& expression = gChunkedAnyStorage.emplace_back<ExpressionNode>(
		std::move(deferred_function_id));
	return ASTNode(&expression);
}

bool qualifiedMemberTemplateIdIsKnown(
	Parser& parser,
	std::string_view owner_name,
	StringHandle member_name) {
	std::string_view member_name_view = StringTable::getStringView(member_name);
	if (owner_name.empty()) {
		return parser.findKnownQualifiedMemberTemplate(
						 member_name_view,
						 member_name_view)
			.has_value();
	}
	std::string_view qualified_member_name = StringBuilder()
		.append(owner_name)
		.append("::")
		.append(member_name_view)
		.commit();
	return parser.findKnownQualifiedMemberTemplate(
					 qualified_member_name,
					 member_name_view)
		.has_value();
}

TypeSpecifierNode normalizeAtomicBuiltinParameterType(const TypeSpecifierNode& arg_type) {
	TypeSpecifierNode normalized = arg_type;
	normalized.set_reference_qualifier(ReferenceQualifier::None);
	return normalized;
}

TypeSpecifierNode buildAtomicBuiltinValueReturnType(const TypeSpecifierNode& pointer_argument) {
	TypeSpecifierNode value_type(
		pointer_argument.type_index(),
		pointer_argument.qualifier(),
		pointer_argument.sizeBits(),
		pointer_argument.token(),
		pointer_argument.cv_qualifier());
	value_type.set_reference_qualifier(ReferenceQualifier::None);

	const size_t depth = pointer_argument.pointer_depth();
	for (size_t i = 0; i + 1 < depth; ++i) {
		CVQualifier level_cv = pointer_argument.pointer_levels()[i].cv_qualifier;
		if (i + 2 == depth) {
			level_cv = CVQualifier::None;
		}
		value_type.add_pointer_level(level_cv);
	}

	if (depth <= 1) {
		value_type.set_cv_qualifier(CVQualifier::None);
	}

	value_type.set_size_in_bits(getTypeSpecSizeBits(value_type));
	return value_type;
}

bool isSupportedAtomicBuiltin(std::string_view name) {
	return name == "__atomic_store" ||
		name == "__atomic_store_n" ||
		name == "__atomic_load" ||
		name == "__atomic_load_n" ||
		name == "__atomic_exchange" ||
		name == "__atomic_exchange_n" ||
		name == "__atomic_compare_exchange" ||
		name == "__atomic_compare_exchange_n" ||
		name == "__atomic_fetch_add" ||
		name == "__atomic_fetch_sub" ||
		name == "__atomic_fetch_and" ||
		name == "__atomic_fetch_or" ||
		name == "__atomic_fetch_xor" ||
		name == "__atomic_add_fetch" ||
		name == "__atomic_sub_fetch" ||
		name == "__atomic_and_fetch" ||
		name == "__atomic_or_fetch" ||
		name == "__atomic_xor_fetch" ||
		name == "__atomic_is_lock_free" ||
		name == "__atomic_always_lock_free" ||
		name == "__atomic_test_and_set" ||
		name == "__atomic_clear" ||
		name == "__atomic_thread_fence" ||
		name == "__atomic_signal_fence";
}

bool isConstructibleClassAliasType(const ResolvedAliasTypeInfo& resolved_alias) {
	const TypeCategory ctor_type = resolved_alias.typeEnum();
	return resolved_alias.type_index.is_valid() &&
		(is_struct_type(ctor_type) || ctor_type == TypeCategory::UserDefined) &&
		resolved_alias.pointer_depth == 0 &&
		resolved_alias.reference_qualifier == ReferenceQualifier::None &&
		!resolved_alias.function_signature.has_value() &&
		!resolved_alias.isArray();
}

std::optional<std::pair<TypeIndex, SizeInBits>> tryResolveConstructibleClassAlias(const Token& type_token) {
	const TypeInfo* type_info = lookupTypeInCurrentContext(type_token.handle());
	if (!type_info) {
		auto type_it = getTypesByNameMap().find(type_token.handle());
		if (type_it != getTypesByNameMap().end()) {
			type_info = type_it->second;
		}
	}
	if (!type_info) {
		NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
		while (current_namespace.isValid() && !current_namespace.isGlobal()) {
			StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, type_token.handle());
			auto qualified_type_it = getTypesByNameMap().find(qualified_handle);
			if (qualified_type_it != getTypesByNameMap().end()) {
				type_info = qualified_type_it->second;
				break;
			}
			current_namespace = gNamespaceRegistry.getParent(current_namespace);
		}
	}
	if (!type_info) {
		return std::nullopt;
	}

	ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
		type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
	if (!isConstructibleClassAliasType(resolved_alias)) {
		return std::nullopt;
	}
	const TypeCategory ctor_type = resolved_alias.typeEnum();

	SizeInBits type_size{};
	if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(resolved_alias.type_index)) {
		type_size = struct_info->sizeInBits();
	} else if (resolved_alias.terminal_type_info) {
		type_size = resolved_alias.terminal_type_info->sizeInBits();
	}

	return std::pair{resolved_alias.type_index.withCategory(ctor_type), type_size};
}
}

bool ParserExpressionDependency::argsHaveDeferredTemplateDependency(
	const ChunkedVector<ASTNode>& args,
	const TemplateParamNameVector& current_template_param_names) {
	return ::argsHaveDeferredTemplateDependency(args, current_template_param_names);
}

bool ParserExpressionDependency::argTypesAreDeferredTemplateDependent(
	std::span<const TypeSpecifierNode> arg_types,
	const TemplateParamNameVector& current_template_param_names) {
	return ::argTypesAreDeferredTemplateDependent(arg_types, current_template_param_names);
}

bool ParserExpressionDependency::nodeHasDeferredTemplateDependency(
	const ASTNode& node,
	const TemplateParamNameVector& current_template_param_names) {
	return ::astNodeHasDeferredTemplateDependency(
		node, current_template_param_names);
}

std::optional<ASTNode> Parser::try_synthesize_atomic_builtin_overload(
	std::string_view builtin_name,
	std::span<const TypeSpecifierNode> arg_types,
	const Token& call_token) {
	if (!isSupportedAtomicBuiltin(builtin_name)) {
		return std::nullopt;
	}

	auto build_builtin_type = [&](TypeCategory base_type) {
		return emplace_node<TypeSpecifierNode>(
			base_type,
			TypeQualifier::None,
			get_type_size_bits(base_type),
			call_token,
			CVQualifier::None);
	};

	ASTNode return_type;
	if (builtin_name == "__atomic_store" ||
		builtin_name == "__atomic_store_n" ||
		builtin_name == "__atomic_load" ||
		builtin_name == "__atomic_exchange" ||
		builtin_name == "__atomic_clear" ||
		builtin_name == "__atomic_thread_fence" ||
		builtin_name == "__atomic_signal_fence") {
		return_type = build_builtin_type(TypeCategory::Void);
	} else if (builtin_name == "__atomic_compare_exchange" ||
		builtin_name == "__atomic_compare_exchange_n" ||
		builtin_name == "__atomic_is_lock_free" ||
		builtin_name == "__atomic_always_lock_free" ||
		builtin_name == "__atomic_test_and_set") {
		return_type = build_builtin_type(TypeCategory::Bool);
	} else {
		if (arg_types.empty() || !arg_types.front().is_pointer()) {
			return std::nullopt;
		}
		return_type = emplace_node<TypeSpecifierNode>(buildAtomicBuiltinValueReturnType(arg_types.front()));
	}

	auto decl = emplace_node<DeclarationNode>(
		return_type,
		Token(Token::Type::Identifier, builtin_name, call_token.line(), call_token.column(), call_token.file_index()));
	auto [func, func_ref] = emplace_node_ref<FunctionDeclarationNode>(decl.as<DeclarationNode>());
	func_ref.set_linkage(Linkage::C);

	for (const auto& arg_type : arg_types) {
		func_ref.add_parameter_node(emplace_node<DeclarationNode>(
			emplace_node<TypeSpecifierNode>(normalizeAtomicBuiltinParameterType(arg_type)),
			Token()));
	}

	return func;
}

// Shared helper: parse operator symbol/name after the 'operator' keyword has been consumed.
// Handles all operator forms: symbols (+, =, <<, etc.), (), [], new/delete, user-defined
// literals, and conversion operators.
// On success returns std::nullopt and sets operator_name_out; on error returns a ParseResult.
std::optional<ParseResult> Parser::parse_operator_name(const Token& operator_keyword_token, std::string_view& operator_name_out) {
	// Check for operator()
	if (peek() == "("_tok) {
		advance(); // consume '('
		if (peek() != ")"_tok) {
			return ParseResult::error("Expected ')' after 'operator('", operator_keyword_token);
		}
		advance(); // consume ')'
		static constexpr std::string_view operator_call_name = "operator()";
		operator_name_out = operator_call_name;
	}
	// Check for operator[]
	else if (peek() == "["_tok) {
		advance(); // consume '['
		if (peek() != "]"_tok) {
			return ParseResult::error("Expected ']' after 'operator['", operator_keyword_token);
		}
		advance(); // consume ']'
		static constexpr std::string_view operator_subscript_name = "operator[]";
		operator_name_out = operator_subscript_name;
	}
	// Check for operator symbols (+, -, =, ==, +=, <<, etc.)
	else if (!peek().is_eof() && (peek_info().type() == Token::Type::Operator || peek() == ","_tok)) {
		Token operator_symbol_token = peek_info();
		std::string_view operator_symbol = operator_symbol_token.value();
		advance(); // consume operator symbol

		// Build operator name like "operator=" or "operator<<"
		static const std::unordered_map<std::string_view, std::string_view> operator_names = {
			{"=", "operator="},
			{"<=>", "operator<=>"},
			{"<<", "operator<<"},
			{">>", "operator>>"},
			{"+", "operator+"},
			{"-", "operator-"},
			{"*", "operator*"},
			{"/", "operator/"},
			{"%", "operator%"},
			{"&", "operator&"},
			{"|", "operator|"},
			{"^", "operator^"},
			{"~", "operator~"},
			{"!", "operator!"},
			{"<", "operator<"},
			{">", "operator>"},
			{"<=", "operator<="},
			{">=", "operator>="},
			{"==", "operator=="},
			{"!=", "operator!="},
			{"&&", "operator&&"},
			{"||", "operator||"},
			{"++", "operator++"},
			{"--", "operator--"},
			{"->", "operator->"},
			{"->*", "operator->*"},
			{"[]", "operator[]"},
			{",", "operator,"},
			// Compound assignment operators
			{"+=", "operator+="},
			{"-=", "operator-="},
			{"*=", "operator*="},
			{"/=", "operator/="},
			{"%=", "operator%="},
			{"&=", "operator&="},
			{"|=", "operator|="},
			{"^=", "operator^="},
			{"<<=", "operator<<="},
			{">>=", "operator>>="},
		};

		auto it = operator_names.find(operator_symbol);
		if (it != operator_names.end()) {
			operator_name_out = it->second;
		} else {
			return ParseResult::error("Unsupported operator overload: operator" + std::string(operator_symbol), operator_symbol_token);
		}
	}
	// Check for operator new, delete, new[], delete[]
	else if (peek().is_keyword() &&
			 (peek() == "new"_tok || peek() == "delete"_tok)) {
		std::string_view keyword_value = peek_info().value();
		advance(); // consume 'new' or 'delete'

		// Check for array version: new[] or delete[]
		bool is_array = false;
		if (peek() == "["_tok) {
			advance(); // consume '['
			if (peek() == "]"_tok) {
				advance(); // consume ']'
				is_array = true;
			} else {
				return ParseResult::error("Expected ']' after 'operator " + std::string(keyword_value) + "['", operator_keyword_token);
			}
		}

		// Build operator name
		if (keyword_value == "new") {
			static constexpr std::string_view op_new = "operator new";
			static constexpr std::string_view op_new_array = "operator new[]";
			operator_name_out = is_array ? op_new_array : op_new;
		} else {
			static constexpr std::string_view op_delete = "operator delete";
			static constexpr std::string_view op_delete_array = "operator delete[]";
			operator_name_out = is_array ? op_delete_array : op_delete;
		}
	}
	// Check for user-defined literal operator: operator""suffix or operator "" suffix
	else if (peek().is_string_literal()) {
		Token string_token = peek_info();
		advance(); // consume ""

		// Parse the suffix identifier
		if (peek().is_identifier()) {
			std::string_view suffix = peek_info().value();
			advance(); // consume suffix

			StringBuilder op_name_builder;
			operator_name_out = op_name_builder.append("operator\"\"").append(suffix).commit();
		} else {
			return ParseResult::error("Expected identifier suffix after operator\"\"", string_token);
		}
	} else {
		// Try to parse conversion operator: operator type()
		auto type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}
		if (!type_result.node().has_value()) {
			return ParseResult::error("Expected type specifier after 'operator' keyword", operator_keyword_token);
		}

		// Now expect "()"
		if (peek() != "("_tok) {
			return ParseResult::error("Expected '(' after conversion operator type", operator_keyword_token);
		}
		advance(); // consume '('

		if (peek() != ")"_tok) {
			return ParseResult::error("Expected ')' after '(' in conversion operator", operator_keyword_token);
		}
		advance(); // consume ')'

		// Create operator name like "operator int" using StringBuilder
		const TypeSpecifierNode& conversion_type_spec = type_result.node()->as<TypeSpecifierNode>();
		StringBuilder op_name_builder;
		op_name_builder.append("operator ");
		op_name_builder.append(conversion_type_spec.getReadableString());
		operator_name_out = op_name_builder.commit();
	}

	return std::nullopt; // success
}

// Shared helper: parse a qualified operator call after the 'operator' keyword has been
// consumed.  Builds the operator name (e.g. "operator=", "operator()"), parses arguments
// if followed by '(', and returns a CallExprNode.  `context_token` is used for
// location information in the generated AST nodes.
ParseResult Parser::parse_qualified_operator_call(const Token& context_token, std::span<const StringType<32>> namespaces) {
	// Build operator name using the shared helper
	std::string_view op_name;
	if (auto err = parse_operator_name(context_token, op_name)) {
		return std::move(*err);
	}
	Token op_token(Token::Type::Identifier, op_name,
				   context_token.line(), context_token.column(), context_token.file_index());
	// Resolve namespace qualification
	NamespaceHandle ns_handle = namespaces.empty()
									? NamespaceRegistry::GLOBAL_NAMESPACE
									: gSymbolTable.resolve_namespace_handle(namespaces);
	// Check for function call
	if (peek() == "("_tok) {
		advance(); // consume '('
		auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
			.handle_pack_expansion = true,
			.collect_types = true,
			.expand_simple_packs = false});
		if (!args_result.success) {
			return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
		}
		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after operator call arguments", current_token_);
		}
		const std::string_view qualified_name =
			buildQualifiedNameFromStrings(namespaces, op_name);
		std::vector<TypeSpecifierNode> arg_types;
		const bool has_arg_types =
			tryCollectOrdinaryDirectCallArgTypes(
				args_result.args,
				&arg_types);
		const bool has_deferred_qualified_call_args =
			argsHaveDeferredTemplateDependency(
				args_result.args,
				currentTemplateParamNames()) ||
			argTypesAreDeferredTemplateDependent(
				arg_types,
				currentTemplateParamNames());

		std::optional<ASTNode> identifierType;
		if (ns_handle.isValid() &&
			has_arg_types) {
			QualifiedIdentifierNode qual_id(ns_handle, op_token);
			if (std::optional<ParseResult> qualified_lookup_result =
					tryQualifiedPhase1Lookup(
						qual_id,
						qualified_name,
						std::nullopt,
						has_deferred_qualified_call_args,
						arg_types,
						args_result.args,
						identifierType);
				qualified_lookup_result.has_value()) {
				return *qualified_lookup_result;
			}
			if (!identifierType.has_value()) {
				if (std::optional<ASTNode> instantiated_template =
						try_instantiate_template(
							qualified_name,
							arg_types);
					instantiated_template.has_value()) {
					identifierType = *instantiated_template;
				}
			}
		}

		std::optional<ExpressionNode> result_expr;
		if (identifierType.has_value()) {
			result_expr = makeCallExprFromNode(
				*identifierType,
				std::move(args_result.args),
				op_token);
			if (identifierType->is<FunctionDeclarationNode>()) {
				const FunctionDeclarationNode& func_decl =
					identifierType->as<FunctionDeclarationNode>();
				attachResolvedQualifiedDirectCallMetadata(
					*result_expr,
					current_template_definition_lookup_context_,
					op_token,
					arg_types,
					has_deferred_qualified_call_args,
					func_decl,
					qualified_name);
			} else if (!qualified_name.empty()) {
				setCallQualifiedName(*result_expr, qualified_name);
			}
		} else {
			auto type_spec = emplace_node<TypeSpecifierNode>(
				TypeIndex{}.withCategory(TypeCategory::Auto),
				SizeInBits{0},
				op_token,
				CVQualifier::None,
				ReferenceQualifier::None);
			auto& op_decl =
				emplace_node<DeclarationNode>(type_spec, op_token)
					.as<DeclarationNode>();
			result_expr =
				makeDirectCallExpr(
					op_decl,
					std::move(args_result.args),
					op_token);
			if (!qualified_name.empty()) {
				if (ns_handle.isValid() &&
					((current_template_definition_lookup_context_ != nullptr &&
					  current_template_definition_lookup_context_->is_valid()) ||
					 parsing_template_depth_ > 0 ||
					 hasActiveTemplateParameters())) {
					std::optional<TemplateDefinitionLookupContext>
						deferred_definition_lookup_context;
					StringHandle current_instantiation_name{};
					if (!member_function_context_stack_.empty()) {
						current_instantiation_name =
							member_function_context_stack_.back().struct_name;
					} else if (!struct_parsing_context_stack_.empty() &&
							   !struct_parsing_context_stack_.back().struct_name.empty()) {
						current_instantiation_name =
							StringTable::getOrInternStringHandle(
								struct_parsing_context_stack_.back().struct_name);
					}
					deferred_definition_lookup_context =
						buildDefinitionLookupContextFromToken(
							op_token,
							current_instantiation_name);
					const TemplateDefinitionLookupContext* definition_lookup_context =
						deferred_definition_lookup_context.has_value()
							? &*deferred_definition_lookup_context
							: current_template_definition_lookup_context_;
					attachDeferredQualifiedDirectCallMetadata(
						*result_expr,
						definition_lookup_context,
						op_token,
						qualified_name,
						nullptr);
				} else {
					setCallQualifiedName(*result_expr, qualified_name);
				}
			}
		}

		auto result = emplace_node<ExpressionNode>(std::move(*result_expr));
		return ParseResult::success(result);
	}
	// Not a call — return the operator name as a (qualified) identifier
	if (!namespaces.empty()) {
		auto result = emplace_node<ExpressionNode>(QualifiedIdentifierNode(ns_handle, op_token));
		return ParseResult::success(result);
	}
	auto result = emplace_node<ExpressionNode>(IdentifierNode(op_token));
	return ParseResult::success(result);
}

bool Parser::looksLikeDependentMemberTemplateWithoutKeyword() {
	if (peek() != "<"_tok) {
		return false;
	}

	SaveHandle missing_template_kw_start = save_token_position();
	const SaveHandle saved_failed_handle =
		last_failed_template_arg_parse_handle_;
	auto saved_pending_args = pending_explicit_template_args_;

	last_failed_template_arg_parse_handle_ = SIZE_MAX;
	std::vector<ASTNode> missing_template_arg_nodes;
	auto missing_template_args =
		parse_explicit_template_arguments(&missing_template_arg_nodes);
	const bool looks_like_dependent_member_template =
		missing_template_args.has_value() &&
		(peek() == "("_tok || peek() == "::"_tok);

	restore_token_position(missing_template_kw_start);
	last_failed_template_arg_parse_handle_ = saved_failed_handle;
	pending_explicit_template_args_ = std::move(saved_pending_args);
	return looks_like_dependent_member_template;
}

Parser::AliasTemplateMaterializationResult Parser::materializePrimaryTemplateOwnerForLookup(
	std::string_view primary_template_name,
	std::string_view fallback_template_name,
	std::span<const TemplateTypeArg> template_args) {
	if (auto current_instantiation =
			tryResolveCurrentInstantiationTemplateOwner(primary_template_name, template_args);
		current_instantiation.has_value()) {
		return *current_instantiation;
	}

	const auto try_materialize_candidate =
		[&](std::string_view candidate_name) -> AliasTemplateMaterializationResult {
		if (candidate_name.empty()) {
			return {};
		}

		const StringHandle candidate_handle =
			StringTable::getOrInternStringHandle(candidate_name);
		const TemplateNameLookupKind lookup_kind =
			candidate_name.find("::") != std::string_view::npos
				? TemplateNameLookupKind::Qualified
				: TemplateNameLookupKind::Ordinary;
		TemplateNameLookupResult lookup_result = gTemplateRegistry.lookupTemplateName(
			buildTemplateNameLookupRequest(
				candidate_handle,
				lookup_kind,
				false));

		if (lookup_result.hasAliasTemplate()) {
			return materializeTemplateInstantiationForLookup(candidate_name, template_args);
		}

		auto template_entry =
			lookup_result.firstDeclarationOfKind(TemplateDeclarationKind::ClassTemplate);
		if (!template_entry.has_value() ||
			!template_entry->is<TemplateClassDeclarationNode>()) {
			// Qualified member class-template spellings resolve through
			// published identity first so same-spelling member primaries
			// under different owners materialize their own instances and
			// member calls never share a conflated owner; the registry
			// lookup remains the fail-closed fallback.
			template_entry = findClassTemplatePatternBySpelling(candidate_name);
		}
		if (!template_entry.has_value() || !template_entry->is<TemplateClassDeclarationNode>()) {
			return {};
		}

		AliasTemplateMaterializationResult result;
		std::vector<TemplateTypeArg> completed_args(template_args.begin(), template_args.end());
		const auto& candidate_primary = template_entry->as<TemplateClassDeclarationNode>();
		const auto& template_params = candidate_primary.template_parameters();
		const std::vector<std::string_view> template_param_names =
			buildTemplateParamNames(template_params);
		for (size_t param_idx = completed_args.size(); param_idx < template_params.size(); ++param_idx) {
			const TemplateParameterNode& param = template_params[param_idx];
			if (param.is_variadic()) {
				continue;
			}
			if (!param.has_default()) {
				break;
			}

			const ASTNode& default_node = param.default_value();
			TemplateArgumentVector inline_completed_args =
				toInlineTemplateArgs(completed_args);
			if (param.kind() == TemplateParameterKind::Type &&
				default_node.is<TypeSpecifierNode>()) {
				ASTNode substituted_default_node = default_node;
				if (!inline_completed_args.empty()) {
					substituted_default_node = substituteTemplateParameters(
						default_node,
						template_params,
						inline_completed_args);
				}
				if (substituted_default_node.is<TypeSpecifierNode>()) {
					completed_args.push_back(
						TemplateTypeArg(substituted_default_node.as<TypeSpecifierNode>()));
				}
			} else if (param.kind() == TemplateParameterKind::NonType &&
					   default_node.is<ExpressionNode>()) {
				if (auto evaluated_default = substituteAndEvaluateNonTypeDefault(
						default_node,
						template_params,
						std::span<const TemplateTypeArg>(
							completed_args.data(),
							completed_args.size()),
						template_param_names);
					evaluated_default.has_value()) {
					completed_args.push_back(*evaluated_default);
				}
			}
		}

		// If the specialization name is already present in the type map (including
		// in-progress instantiations), reuse it directly instead of re-entering
		// class-template instantiation. This prevents spurious cycle hits for
		// current-instantiation qualified lookups like `Derived<T>::template Inner<U>`.
		std::string_view predicted_instantiated_name =
			get_instantiated_class_name(candidate_name, completed_args);
		if (!predicted_instantiated_name.empty()) {
			StringHandle predicted_handle =
				StringTable::getOrInternStringHandle(predicted_instantiated_name);
			ClassInstantiationCache candidate_cache{};
			candidate_cache.identity = tryClassInstantiationIdentity(&candidate_primary, completed_args, hasTemplatedClassOwner(candidate_name));
			if (const TypeInfo* existing_type = findTypeByName(predicted_handle); existing_type && candidate_cache.matches(*existing_type)) {
				result.instantiated_name = predicted_instantiated_name;
				result.resolved_type_info = existing_type;
				if (!candidate_cache.identity) {
					const auto stem = StringTable::getOrInternStringHandle(getClassTemplateInstanceKeyStem(candidate_name));
					candidate_cache.flat = FlashCpp::makeInstantiationKey(stem, completed_args);
				}
				const auto cached = candidate_cache.find();
				if (template_instantiation_mode_ != TemplateInstantiationMode::ShapeOnly && cached && cached->declaration.is<StructDeclarationNode>() &&
					cached->declaration.as<StructDeclarationNode>().is_shape_only()) {
					const auto upgraded = try_instantiate_class_template(candidate_name, completed_args, false);
					auto declaration = upgraded.declaration;
					if (!declaration) {
						if (const auto refreshed = candidate_cache.find()) {
							declaration = refreshed->declaration;
						}
					}
					if (declaration && declaration->is<StructDeclarationNode>() && !declaration->as<StructDeclarationNode>().is_shape_only()) {
						result.instantiated_struct_node = declaration;
					}
					if (upgraded.typeInfo()) {
						result.resolved_type_info = upgraded.typeInfo();
					}
				}
				return result;
			}
		}

		if (candidate_name.find("::") != std::string_view::npos &&
			gTemplateRegistry.getOuterTemplateBinding(candidate_name) == nullptr) {
			if (const size_t owner_sep = candidate_name.rfind("::");
				owner_sep != std::string_view::npos && owner_sep > 0) {
				const std::string_view owner_template_name =
					candidate_name.substr(0, owner_sep);
				if (auto owner_template_node =
						gTemplateRegistry.lookupTemplate(owner_template_name);
					owner_template_node.has_value() &&
					owner_template_node->is<TemplateClassDeclarationNode>()) {
					const auto& owner_template_params =
						owner_template_node->as<TemplateClassDeclarationNode>()
							.template_parameters();
					OuterTemplateBinding substitution_outer_binding;
					for (const TemplateParameterNode& owner_param : owner_template_params) {
						for (const TemplateParamSubstitution& substitution :
							 template_param_substitutions_) {
							if (substitution.param_name != owner_param.nameHandle()) {
								continue;
							}
							TemplateTypeArg substitution_arg;
							if (substitution.is_type_param) {
								substitution_arg = substitution.substituted_type;
							} else if (substitution.is_template_template_param &&
									   substitution.concrete_template_name.isValid()) {
								substitution_arg = TemplateTypeArg::makeTemplate(
									substitution.concrete_template_name);
								substitution_arg.template_decl_id = substitution.concrete_template_decl_id;
								substitution_arg.template_owner_specialization = substitution.concrete_template_owner;
							} else if (substitution.is_value_param) {
								if (substitution.typed_value_identity.has_value()) {
									substitution_arg = TemplateTypeArg::makeValueIdentity(
										*substitution.typed_value_identity);
								} else {
									substitution_arg = TemplateTypeArg(
										substitution.value,
										substitution.value_type);
								}
							} else {
								continue;
							}
							substitution_outer_binding.params.push_back(
								ASTNode::emplace_node<TemplateParameterNode>(owner_param));
							substitution_outer_binding.param_names.push_back(
								owner_param.nameHandle());
							substitution_outer_binding.param_args.push_back(
								substitution_arg);
							substitution_outer_binding.all_args.push_back(
								substitution_arg);
							break;
						}
					}
					if (!substitution_outer_binding.param_names.empty()) {
						gTemplateRegistry.registerOuterTemplateBinding(
							StringTable::getOrInternStringHandle(candidate_name),
							std::move(substitution_outer_binding));
					}
				}
			}
		}

		auto instance = try_instantiate_class_template(candidate_name, completed_args, false);
		result.instantiated_struct_node = instance.declaration;
		result.instantiated_name = instance.name().isValid() ? instance.name().view() : get_instantiated_class_name(candidate_name, completed_args);
		result.resolved_type_info = instance.typeInfo();
		if (result.resolved_type_info == nullptr && !result.instantiated_name.empty()) {
			result.resolved_type_info = findTypeByName(StringTable::getOrInternStringHandle(result.instantiated_name));
		}
		return result;
	};

	AliasTemplateMaterializationResult materialized_owner =
		try_materialize_candidate(primary_template_name);
	if (!materialized_owner.instantiated_name.empty() ||
		materialized_owner.resolved_type_info != nullptr) {
		return materialized_owner;
	}
	if (fallback_template_name.empty() || fallback_template_name == primary_template_name) {
		return materialized_owner;
	}
	return try_materialize_candidate(fallback_template_name);
}

Parser::AliasTemplateMaterializationResult Parser::materializePrimaryTemplateOwnerForConstructorLookup(
	std::string_view primary_template_name,
	std::string_view fallback_template_name,
	std::span<const TemplateTypeArg> template_args) {
	if (auto current_instantiation =
			tryResolveCurrentInstantiationTemplateOwner(primary_template_name, template_args);
		current_instantiation.has_value()) {
		return *current_instantiation;
	}

	AliasTemplateMaterializationResult materialized_owner =
		materializePrimaryTemplateOwnerForLookup(
			primary_template_name,
			fallback_template_name,
			template_args);
	if (materialized_owner.instantiated_struct_node.has_value() &&
		materialized_owner.instantiated_struct_node->is<StructDeclarationNode>()) {
		registerAndNormalizeLateMaterializedTopLevelNode(
			*materialized_owner.instantiated_struct_node);
	}
	return materialized_owner;
}

ASTNode makeFunctionalCastTypeSpecifierNode(
	const TypeInfo& instantiated_type_info,
	const Token& inst_type_token) {
	const TypeCategory instantiated_category =
		instantiated_type_info.isStruct()
			? TypeCategory::Struct
			: instantiated_type_info.typeEnum();
	TypeIndex inst_type_index =
		instantiated_type_info.registeredTypeIndex().withCategory(instantiated_category);
	if (!inst_type_index.is_valid()) {
		throw InternalError(
			"Functional cast materialized a class template without TypeIndex identity");
	}
	return ASTNode::emplace_node<TypeSpecifierNode>(
		inst_type_index,
		instantiated_type_info.sizeInBits(),
		inst_type_token,
		CVQualifier::None,
		ReferenceQualifier::None);
}

ParseResult Parser::parseMaterializedTemplateFunctionalCast(
	const AliasTemplateMaterializationResult& materialized_owner,
	const Token& source_token) {
	std::string_view instantiated_type_name = materialized_owner.instantiated_name;
	const TypeInfo* instantiated_type_info = materialized_owner.resolved_type_info;
	if (!instantiated_type_name.empty()) {
		AliasTemplateMaterializationResult canonical_owner =
			resolveCanonicalInstantiatedOwnerForLookup(instantiated_type_name);
		if (!canonical_owner.instantiated_name.empty()) {
			instantiated_type_name = canonical_owner.instantiated_name;
		}
		if (canonical_owner.resolved_type_info != nullptr) {
			instantiated_type_info = canonical_owner.resolved_type_info;
		}
	}
	if (instantiated_type_name.empty()) {
		return ParseResult::error(
			"Failed to materialize class template for functional-style cast",
			source_token);
	}
	if (instantiated_type_info == nullptr) {
		instantiated_type_info = findTypeByName(
			StringTable::getOrInternStringHandle(instantiated_type_name));
	}

	advance(); // consume '('

	auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
		.handle_pack_expansion = true,
		.collect_types = false,
		.expand_simple_packs = true});
	if (!args_result.success) {
		return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
	}
	ChunkedVector<ASTNode> args = std::move(args_result.args);

	if (!consume(")"_tok)) {
		return ParseResult::error("Expected ')' after constructor arguments", current_token_);
	}

	Token inst_type_token(
		Token::Type::Identifier,
		instantiated_type_name,
		source_token.line(),
		source_token.column(),
		source_token.file_index());
	if (instantiated_type_info == nullptr) {
		throw InternalError(
			"Functional cast materialized a class template without TypeInfo identity");
	}
	ASTNode type_spec_node = makeFunctionalCastTypeSpecifierNode(
		*instantiated_type_info,
		inst_type_token);

	auto result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), inst_type_token));
	return ParseResult::success(result);
}

static const EntityRecord& publishedCallbackTarget(EntityId target) {
	const auto& declarations = requireFrontendContext().declarationBuilder();
	if (!target || target.value > declarations.entityCount()) {
		throw InternalError("Function pointer template argument has no published target");
	}
	const auto& record = declarations.entity(target);
	if (record.kind != static_cast<uint8_t>(DeclKind::Function) || !namespaceHandleFromOwnerId(record.owner_id).isValid()) {
		throw InternalError("Function pointer template argument does not name a namespace function");
	}
	return record;
}

static std::optional<ASTNode> lookupCallbackTarget(const FlashCpp::NonTypeValueIdentity& identity) {
	if (!identity.object_target) {
		return gSymbolTable.lookup(identity.entity_name);
	}
	const auto& target = publishedCallbackTarget(identity.object_target);
	auto symbol = gSymbolTable.findNamespaceFunction(namespaceHandleFromOwnerId(target.owner_id), target.name, target.id);
	if (!symbol) {
		throw InternalError("Published function pointer template argument lost its declaration");
	}
	return symbol;
}

ASTNode Parser::buildTemplateCallbackCall(const FlashCpp::NonTypeValueIdentity& identity, ChunkedVector<ASTNode>&& args, const Token& token) {
	const auto symbol = lookupCallbackTarget(identity);
	if (!symbol || !symbol->is<FunctionDeclarationNode>()) {
		throw CompileError("Function pointer template argument did not resolve to a function");
	}
	const auto& target = symbol->as<FunctionDeclarationNode>();
	ASTNode result = emplace_node<ExpressionNode>(makeResolvedCallExpr(target, std::move(args), token));
	auto& expression = result.as<ExpressionNode>();
	const auto& arguments = std::get<CallExprNode>(expression).arguments();
	std::vector<TypeSpecifierNode> arg_types;
	if (tryCollectOrdinaryDirectCallArgTypes(arguments, &arg_types)) {
		const bool dependent = argsHaveDeferredTemplateDependency(arguments, currentTemplateParamNames()) ||
			argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());
		attachResolvedOrdinaryDirectCallMetadata(expression, current_template_definition_lookup_context_, token, arg_types, dependent, target, true, false);
	}
	return result;
}

ASTNode Parser::buildTemplateMemberPointerExpression(StringHandle owner, StringHandle member, const Token& source) {
	// Rebuild the qualified address expression for the legacy AST. The ABI
	// encoder uses the canonical member pointer stored on the argument.
	const auto components = splitQualifiedNamespace(owner.view());
	const NamespaceHandle scope = gNamespaceRegistry.getOrCreatePath(NamespaceRegistry::GLOBAL_NAMESPACE, components);
	if (!scope.isValid() || scope.isGlobal()) {
		throw InternalError("Member pointer template argument has no class scope");
	}
	Token member_token(Token::Type::Identifier, member.view(), source.line(), source.column(), source.file_index());
	Token amp_token(Token::Type::Operator, "&"sv, source.line(), source.column(), source.file_index());
	ASTNode qualified_member = emplace_node<ExpressionNode>(QualifiedIdentifierNode(scope, member_token));
	return emplace_node<ExpressionNode>(UnaryOperatorNode(amp_token, qualified_member, true));
}

bool Parser::trySubstituteValueTemplateParameterExpression(
	StringHandle param_name,
	const Token& source_token,
	std::optional<ASTNode>& result) {
	for (const auto& subst : template_param_substitutions_) {
		if (subst.param_name != param_name || !subst.is_value_param) {
			continue;
		}
		if (subst.typed_value_identity.has_value()) {
			const auto& identity = *subst.typed_value_identity;
			const auto kind = identity.kind;
			if (kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass) {
				// Preserve the named object expression so later constexpr evaluation can
				// perform member access on the structural NTTP value.
				result = emplace_node<ExpressionNode>(
					TemplateParameterReferenceNode(param_name, source_token));
				FLASH_LOG(Templates, Trace, "Preserved structural class NTTP '", param_name, "' for constexpr member access");
				return true;
			}
			if ((kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer ||
				 kind == FlashCpp::NonTypeValueIdentityKind::Reference ||
				 kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) &&
				identity.entity_name.isValid()) {
				std::string_view entity_name_view = StringTable::getStringView(identity.entity_name);
				Token entity_token(Token::Type::Identifier, entity_name_view,
					source_token.line(), source_token.column(),
					source_token.file_index());
				Token amp_token(Token::Type::Operator, "&"sv,
					source_token.line(), source_token.column(),
					source_token.file_index());
				ASTNode entity_id;
				if (kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer && identity.object_target) {
					if (peek() == "("_tok) {
						// Keep the parameter reference until the call parser has its arguments.
						return false;
					}
					const auto& target = publishedCallbackTarget(identity.object_target);
					entity_id = emplace_node<ExpressionNode>(QualifiedIdentifierNode(namespaceHandleFromOwnerId(target.owner_id), entity_token));
				} else {
					entity_id = emplace_node<ExpressionNode>(createBoundIdentifier(entity_token));
				}
				result = emplace_node<ExpressionNode>(UnaryOperatorNode(amp_token, entity_id, true));
				FLASH_LOG(Templates, Trace, "Substituted pointer/reference/function-pointer NTTP '", param_name,
					"' with &", entity_name_view);
				return true;
			}
			if (kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && identity.member_name.isValid() && identity.member_class_name.isValid()) {
				result = buildTemplateMemberPointerExpression(identity.member_class_name, identity.member_name, source_token);
				return true;
			}
		}
		StringBuilder value_str;
		value_str.append(subst.value);
		std::string_view value_view = value_str.commit();
		Token num_token(Token::Type::Literal, value_view,
			source_token.line(), source_token.column(),
			source_token.file_index());
		result = emplace_node<ExpressionNode>(
			NumericLiteralNode(num_token,
				static_cast<unsigned long long>(subst.value),
				subst.value_type,
				TypeQualifier::None,
				get_type_size_bits(subst.value_type)));
		FLASH_LOG(Templates, Trace, "Substituted template parameter '", param_name,
			"' with value ", subst.value);
		return true;
	}
	return false;
}

bool Parser::isInjectedClassTemplateBeingDefined(StringHandle name) const {
	// C++20 [class.pre] / [temp.local]: while a class template definition is open, its
	// injected-class-name is in scope and may be used as a template-name. Match the
	// entity being defined by StringHandle / struct-node identity, not by spelling.
	if (!name.isValid() || !parsing_template_class_) {
		return false;
	}

	auto matches_defining_struct = [&](const StructDeclarationNode* struct_node) {
		if (struct_node == nullptr) {
			return false;
		}
		return struct_node->name() == name || struct_node->semantic_name() == name;
	};

	for (auto it = struct_parsing_context_stack_.rbegin();
		 it != struct_parsing_context_stack_.rend();
		 ++it) {
		if (matches_defining_struct(it->struct_node)) {
			return true;
		}
	}
	if (!member_function_context_stack_.empty() &&
		matches_defining_struct(member_function_context_stack_.back().struct_node)) {
		return true;
	}
	return false;
}

bool Parser::templateNameDenotesTypeProducingTemplate(StringHandle name) const {
	// C++20 [temp.names] + [expr.type.conv]: after lookup, a template-name that names a
	// class template or alias template produces a type. A name that only names a function
	// template does not — `f<Args>(x)` remains a call.
	if (!name.isValid()) {
		return false;
	}

	auto lookup_denotes_type_template = [&](StringHandle lookup_name) {
		if (!lookup_name.isValid()) {
			return false;
		}
		TemplateNameLookupResult lookup = gTemplateRegistry.lookupTemplateName(
			buildTemplateNameLookupRequest(
				lookup_name,
				TemplateNameLookupKind::Ordinary,
				false));
		return lookup.hasClassTemplate() || lookup.hasAliasTemplate();
	};

	if (lookup_denotes_type_template(name)) {
		return true;
	}

	NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
	if (!current_namespace.isGlobal()) {
		StringHandle qualified_handle =
			gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, name);
		if (lookup_denotes_type_template(qualified_handle)) {
			return true;
		}
	}

	return isInjectedClassTemplateBeingDefined(name);
}

Parser::AliasTemplateMaterializationResult
Parser::ensureIncompleteClassTemplateSpecializationPlaceholder(
	std::string_view template_name,
	std::span<const TemplateTypeArg> template_args) {
	AliasTemplateMaterializationResult result;
	std::string_view instantiated_name =
		get_instantiated_class_name(template_name, template_args);
	if (instantiated_name.empty()) {
		return result;
	}

	const StringHandle instantiated_handle = StringTable::getOrInternStringHandle(instantiated_name);
	const auto existing = getTypesByNameMap().find(instantiated_handle);
	TypeInfo* info = existing == getTypesByNameMap().end() ? nullptr : existing->second;
	result.instantiated_name = instantiated_name;
	if (info && info->isTemplateInstantiation()) {
		result.resolved_type_info = info;
		return result;
	}
	if (!info) {
		info = &add_empty_type_entry().info;
		info->fallback_size_bits_ = 0;
		info->name_ = instantiated_handle;
		getTypesByNameMap()[instantiated_handle] = info;
	}
	info->is_incomplete_instantiation_ = true;
	if (info->placeholder_kind_ == DependentPlaceholderKind::None) {
		info->placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
	}

	const auto* primary = findPrimaryClassTemplateForStamping(StringTable::getOrInternStringHandle(template_name));
	auto template_args_info = primary ? collectBoundClassArguments(primary->template_parameters(), template_args) : toTemplateArgInfoList(template_args);
	TemplateParamNameVector placeholder_param_names;
	if (primary) {
		const auto& params = primary->template_parameters();
		const size_t count = std::min(params.size(), template_args.size());
		placeholder_param_names.reserve(count);
		for (size_t i = 0; i < count; ++i) {
			placeholder_param_names.push_back(params[i].nameHandle());
		}
	} else {
		for (StringHandle param_name : currentTemplateParamNames()) {
			placeholder_param_names.push_back(param_name);
		}
	}
	info->setTemplateInstantiationInfo(
		QualifiedIdentifier::fromQualifiedName(template_name, gSymbolTable.get_current_namespace_handle()),
		template_args_info, publishedPrimaryId(primary));
	info->setInstantiationContext(std::move(placeholder_param_names), template_args_info, nullptr);

	FLASH_LOG_FORMAT(
		Templates,
		Debug,
		"Created incomplete class-template construction placeholder '{}' base='{}' args={}",
		instantiated_name,
		template_name,
		template_args_info.size());

	result.resolved_type_info = info;
	return result;
}

Parser::AliasTemplateMaterializationResult Parser::materializeTemplateTypeForConstruction(
	std::string_view template_name,
	std::span<const TemplateTypeArg> template_args) {
	if (auto current_instantiation =
			tryResolveCurrentInstantiationTemplateOwner(template_name, template_args);
		current_instantiation.has_value()) {
		return *current_instantiation;
	}

	AliasTemplateMaterializationResult owner =
		materializePrimaryTemplateOwnerForConstructorLookup(
			template_name,
			{},
			template_args);
	if (owner.resolved_type_info != nullptr) {
		return owner;
	}

	AliasTemplateMaterializationResult lookup =
		materializeTemplateInstantiationForLookup(template_name, template_args);
	if (lookup.resolved_type_info != nullptr) {
		return lookup;
	}

	// Incomplete specialization placeholder when the class/alias template is known by
	// lookup or is the injected-class-name of the definition currently open, but full
	// [temp.inst] cannot run yet (e.g. primary still being parsed).
	const StringHandle template_name_handle =
		StringTable::getOrInternStringHandle(template_name);
	const bool may_need_incomplete_placeholder =
		templateNameDenotesTypeProducingTemplate(template_name_handle);
	if (may_need_incomplete_placeholder) {
		return ensureIncompleteClassTemplateSpecializationPlaceholder(
			template_name,
			template_args);
	}

	if (!lookup.instantiated_name.empty()) {
		return lookup;
	}
	return owner;
}

ParseResult Parser::parseExplicitTemplateTypeConstruction(
	const Token& identifier_token,
	const TemplateArgumentVector& explicit_template_args,
	ExplicitTemplateConstructionDelimiter delimiter) {
	const bool is_brace =
		delimiter == ExplicitTemplateConstructionDelimiter::Brace;
	if (is_brace ? peek() != "{"_tok : peek() != "("_tok) {
		return ParseResult::error(
			is_brace
				? "Expected '{' for template type construction"
				: "Expected '(' for template type construction",
			identifier_token);
	}
	// This template-id belongs to the constructed type, not an enclosing call.
	pending_explicit_template_args_.reset();

	bool has_dependent_args = false;
	for (const TemplateTypeArg& arg : explicit_template_args) {
		if (arg.is_dependent || arg.is_pack) {
			has_dependent_args = true;
			break;
		}
	}

	FLASH_LOG_FORMAT(
		Parser,
		Debug,
		"Explicit template type construction for '{}' delimiter={} dependent_args={}",
		identifier_token.value(),
		is_brace ? "brace" : "paren",
		has_dependent_args);

	if (is_brace && !has_dependent_args) {
		AliasTemplateMaterializationResult materialized_type = materializeTemplateTypeForConstruction(identifier_token.value(), explicit_template_args);
		if (materialized_type.resolved_type_info != nullptr) {
			Token type_token(Token::Type::Identifier, materialized_type.instantiated_name, identifier_token.line(),
				identifier_token.column(), identifier_token.file_index());
			ASTNode type_node = makeFunctionalCastTypeSpecifierNode(*materialized_type.resolved_type_info, type_token);
			const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();
			if (is_struct_type(type_spec.category()) && !type_spec.is_array() && type_spec.runtime_pointer_depth() == 0) {
				return parseResolvedClassConstruction(type_token, type_spec.type_index(), SizeInBits{type_spec.size_in_bits()});
			}
		}
	}

	advance(); // consume '(' or '{'

	ChunkedVector<ASTNode> args;
	while (!peek().is_eof() &&
		   (is_brace ? peek() != "}"_tok : peek() != ")"_tok)) {
		ParseResult arg_result =
			parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return arg_result;
		}
		if (auto node = arg_result.node()) {
			args.push_back(*node);
		}

		if (peek() == ","_tok) {
			advance(); // consume ','
		} else if (is_brace ? peek() != "}"_tok : peek() != ")"_tok) {
			return ParseResult::error(
				is_brace
					? "Expected ',' or '}' in brace initializer"
					: "Expected ',' or ')' in constructor arguments",
				current_token_);
		}
	}

	if (!(is_brace ? consume("}"_tok) : consume(")"_tok))) {
		return ParseResult::error(
			is_brace
				? "Expected '}' after brace initializer"
				: "Expected ')' after constructor arguments",
			current_token_);
	}

	if (has_dependent_args) {
		TemplateArgInfoVector dependent_template_args =
			toTemplateArgInfoList(explicit_template_args);
		StringBuilder dependent_type_builder;
		dependent_type_builder.append(identifier_token.value());
		dependent_type_builder.append("<");
		for (size_t i = 0; i < dependent_template_args.size(); ++i) {
			if (i != 0) {
				dependent_type_builder.append(", ");
			}
			appendDependentTemplateArgSpelling(
				dependent_type_builder,
				dependent_template_args[i]);
		}
		dependent_type_builder.append(">");
		StringHandle dependent_type_handle =
			StringTable::getOrInternStringHandle(dependent_type_builder.commit());
		TypeInfo* dependent_type_info = nullptr;
		auto dependent_type_it = getTypesByNameMap().find(dependent_type_handle);
		if (dependent_type_it != getTypesByNameMap().end()) {
			dependent_type_info = dependent_type_it->second;
		}
		if (dependent_type_info == nullptr) {
			dependent_type_info = &add_template_param_type(
				dependent_type_handle,
				TypeCategory::Template,
				0);
		}
		QualifiedIdentifier base_template_name =
			QualifiedIdentifier::fromQualifiedName(
				identifier_token.value(),
				gSymbolTable.get_current_namespace_handle());
		dependent_type_info->setTemplateInstantiationInfo(
			base_template_name,
			dependent_template_args,
			TemplateDeclId{});
		dependent_type_info->setInstantiationContext(
			{},
			dependent_template_args,
			nullptr);
		auto dependent_type_node = emplace_node<TypeSpecifierNode>(
			dependent_type_info->registeredTypeIndex().withCategory(TypeCategory::Template),
			0,
			identifier_token,
			CVQualifier::None,
			ReferenceQualifier::None);
		return ParseResult::success(emplace_node<ExpressionNode>(
			ConstructorCallNode(
				dependent_type_node,
				std::move(args),
				identifier_token)));
	}

	AliasTemplateMaterializationResult materialized_type =
		materializeTemplateTypeForConstruction(
			identifier_token.value(),
			explicit_template_args);
	if (materialized_type.instantiated_name.empty() ||
		materialized_type.resolved_type_info == nullptr) {
		return ParseResult::error(
			"Template instantiation failed or type not found",
			identifier_token);
	}

	AliasTemplateMaterializationResult canonical_owner =
		resolveCanonicalInstantiatedOwnerForLookup(materialized_type.instantiated_name);
	std::string_view instantiated_type_name = materialized_type.instantiated_name;
	const TypeInfo* instantiated_type_info = materialized_type.resolved_type_info;
	if (!canonical_owner.instantiated_name.empty()) {
		instantiated_type_name = canonical_owner.instantiated_name;
	}
	if (canonical_owner.resolved_type_info != nullptr) {
		instantiated_type_info = canonical_owner.resolved_type_info;
	}
	if (instantiated_type_info == nullptr) {
		instantiated_type_info = findTypeByName(
			StringTable::getOrInternStringHandle(instantiated_type_name));
	}
	if (instantiated_type_info == nullptr) {
		return ParseResult::error(
			"Template instantiation failed or type not found",
			identifier_token);
	}

	Token inst_type_token(
		Token::Type::Identifier,
		instantiated_type_name,
		identifier_token.line(),
		identifier_token.column(),
		identifier_token.file_index());
	ASTNode type_spec_node = makeFunctionalCastTypeSpecifierNode(
		*instantiated_type_info,
		inst_type_token);

	return ParseResult::success(emplace_node<ExpressionNode>(
		ConstructorCallNode(type_spec_node, std::move(args), inst_type_token)));
}

ParseResult Parser::tryParseExplicitTemplateTypeConstruction(
	const Token& identifier_token,
	const TemplateArgumentVector& explicit_template_args) {
	ExplicitTemplateConstructionDelimiter delimiter =
		ExplicitTemplateConstructionDelimiter::Paren;
	if (peek() == "{"_tok) {
		delimiter = ExplicitTemplateConstructionDelimiter::Brace;
	} else if (peek() != "("_tok) {
		return ParseResult();
	}

	const bool is_current_instantiation =
		tryResolveCurrentInstantiationTemplateOwner(
			identifier_token.value(),
			explicit_template_args)
			.has_value();
	if (!is_current_instantiation &&
		!templateNameDenotesTypeProducingTemplate(identifier_token.handle())) {
		return ParseResult();
	}

	return parseExplicitTemplateTypeConstruction(
		identifier_token,
		explicit_template_args,
		delimiter);
}

ParseResult Parser::tryParseExplicitTemplateBraceInitialization(
	const Token& identifier_token,
	const TemplateArgumentVector& explicit_template_args) {
	if (peek() != "{"_tok) {
		return ParseResult();
	}
	return tryParseExplicitTemplateTypeConstruction(
		identifier_token,
		explicit_template_args);
}

namespace {
// Reports the lexical anomaly carried by a Token::Type::ErrorLiteral through
// the engine. The caller recovers through its normal error channel; nothing
// here throws.
void reportNumericLiteralAnomaly(DiagnosticEngine& diagnostics,
								 const Token& token,
								 SourceLocation location) {
	switch (findNumericLiteralAnomaly(token.value())) {
	case NumericLiteralAnomaly::HexFloatRequiresBinaryExponent: {
		const std::array<DiagnosticArgument, 1> arguments{
			DiagnosticArgument::text(token.value())};
		diagnostics.report(
			DiagnosticId::HexFloatRequiresBinaryExponent,
			DiagnosticSeverity::Error,
			location,
			"Hexadecimal floating literal '{}' requires a binary exponent part",
			arguments);
		return;
	}
	case NumericLiteralAnomaly::InvalidIntegerLiteralSuffix: {
		const std::array<DiagnosticArgument, 1> arguments{
			DiagnosticArgument::text(token.value())};
		diagnostics.report(
			DiagnosticId::InvalidIntegerLiteralSuffix,
			DiagnosticSeverity::Error,
			location,
			"Invalid integer literal '{}'",
			arguments);
		return;
	}
	case NumericLiteralAnomaly::None:
		return;
	}
}
} // namespace

ParseResult Parser::parse_primary_expression(ExpressionContext context) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(PrimaryExpression);
#endif
	std::optional<ASTNode> result;

	// Check for 'typename' keyword in expression context: typename T::type{} or typename T::type()
	// This handles dependent type constructor calls used as function arguments
	// Pattern: typename Result::__invoke_type{} creates a temporary of the dependent type
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "typename") {
		Token typename_token = current_token_;
		advance(); // consume 'typename'

		// Parse the dependent type name: T::type or Result::__invoke_type
		// This should be an identifier followed by :: and more identifiers
		if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
			return ParseResult::error("Expected type name after 'typename' keyword", typename_token);
		}

		// Build the full qualified type name using StringBuilder
		StringBuilder type_name_sb;
		type_name_sb.append(current_token_.value());
		Token first_type_token = current_token_;
		advance(); // consume first identifier

		// Handle template arguments after identifier: typename __promote<_Tp>::__type(0)
		if (current_token_.value() == "<") {
			type_name_sb.append("<");
			advance(); // consume '<'

			// Parse template arguments, handling nested template arguments
			int angle_bracket_depth = 1;
			while (!current_token_.kind().is_eof() && angle_bracket_depth > 0) {
				if (current_token_.value() == "<") {
					angle_bracket_depth++;
				} else if (current_token_.value() == ">") {
					angle_bracket_depth--;
					if (angle_bracket_depth == 0) {
						type_name_sb.append(">");
						advance(); // consume final '>'
						break;
					}
				}
				type_name_sb.append(current_token_.value());
				advance();
			}
		}

		// Parse :: and subsequent identifiers (with optional template args)
		while (current_token_.value() == "::") {
			type_name_sb.append("::");
			advance(); // consume '::'

			if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
				type_name_sb.reset(); // Must reset before early return
				return ParseResult::error("Expected identifier after '::' in typename", typename_token);
			}
			type_name_sb.append(current_token_.value());
			advance(); // consume identifier

			// Handle template arguments after the identifier
			if (current_token_.value() == "<") {
				type_name_sb.append("<");
				advance(); // consume '<'

				// Parse template arguments, handling nested template arguments
				int angle_bracket_depth = 1;
				while (!current_token_.kind().is_eof() && angle_bracket_depth > 0) {
					if (current_token_.value() == "<") {
						angle_bracket_depth++;
					} else if (current_token_.value() == ">") {
						angle_bracket_depth--;
						if (angle_bracket_depth == 0) {
							type_name_sb.append(">");
							advance(); // consume final '>'
							break;
						}
					}
					type_name_sb.append(current_token_.value());
					advance();
				}
			}
		}

		// Now we should have either '{}' (brace init) or '()' (paren init)
		ChunkedVector<ASTNode> args;
		Token init_token = typename_token;

		if (current_token_.value() == "{") {
			init_token = current_token_;
			advance(); // consume '{'

			// Parse brace initializer arguments
			while (current_token_.value() != "}") {
				auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (arg_result.is_error()) {
					type_name_sb.reset(); // Must reset before early return
					return arg_result;
				}
				if (auto arg = arg_result.node()) {
					args.push_back(*arg);
				}

				if (current_token_.value() == ",") {
					advance(); // consume ','
				} else if (current_token_.kind().is_eof() || current_token_.value() != "}") {
					type_name_sb.reset(); // Must reset before early return
					return ParseResult::error("Expected ',' or '}' in brace initializer", typename_token);
				}
			}

			if (!consume("}"_tok)) {
				type_name_sb.reset(); // Must reset before early return
				return ParseResult::error("Expected '}' after brace initializer", typename_token);
			}
		} else if (current_token_.value() == "(") {
			init_token = current_token_;
			advance(); // consume '('

			// Parse parenthesized arguments
			while (current_token_.value() != ")") {
				auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (arg_result.is_error()) {
					type_name_sb.reset(); // Must reset before early return
					return arg_result;
				}
				if (auto arg = arg_result.node()) {
					args.push_back(*arg);
				}

				if (current_token_.value() == ",") {
					advance(); // consume ','
				} else if (current_token_.kind().is_eof() || current_token_.value() != ")") {
					type_name_sb.reset(); // Must reset before early return
					return ParseResult::error("Expected ',' or ')' in constructor call", typename_token);
				}
			}

			if (!consume(")"_tok)) {
				type_name_sb.reset(); // Must reset before early return
				return ParseResult::error("Expected ')' after constructor arguments", typename_token);
			}
		} else {
			type_name_sb.reset(); // Must reset before early return
			return ParseResult::error("Expected '{' or '(' after typename type expression", typename_token);
		}

		// Create a TypeSpecifierNode for the dependent type
		// Store the full type name so it can be resolved during template instantiation
		std::string_view interned_type_name = StringTable::getOrInternStringHandle(type_name_sb.commit()).view();
		Token type_token(Token::Type::Identifier, interned_type_name,
						 first_type_token.line(), first_type_token.column(), first_type_token.file_index());

		// Create a dependent/placeholder type (TypeCategory::UserDefined with special marker)
		auto type_spec_node = emplace_node<TypeSpecifierNode>(TypeCategory::UserDefined, TypeQualifier::None, 0, type_token, CVQualifier::None);

		// Create ConstructorCallNode with the dependent type
		result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), init_token));
		return ParseResult::success(*result);
	}

	// Check for decltype(expr)::member in expression context, including complex
	// library probes like decltype(std::__swappable_details::__do_is_swappable_impl::__test<int>(0))::value.
	// C++ allows using a decltype-specifier as the nested-name-specifier of a qualified-id,
	// e.g. static_assert(decltype(f())::value);
	if ((current_token_.type() == Token::Type::Keyword && current_token_.value() == "decltype") ||
		(current_token_.type() == Token::Type::Identifier &&
		 (current_token_.value() == "__typeof__" || current_token_.value() == "__typeof"))) {
		Token decltype_token = current_token_;
		ParseResult decltype_result = parse_decltype_specifier();
		if (decltype_result.is_error()) {
			return decltype_result;
		}
		if (!decltype_result.node().has_value() || !decltype_result.node()->is<TypeSpecifierNode>()) {
			return ParseResult::error("Expected type specifier after decltype expression", current_token_);
		}

		auto parse_decltype_functional_cast = [&](const ASTNode& type_node) -> ParseResult {
			if (current_token_.kind().is_eof() ||
				(current_token_.value() != "(" && current_token_.value() != "{")) {
				return ParseResult::error("Expected '(' or '{' for decltype functional cast", decltype_token);
			}

			Token init_token = current_token_;
			bool is_brace_init = (current_token_.value() == "{");
			std::string_view closing_delimiter = is_brace_init ? "}" : ")";
			advance(); // consume '(' or '{'

			if (current_token_.value() == closing_delimiter) {
				advance(); // consume ')' or '}'
				ChunkedVector<ASTNode> args;
				auto ctor_result = emplace_node<ExpressionNode>(
					ConstructorCallNode(type_node, std::move(args), init_token));
				return ParseResult::success(ctor_result);
			}

			const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();
			TypeCategory ctor_type = type_spec.category();
			TypeIndex ctor_type_index = type_spec.type_index();
			if (ctor_type_index.is_valid()) {
				const CanonicalTypeAlias canonical_alias = canonicalize_type_alias(ctor_type_index);
				ctor_type = canonical_alias.typeEnum();
				ctor_type_index = canonical_alias.resolvedTypeIndex();
			}
			bool use_constructor_call =
				is_struct_type(ctor_type) || ctor_type == TypeCategory::UserDefined;

			if (is_brace_init) {
				ChunkedVector<ASTNode> args;
				while (!current_token_.kind().is_eof() && current_token_.value() != "}") {
					ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (arg_result.is_error()) {
						return arg_result;
					}
					args.push_back(*arg_result.node());
					if (current_token_.value() == ",") {
						advance(); // consume ','
					} else if (current_token_.value() != "}") {
						return ParseResult::error("Expected ',' or '}' in decltype brace initializer", current_token_);
					}
				}

				if (!consume("}"_tok)) {
					return ParseResult::error("Expected '}' after decltype brace construction", current_token_);
				}

				auto ctor_result = emplace_node<ExpressionNode>(
					ConstructorCallNode(type_node, std::move(args), init_token));
				return ParseResult::success(ctor_result);
			}

			if (use_constructor_call) {
				auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
					.handle_pack_expansion = true,
					.collect_types = true,
					.expand_simple_packs = true});
				if (!args_result.success) {
					return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
				}
				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after decltype constructor arguments", current_token_);
				}
				auto ctor_result = emplace_node<ExpressionNode>(
					ConstructorCallNode(type_node, std::move(args_result.args), init_token));
				return ParseResult::success(ctor_result);
			}

			ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (expr_result.is_error()) {
				return expr_result;
			}

			std::optional<ASTNode> final_expr = expr_result.node();
			if (peek() == "..."_tok) {
				Token ellipsis_token = peek_info();
				advance(); // consume '...'
				final_expr = emplace_node<ExpressionNode>(
					PackExpansionExprNode(*final_expr, ellipsis_token));
			}
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after decltype functional cast expression", current_token_);
			}
			return ParseResult::success(emplace_node<ExpressionNode>(StaticCastNode(type_node, *final_expr, decltype_token, StaticCastNode::Form::FunctionalCast)));
		};

		ASTNode decltype_type_node = *decltype_result.node();
		if (current_token_.value() == "(" || current_token_.value() == "{") {
			return parse_decltype_functional_cast(decltype_type_node);
		}
		if (current_token_.value() != "::") {
			return ParseResult::error("Expected '::', '(' or '{' after decltype type expression", current_token_);
		}

		const TypeSpecifierNode& decltype_type = decltype_type_node.as<TypeSpecifierNode>();
		TypeIndex lookup_type_index = decltype_type.type_index();
		if (lookup_type_index.is_valid()) {
			const CanonicalTypeAlias canonical_alias = canonicalize_type_alias(lookup_type_index);
			lookup_type_index = canonical_alias.resolvedTypeIndex();
		}

		std::string_view lookup_type_name;
		if (lookup_type_index.is_valid()) {
			if (const TypeInfo* lookup_type_info = tryGetTypeInfo(lookup_type_index)) {
				lookup_type_name = StringTable::getStringView(lookup_type_info->name());
			}
		}
		if (lookup_type_name.empty()) {
			return ParseResult::error("Could not resolve decltype expression type for qualified lookup", current_token_);
		}

		std::vector<StringType<32>> namespaces;
		Token final_identifier{};
		bool is_first_scope_resolution = true;
		while (current_token_.value() == "::") {
			if (is_first_scope_resolution) {
				namespaces.emplace_back(StringType<32>(lookup_type_name));
				is_first_scope_resolution = false;
			} else {
				namespaces.emplace_back(StringType<32>(final_identifier.value()));
			}
			advance(); // consume ::

			if (current_token_.value() == "template") {
				advance(); // consume optional template keyword
			}

			if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
				return ParseResult::error("Expected identifier after '::'", current_token_);
			}
			final_identifier = current_token_;
			advance(); // consume identifier
		}

		NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces);
		result = emplace_node<ExpressionNode>(QualifiedIdentifierNode(ns_handle, final_identifier));
		return ParseResult::success(*result);
	}

	// Check for functional-style cast with keyword type names: bool(x), int(x), etc.
	// This must come early because these are keywords, not identifiers
	if (current_token_.type() == Token::Type::Keyword) {
		std::string_view kw = current_token_.value();
		bool is_builtin_type = (kw == "bool" || kw == "char" || kw == "int" ||
								kw == "short" || kw == "long" || kw == "float" ||
								kw == "double" || kw == "void" || kw == "wchar_t" ||
								kw == "char8_t" || kw == "char16_t" || kw == "char32_t" ||
								kw == "signed" || kw == "unsigned");

		if (is_builtin_type) {
			Token type_token = current_token_;
			std::string_view type_kw = current_token_.value();
			advance(); // consume the type keyword

			// Check if followed by '(' or '{' for built-in type construction
			if (current_token_.value() == "(" || current_token_.value() == "{") {
				return parse_functional_cast(type_kw, type_token);
			} else {
				// Not a functional cast - restore and continue with normal keyword handling
				// Actually, we can't easily restore here. This is a problem.
				// For now, return an error
				return ParseResult::error("Unexpected keyword in expression context", type_token);
			}
		}
	}

	// Check for 'operator' keyword in expression context: operator==(other), operator+=(x), etc.
	// This is used to call operators as member functions by name, e.g., return !operator==(other);
	// This pattern is common in standard library headers like <typeinfo>
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "operator") {
		Token operator_keyword_token = current_token_;
		advance(); // consume 'operator'

		std::string operator_name = "operator";

		// Check for operator() - function call operator
		if (current_token_.type() == Token::Type::Punctuator &&
			current_token_.value() == "(") {
			advance(); // consume '('
			if (current_token_.kind().is_eof() || current_token_.value() != ")") {
				return ParseResult::error("Expected ')' after 'operator('", operator_keyword_token);
			}
			advance(); // consume ')'
			operator_name = "operator()";
		}
		// Check for operator[] - subscript operator
		else if (current_token_.type() == Token::Type::Punctuator &&
				 current_token_.value() == "[") {
			advance(); // consume '['
			if (current_token_.kind().is_eof() || current_token_.value() != "]") {
				return ParseResult::error("Expected ']' after 'operator['", operator_keyword_token);
			}
			advance(); // consume ']'
			operator_name = "operator[]";
		}
		// Check for other operators
		else if (current_token_.type() == Token::Type::Operator) {
			std::string_view operator_symbol = current_token_.value();
			advance(); // consume operator symbol
			operator_name += std::string(operator_symbol);
		} else {
			return ParseResult::error("Expected operator symbol after 'operator' keyword", operator_keyword_token);
		}

		// Now expect '(' and arguments
		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after operator name in expression", operator_keyword_token);
		}

		// Parse arguments
		ChunkedVector<ASTNode> args;
		if (current_token_.value() != ")") {
			while (true) {
				auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (arg_result.is_error()) {
					return arg_result;
				}
				if (auto arg = arg_result.node()) {
					args.push_back(*arg);
				}

				if (current_token_.kind().is_eof()) {
					return ParseResult::error("Expected ',' or ')' in operator call", operator_keyword_token);
				}

				if (current_token_.value() == ")") {
					break;
				}

				if (!consume(","_tok)) {
					return ParseResult::error("Expected ',' between operator call arguments", operator_keyword_token);
				}
			}
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after operator call arguments", operator_keyword_token);
		}

		// Create a token with the full operator name for the identifier
		Token operator_name_token(Token::Type::Identifier, StringBuilder().append(operator_name).commit(),
								  operator_keyword_token.line(), operator_keyword_token.column(), operator_keyword_token.file_index());
		std::vector<TypeSpecifierNode> operator_arg_types;
		const bool has_operator_arg_types =
			tryCollectOrdinaryDirectCallArgTypes(
				args,
				&operator_arg_types);
		const bool has_deferred_operator_call_args =
			has_operator_arg_types &&
			(argsHaveDeferredTemplateDependency(
				 args,
				 currentTemplateParamNames()) ||
			 argTypesAreDeferredTemplateDependent(
				 operator_arg_types,
				 currentTemplateParamNames()));

		// Check if we're inside a member function context
		if (!member_function_context_stack_.empty()) {
			// Inside a member function - this is a member operator call
			// Create this->operator_name(args) pattern
			// First create 'this' identifier
			Token this_token(Token::Type::Keyword, "this"sv,
							 operator_keyword_token.line(), operator_keyword_token.column(), operator_keyword_token.file_index());
			auto this_node = emplace_node<ExpressionNode>(IdentifierNode(this_token));

			// Look up the operator function in the current struct type
			const auto& member_ctx = member_function_context_stack_.back();
			if (TypeInfo* type_info = tryGetTypeInfoMut(member_ctx.struct_type_index)) {
				if (type_info->getStructInfo()) {
					const StringHandle operator_name_handle = StringTable::getOrInternStringHandle(operator_name);
					const OverloadableOperator desired_operator_kind = overloadableOperatorFromFunctionName(operator_name);
					// Search for the operator member function
					for (auto& member_func : type_info->getStructInfo()->member_functions) {
						// Overloadable operators have canonical operator_kind metadata.
						// Conversion operators and other non-overloadable forms still fall back
						// to name-based lookup because they are not represented by operator_kind.
						const bool matches_lookup =
							(desired_operator_kind != OverloadableOperator::None)
								? (isAssignOperator(desired_operator_kind)
									   ? isAssignOperator(member_func.operator_kind)
									   : member_func.operator_kind == desired_operator_kind)
								: (member_func.getName() == operator_name_handle);
						if (!matches_lookup || !member_func.function_decl.is<FunctionDeclarationNode>()) {
							continue;
						}

						FunctionDeclarationNode& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
						result = emplace_node<ExpressionNode>(
							makeResolvedMemberCallExpr(this_node, func_decl, std::move(args), operator_name_token));
						if (has_operator_arg_types) {
							attachResolvedReceiverDirectCallMetadata(
								result->as<ExpressionNode>(),
								current_template_definition_lookup_context_,
								operator_name_token,
								operator_arg_types,
								has_deferred_operator_call_args,
								func_decl,
								StringTable::getStringView(member_ctx.struct_name));
						}
						return ParseResult::success(*result);
					}
				}
			}

			// If we couldn't find the operator in the current type, create a generic member access + call
			// This handles cases where the operator might be inherited or template-dependent
			// Look up the function in symbol table as fallback
			auto func_lookup = gSymbolTable.lookup(operator_name);
			if (func_lookup.has_value() && func_lookup->is<FunctionDeclarationNode>()) {
				auto& func_decl = func_lookup->as<FunctionDeclarationNode>();
				result = emplace_node<ExpressionNode>(
					makeResolvedMemberCallExpr(this_node, func_decl, std::move(args), operator_name_token));
				if (has_operator_arg_types) {
					attachResolvedReceiverDirectCallMetadata(
						result->as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						operator_name_token,
						operator_arg_types,
						has_deferred_operator_call_args,
						func_decl,
						std::string_view());
				}
				return ParseResult::success(*result);
			}

			// Create a deferred function call for template contexts
			// We create a MemberAccessNode followed by postfix call handling
			// The codegen will handle this as this->operator_name(args)
			(void)emplace_node<ExpressionNode>(
				MemberAccessNode(this_node, operator_name_token, true)); // true = arrow access

			// Create a placeholder type spec and decl for the deferred call
			auto type_spec = emplace_node<TypeSpecifierNode>(TypeIndex{}.withCategory(TypeCategory::Auto), 0, operator_name_token, CVQualifier::None, ReferenceQualifier::None);
			auto& operator_decl = emplace_node<DeclarationNode>(type_spec, operator_name_token).as<DeclarationNode>();
			auto& func_decl_node = emplace_node<FunctionDeclarationNode>(operator_decl).as<FunctionDeclarationNode>();
			result = emplace_node<ExpressionNode>(
				makeResolvedMemberCallExpr(this_node, func_decl_node, std::move(args), operator_name_token));
			return ParseResult::success(*result);
		} else {
			// Not in a member function context - create a free-standing operator call
			// This is valid C++ for calling operator as a function, commonly used in requires expressions
			// e.g., operator<=>(a, b) or requires { operator<=>(t, u); }

			// Look up the operator as a free function
			auto func_lookup = gSymbolTable.lookup(operator_name);
			if (func_lookup.has_value() && func_lookup->is<FunctionDeclarationNode>()) {
				auto& func_decl = func_lookup->as<FunctionDeclarationNode>();
				result = emplace_node<ExpressionNode>(
					makeResolvedCallExpr(func_decl, std::move(args), operator_name_token));
				if (has_operator_arg_types) {
					attachResolvedOrdinaryDirectCallMetadata(
						result->as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						operator_name_token,
						operator_arg_types,
						has_deferred_operator_call_args,
						func_decl,
						true,
						true);
				}
				return ParseResult::success(*result);
			}

			// Operator function not found - create a deferred call that will be resolved at instantiation
			// This is common in template/requires contexts where the operator is dependent
			auto type_spec = emplace_node<TypeSpecifierNode>(TypeIndex{}.withCategory(TypeCategory::Auto), 0, operator_name_token, CVQualifier::None, ReferenceQualifier::None);
			auto& operator_decl = emplace_node<DeclarationNode>(type_spec, operator_name_token).as<DeclarationNode>();
			result = emplace_node<ExpressionNode>(
				makeDirectCallExpr(operator_decl, std::move(args), operator_name_token));
			return ParseResult::success(*result);
		}
	}

	// Check for requires expression: requires(params) { requirements; } or requires { requirements; }
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "requires") {
		ParseResult requires_result = parse_requires_expression();
		if (requires_result.is_error()) {
			return requires_result;
		}
		result = requires_result.node();
		// Don't return here - continue to handle potential postfix operators
	}
	// Check for lambda expression first (starts with '[')
	else if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == "[") {
		ParseResult lambda_result = parse_lambda_expression();
		if (lambda_result.is_error()) {
			return lambda_result;
		}
		result = lambda_result.node();
		// Don't return here - continue to postfix operator handling
		// This allows immediately invoked lambdas: []() { ... }()
	}
	// Check for offsetof builtin first (before general identifier handling)
	else if (current_token_.type() == Token::Type::Identifier && current_token_.value() == "offsetof") {
		// Handle offsetof builtin: offsetof(struct_type, member)
		Token offsetof_token = current_token_;
		advance(); // consume 'offsetof'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after 'offsetof'", current_token_);
		}

		// Parse the struct type
		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error() || !type_result.node().has_value()) {
			return ParseResult::error("Expected struct type in offsetof", current_token_);
		}

		if (!consume(","_tok)) {
			return ParseResult::error("Expected ',' after struct type in offsetof", current_token_);
		}

		// Parse the member-designator
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected member name in offsetof", current_token_);
		}
		std::vector<Token> member_path;
		member_path.push_back(peek_info());
		advance(); // consume member name
		while (consume("."_tok)) {
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected member name after '.' in offsetof", current_token_);
			}
			member_path.push_back(peek_info());
			advance(); // consume member name
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after offsetof arguments", current_token_);
		}

		result = emplace_node<ExpressionNode>(
			OffsetofExprNode(*type_result.node(), std::move(member_path), offsetof_token));
	}
	// Check for type trait intrinsics: __is_void(T), __is_integral(T), __has_unique_object_representations(T), etc.
	// Also support GCC/Clang __builtin_ prefix variants (e.g., __builtin_is_constant_evaluated)
	// But exclude regular builtin functions like __builtin_labs, __builtin_abs, etc.
	// IMPORTANT: Only treat as type trait intrinsic if followed by '(' - if followed by '<', it's a
	// template class name (e.g., __is_swappable<T> from the standard library)
	// ALSO: Skip if this identifier is already registered as a function template in the template registry
	// (e.g., __is_complete_or_unbounded is a library function template, not a compiler intrinsic)
	else if (current_token_.type() == Token::Type::Identifier &&
			 (current_token_.value().starts_with("__is_") ||
			  current_token_.value().starts_with("__has_") ||
			  (current_token_.value().starts_with("__builtin_") &&
			   (current_token_.value().starts_with("__builtin_is_") ||
				current_token_.value().starts_with("__builtin_has_")))) &&
			 // Only parse as intrinsic if NEXT token is '(' - otherwise it's a template class name
			 peek(1) == "("_tok &&
			 // Only parse as intrinsic if the name is a KNOWN type trait.
			 // This prevents regular functions like __is_single_threaded() from being misidentified.
			 is_known_type_trait_name(current_token_.value())) {
		// Check if this is actually a declared function template (library function, not intrinsic)
		// If so, skip this branch and let it fall through to normal function call parsing
		std::string_view trait_name = current_token_.value();

		bool is_declared_template = gTemplateRegistry.lookupTemplate(trait_name).has_value();

		// Also check namespace-qualified name if in namespace
		if (!is_declared_template) {
			NamespaceHandle current_namespace_handle = gSymbolTable.get_current_namespace_handle();
			if (!current_namespace_handle.isGlobal()) {
				StringHandle trait_name_handle = StringTable::getOrInternStringHandle(trait_name);
				StringHandle qualified_name_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace_handle, trait_name_handle);
				is_declared_template = gTemplateRegistry.lookupTemplate(StringTable::getStringView(qualified_name_handle)).has_value();
			}
		}

		if (!is_declared_template) {
			// Parse type trait intrinsics
			Token trait_token = current_token_;
			advance(); // consume the trait name

			auto it = trait_map.find(normalize_trait_name(trait_name));
			if (it == trait_map.end()) {
				// Unknown type trait intrinsic - this shouldn't happen since we only reach here
				// if followed by '(' which means it was intended as a type trait call
				return ParseResult::error("Unknown type trait intrinsic", trait_token);
			}

			TypeTraitKind kind = it->second.kind;
			bool is_binary_trait = it->second.is_binary;
			bool is_variadic_trait = it->second.is_variadic;
			bool is_no_arg_trait = it->second.is_no_arg;

			if (!consume("("_tok)) {
				return ParseResult::error("Expected '(' after type trait intrinsic", current_token_);
			}

			if (is_no_arg_trait) {
				// No-argument trait like __is_constant_evaluated()
				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' for no-argument type trait", current_token_);
				}

				result = emplace_node<ExpressionNode>(
					TypeTraitExprNode(kind, trait_token));
			} else {
				// Parse the first type argument
				ParseResult type_result = parse_type_specifier();
				if (type_result.is_error() || !type_result.node().has_value()) {
					const std::string message = "Expected type in type trait intrinsic";
					context_.diagnostics().report(
						DiagnosticId::TypeTraitArgumentMustBeType,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(trait_token),
						message,
						{});
					return ParseResult::error(message, trait_token);
				}

				TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
				consume_type_id_abstract_declarators(type_spec);
				consume_type_id_function_type_followup(type_spec);
				// Publish the nominal identity of a record or enum operand so the
				// canonical type table can import it by EntityId.
				tryBindPublishedTypeEntity(type_spec);

				// Check for pack expansion (...) after the first type argument
				if (peek() == "..."_tok) {
					advance();  // consume '...'
					type_spec.set_pack_expansion(true);
				}

				if (is_variadic_trait) {
					// Variadic trait: parse comma-separated additional types
					std::vector<ASTNode> additional_types;
					while (peek() == ","_tok) {
						consume(","_tok);
						ParseResult arg_type_result = parse_type_specifier();
						if (arg_type_result.is_error() || !arg_type_result.node().has_value()) {
							return ParseResult::error("Expected type argument in variadic type trait", current_token_);
						}

						TypeSpecifierNode& arg_type_spec = arg_type_result.node()->as<TypeSpecifierNode>();
						consume_type_id_abstract_declarators(arg_type_spec);
						consume_type_id_function_type_followup(arg_type_spec);
						tryBindPublishedTypeEntity(arg_type_spec);

						// Check for pack expansion (...) after the type argument
						if (peek() == "..."_tok) {
							advance();  // consume '...'
							arg_type_spec.set_pack_expansion(true);
						}

						additional_types.push_back(*arg_type_result.node());
					}

					if (!consume(")"_tok)) {
						return ParseResult::error("Expected ')' after type trait arguments", current_token_);
					}

					result = emplace_node<ExpressionNode>(
						TypeTraitExprNode(kind, *type_result.node(), std::move(additional_types), trait_token));
				} else if (is_binary_trait) {
					// Binary trait: parse comma and second type
					if (!consume(","_tok)) {
						return ParseResult::error("Expected ',' after first type in binary type trait", current_token_);
					}

					ParseResult second_type_result = parse_type_specifier();
					if (second_type_result.is_error() || !second_type_result.node().has_value()) {
						return ParseResult::error("Expected second type in binary type trait", current_token_);
					}

					TypeSpecifierNode& second_type_spec = second_type_result.node()->as<TypeSpecifierNode>();
					consume_type_id_abstract_declarators(second_type_spec);
					consume_type_id_function_type_followup(second_type_spec);
					tryBindPublishedTypeEntity(second_type_spec);

					if (!consume(")"_tok)) {
						return ParseResult::error("Expected ')' after type trait arguments", current_token_);
					}

					result = emplace_node<ExpressionNode>(
						TypeTraitExprNode(kind, *type_result.node(), *second_type_result.node(), trait_token));
				} else {
					// Unary trait: just close paren
					if (!consume(")"_tok)) {
						return ParseResult::error("Expected ')' after type trait argument", current_token_);
					}

					result = emplace_node<ExpressionNode>(
						TypeTraitExprNode(kind, *type_result.node(), trait_token));
				}
			}
		} // end if (!is_declared_template)
	}
	// Check for global namespace scope operator :: at the beginning
	else if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == "::") {
		advance(); // consume ::

		// Handle ::operator new(...) and ::operator delete(...) as function call expressions
		// Used by libstdc++ allocators: static_cast<_Tp*>(::operator new(__n * sizeof(_Tp)))
		if (current_token_.type() == Token::Type::Keyword &&
			current_token_.value() == "operator") {
			Token operator_token = current_token_;
			advance(); // consume 'operator'

			if (!(current_token_.type() == Token::Type::Keyword &&
				  (current_token_.value() == "new" ||
				   current_token_.value() == "delete"))) {
				return parse_qualified_operator_call(
					operator_token,
					std::span<const StringType<32>>{});
			}

			StringBuilder op_name_sb;
			op_name_sb.append("operator ");
			op_name_sb.append(current_token_.value());
			advance(); // consume 'new' or 'delete'

			// Check for array variant: operator new[] or operator delete[]
			if (current_token_.value() == "[") {
				advance(); // consume '['
				if (current_token_.value() == "]") {
					advance(); // consume ']'
					op_name_sb.append("[]");
				}
			}

			std::string_view op_name = op_name_sb.commit();
			Token op_identifier(Token::Type::Identifier, op_name,
								operator_token.line(), operator_token.column(), operator_token.file_index());

			// Expect '(' for function call
			if (current_token_.kind().is_eof() || current_token_.value() != "(") {
				return ParseResult::error("Expected '(' after '::operator new/delete'", current_token_);
			}
			advance(); // consume '('

			// Parse function arguments
			auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
				.handle_pack_expansion = true,
				.collect_types = true,
				.expand_simple_packs = false});
			if (!args_result.success) {
				return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after operator new/delete arguments", current_token_);
			}

			// Create a forward declaration for the operator (returns void* for new, void for delete)
			bool is_new = op_name.find("new") != std::string_view::npos;
			auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Void, TypeQualifier::None, 0, Token(), CVQualifier::None);
			if (is_new) {
				type_node.as<TypeSpecifierNode>().add_pointer_level(); // void* return type for new
			}
			auto forward_decl = emplace_node<DeclarationNode>(type_node, op_identifier);
			DeclarationNode& decl_ref = forward_decl.as<DeclarationNode>();

			auto call_node = emplace_node<ExpressionNode>(
				makeDirectCallExpr(decl_ref, std::move(args_result.args), op_identifier));
			return ParseResult::success(call_node);
		}

		// Expect an identifier after ::
		if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
			return ParseResult::error("Expected identifier after '::'", current_token_);
		}

		Token first_identifier = current_token_;
		advance(); // consume identifier

		// Helper to get DeclarationNode from either DeclarationNode, FunctionDeclarationNode, VariableDeclarationNode, or TemplateFunctionDeclarationNode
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

		// Check if there are more :: following (e.g., ::ns::func)
		std::vector<StringType<32>> namespaces;
		Token final_identifier = first_identifier;

		while (current_token_.value() == "::"sv) {
			// Current identifier is a namespace part
			namespaces.emplace_back(StringType<32>(final_identifier.value()));
			advance(); // consume ::

			// Get next identifier
			if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
				return ParseResult::error("Expected identifier after '::'", current_token_);
			}
			final_identifier = current_token_;
			advance(); // consume the identifier
		}

		// Create a QualifiedIdentifierNode with namespace handle
		// If namespaces is empty, it means ::identifier (global namespace)
		// If namespaces is not empty, it means ::ns::identifier
		// force_global=true because :: prefix means resolve from global namespace
		NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(namespaces, /*force_global=*/true);
		QualifiedIdentifierNode qual_id(ns_handle, final_identifier);

		// Try to look up the qualified identifier
		// For global namespace (empty namespaces), lookup_qualified handles it correctly
		// by looking in the global namespace (namespace_symbols_[empty_path])
		std::optional<ASTNode> identifierType;
		// Always use lookup_symbol_qualified - it handles both cases:
		// - Global namespace (handle index 0) -> looks in global namespace only
		// - Non-global namespace -> looks in specified namespace
		identifierType = lookup_symbol_qualified(qual_id.namespace_handle(), qual_id.name());

		std::optional<TemplateArgumentVector> template_args;
		std::vector<ASTNode> template_arg_nodes;
		if (current_token_.value() == "<") {
			std::string_view qualified_name = buildQualifiedNameFromStrings(namespaces, qual_id.name());
			std::string_view member_name = qual_id.name();
			const bool is_known_template =
				findKnownQualifiedMemberTemplate(qualified_name, member_name)
					.has_value();

			if (is_known_template || context != ExpressionContext::TemplateTypeArg) {
				template_args = parse_explicit_template_arguments(&template_arg_nodes);
			}
		}

		// Check if followed by '(' for function call
		if (current_token_.value() == "(") {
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
			std::vector<TypeSpecifierNode> arg_types =
				apply_lvalue_reference_deduction(args, args_result.arg_types);
			const bool has_deferred_qualified_call_args =
				argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
				argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after function call arguments", current_token_);
			}

			if (auto err = tryQualifiedPhase1Lookup(qual_id,
					buildQualifiedNameFromStrings(namespaces, qual_id.name()),
					template_args, has_deferred_qualified_call_args, arg_types, args, identifierType)) {
				return *err;
			}

			const bool has_explicit_template_args =
				template_args.has_value() && !template_args->empty();
			const bool has_dependent_explicit_template_args =
				has_explicit_template_args &&
				explicitTemplateArgsRequireDeferredInstantiation(*template_args);

			// If not found (or explicit template arguments were provided) and we're not in extern "C",
			// try template instantiation. The global-scope `::ns::func<T>(...)` path must support the
			// same explicit-template parsing as the regular qualified-identifier path.
			if (current_linkage_ != Linkage::C &&
				!has_deferred_qualified_call_args &&
				!has_dependent_explicit_template_args) {
				std::string_view qualified_name = buildQualifiedNameFromStrings(namespaces, qual_id.name());

				if (has_explicit_template_args) {
					auto template_inst = try_instantiate_template_explicit(qualified_name, *template_args, arg_types);
					if (!template_inst.has_value()) {
						template_inst = try_instantiate_template_explicit(qual_id.name(), *template_args, arg_types);
					}
					if (const FunctionDeclarationNode* func_decl =
							get_function_decl_node(template_inst);
						func_decl != nullptr) {
						identifierType = ASTNode(func_decl);
						FLASH_LOG(Parser, Debug, "Successfully instantiated explicit qualified template: ", qualified_name);
					}
				}

				if ((!identifierType || identifierType->is<TemplateFunctionDeclarationNode>()) &&
					(!template_args.has_value() || template_args->empty())) {
					// Try to instantiate the qualified template function
					if (!arg_types.empty()) {
						std::optional<ASTNode> template_inst = try_instantiate_template(qualified_name, arg_types);
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(template_inst);
							func_decl != nullptr) {
							identifierType = ASTNode(func_decl);
							FLASH_LOG(Parser, Debug, "Successfully instantiated qualified template: ", qualified_name);
						}
					}
				}
			}

			bool keep_single_template_decl_for_dependent_call = false;
			const void* definition_bound_template_declaration = nullptr;
			if (has_dependent_explicit_template_args &&
				identifierType.has_value() &&
				identifierType->is<TemplateFunctionDeclarationNode>()) {
				const std::string_view lookup_name =
					buildQualifiedNameFromStrings(namespaces, qual_id.name());
				const std::vector<TemplateNameLookupCandidate> template_candidates =
					lookupFunctionTemplateCandidatesForInstantiation(
						lookup_name,
						0);
				keep_single_template_decl_for_dependent_call =
					template_candidates.size() == 1 &&
					!gTemplateRegistry.hasExactSpecializationsForName(
						lookup_name);
				if (keep_single_template_decl_for_dependent_call) {
					definition_bound_template_declaration =
						identifierType->raw_pointer();
				}
			}
			if (has_dependent_explicit_template_args &&
				(!identifierType.has_value() ||
				 (identifierType->is<TemplateFunctionDeclarationNode>() &&
				  !keep_single_template_decl_for_dependent_call))) {
				auto placeholder_type = emplace_node<TypeSpecifierNode>(
					TypeCategory::Auto,
					TypeQualifier::None,
					get_type_size_bits(TypeCategory::Auto),
					qual_id.identifier_token(),
					CVQualifier::None);
				auto placeholder_decl = emplace_node<DeclarationNode>(
					placeholder_type,
					qual_id.identifier_token());
				identifierType = placeholder_decl;
			}

			// If still not found, create a forward declaration
			if (!identifierType) {
				// Validate namespace exists before creating forward declaration (catches f2::func when f2 undeclared)
				if (!validateQualifiedNamespace(qual_id.namespace_handle(), qual_id.identifier_token(), parsing_template_depth_ > 0)) {
					const std::string message = std::string(StringBuilder()
						.append("Use of undeclared identifier '")
						.append(buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name()))
						.append("'")
						.commit());
					context_.diagnostics().report(
						DiagnosticId::UndeclaredQualifiedIdentifier,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(qual_id.identifier_token()),
						message,
						{});
					return ParseResult::error(message, qual_id.identifier_token());
				}
				auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, Token(), CVQualifier::None);
				auto forward_decl = emplace_node<DeclarationNode>(type_node, qual_id.identifier_token());
				identifierType = forward_decl;
			}

			// Get the DeclarationNode (works for both DeclarationNode and FunctionDeclarationNode)
			const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType);
			if (!decl_ptr) {
				return ParseResult::error("Invalid function declaration (global namespace path)", qual_id.identifier_token());
			}

			// Create function call node with the qualified identifier
			auto function_call_node = emplace_node<ExpressionNode>(
				makeCallExprFromNode(*identifierType, std::move(args), qual_id.identifier_token()));
			if (const TypeInfo::DependentQualifiedNameRecord* dependent_record =
					qual_id.dependentQualifiedName();
				dependent_record != nullptr) {
				setCallDependentQualifiedLookupRecord(
					function_call_node.as<ExpressionNode>(),
					*dependent_record);
			}
			if (has_explicit_template_args) {
				if (template_arg_nodes.empty()) {
					template_arg_nodes = materializeTemplateArgumentNodes(*template_args, qual_id.identifier_token());
				} else {
					syncTemplateArgumentNodeMetadata(template_arg_nodes, *template_args);
				}
				if (!template_arg_nodes.empty()) {
					setCallTemplateArguments(function_call_node.as<ExpressionNode>(), std::move(template_arg_nodes));
				}
			}
			const std::string_view qualified_name =
				buildQualifiedNameFromStrings(namespaces, qual_id.name());
			// If the function has a pre-computed mangled name, set it on the call expression
			if (identifierType->is<FunctionDeclarationNode>()) {
				const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
				FLASH_LOG(Parser, Debug, "Qualified function has mangled name: {}, name: {}", func_decl.has_mangled_name(), func_decl.mangled_name());
				attachResolvedQualifiedDirectCallMetadata(
					function_call_node.as<ExpressionNode>(),
					current_template_definition_lookup_context_,
					qual_id.identifier_token(),
					arg_types,
					has_deferred_qualified_call_args,
					func_decl,
					qualified_name);
				if (func_decl.has_mangled_name()) {
					FLASH_LOG(Parser, Debug, "Set mangled name on qualified call expression: {}", func_decl.mangled_name());
				}
			} else if (has_explicit_template_args) {
				std::optional<TemplateDefinitionLookupContext>
					deferred_definition_lookup_context;
				if ((current_template_definition_lookup_context_ != nullptr &&
					 current_template_definition_lookup_context_->is_valid()) ||
					parsing_template_depth_ > 0 ||
					hasActiveTemplateParameters()) {
					StringHandle current_instantiation_name{};
					if (!member_function_context_stack_.empty()) {
						current_instantiation_name =
							member_function_context_stack_.back().struct_name;
					} else if (!struct_parsing_context_stack_.empty() &&
							   !struct_parsing_context_stack_.back().struct_name.empty()) {
						current_instantiation_name =
							StringTable::getOrInternStringHandle(
								struct_parsing_context_stack_.back().struct_name);
					}
					deferred_definition_lookup_context =
						buildDefinitionLookupContextFromToken(
							qual_id.identifier_token(),
							current_instantiation_name);
				}
				const TemplateDefinitionLookupContext* definition_lookup_context =
					deferred_definition_lookup_context.has_value()
						? &*deferred_definition_lookup_context
						: current_template_definition_lookup_context_;
				attachDeferredQualifiedDirectCallMetadata(
					function_call_node.as<ExpressionNode>(),
					definition_lookup_context,
					qual_id.identifier_token(),
					qualified_name,
					definition_bound_template_declaration);
			} else {
				setCallQualifiedName(
					function_call_node.as<ExpressionNode>(),
					qualified_name);
			}
			result = function_call_node;
		} else {
			// Just a qualified identifier reference (e.g., ::globalValue)
			attachQualifiedIdentifierTemplateArguments(
				qual_id,
				template_args,
				template_arg_nodes);
			result = emplace_node<ExpressionNode>(qual_id);
		}

		if (result.has_value())
			return ParseResult::success(*result);
	} else if (current_token_.type() == Token::Type::Identifier) {
		Token identifier_token = current_token_;

		// Check for __func__, __PRETTY_FUNCTION__ (compiler builtins)
		if (identifier_token.value() == "__func__"sv ||
			identifier_token.value() == "__PRETTY_FUNCTION__"sv) {

			if (!current_function_) {
				return ParseResult::error(
					std::string(identifier_token.value()) + " can only be used inside a function",
					identifier_token);
			}

			// Create a string literal with the function name or signature
			// For __PRETTY_FUNCTION__, use the full signature; for others, use simple name
			std::string_view persistent_name;
			if (identifier_token.value() == "__PRETTY_FUNCTION__"sv) {
				persistent_name = context_.storeFunctionNameLiteral(buildPrettyFunctionSignature(*current_function_));
			} else {
				// For __func__, just use the simple function name
				persistent_name = current_function_->decl_node().identifier_token().value();
			}

			// Store the function name string in CompileContext so it persists
			// Note: Unlike string literals from source code (which include quotes in the token),
			// __func__/__PRETTY_FUNCTION__ are predefined identifiers that expand
			// to the string content directly, without quotes. This matches MSVC/GCC/Clang behavior.
			Token string_token(Token::Type::StringLiteral,
							   persistent_name,
							   identifier_token.line(),
							   identifier_token.column(),
							   identifier_token.file_index());

			result = emplace_node<ExpressionNode>(StringLiteralNode(string_token));
			advance();

			if (result.has_value())
				return ParseResult::success(*result);
		}

		// Check if this is a qualified identifier (namespace::identifier)
		// Helper to get DeclarationNode from either DeclarationNode, FunctionDeclarationNode, or VariableDeclarationNode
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

		// We need to consume the identifier first to check what comes after it
		advance();

		// Check for functional-style cast: Type(expression)
		// This is needed for patterns like bool(x), int(y), size_t(-1), etc.
		// Check if this identifier is a type name and followed by '(' or '{'
		if (current_token_.value() == "(" || current_token_.value() == "{") {
			std::string_view id_name = identifier_token.value();

			// Check for built-in type names first
			auto type_info = get_builtin_type_info(id_name);
			if (type_info.has_value()) {
				return parse_functional_cast(id_name, identifier_token);
			}

			// Also check for type aliases and enums.  Per C++20 [expr.type.conv],
			// T(expr) / T{} is a valid functional cast for any simple-type-specifier,
			// including typedef names. A class object type still uses the
			// constructor-call path, but pointer/reference/array/function aliases
			// are not class types even when their terminal is a struct.
			const TypeInfo* alias_info = lookupTypeInCurrentContext(identifier_token.handle());
			if (alias_info && (alias_info->isTypeAlias() || alias_info->isEnum())) {
				ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
					alias_info->registeredTypeIndex().withCategory(alias_info->typeEnum()));
				if (!isConstructibleClassAliasType(resolved_alias)) {
					return parse_functional_cast(id_name, identifier_token);
				}
			}
		}

		if (current_token_.value() == "::"sv) {
			// Build the qualified identifier manually
			std::vector<StringType<32>> namespaces;
			Token final_identifier = identifier_token;

			// Collect namespace parts
			while (current_token_.value() == "::"sv) {
				// Current identifier is a namespace part
				namespaces.emplace_back(StringType<32>(final_identifier.value()));
				advance(); // consume ::

				// Handle qualified operator call: Type::operator=()
				if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "operator") {
					advance(); // consume 'operator' — now peek() is the operator symbol
					return parse_qualified_operator_call(final_identifier, namespaces);
				}

				// Handle ::template syntax for dependent names (e.g., Host::template value<T>())
				if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "template") {
					advance(); // consume optional 'template' keyword
				}

				// Get next identifier
				if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
					return ParseResult::error("Expected identifier after '::'", current_token_);
				}
				final_identifier = current_token_;
				advance(); // consume the identifier to check for the next ::
			}

			// current_token_ is now the token after the final identifier

			// Create a QualifiedIdentifierNode (stack-local; copied into ExpressionNode before returning)
			NamespaceHandle ns_handle = rebindConcreteQualifiedExpressionOwner(
				namespaces,
				gSymbolTable.resolve_namespace_handle(namespaces));
			QualifiedIdentifierNode qual_id(ns_handle, final_identifier);
			if (!namespaces.empty()) {
				StringHandle owner_handle =
					StringTable::getOrInternStringHandle(namespaces.front().c_str());
				TypeIndex owner_type_index{};
				bool owner_is_dependent = false;
				auto owner_resolves_in_current_context = [&]() -> bool {
					std::string_view current_owner_name;
					if (!member_function_context_stack_.empty()) {
						current_owner_name = StringTable::getStringView(
							member_function_context_stack_.back().struct_name);
					} else if (!struct_parsing_context_stack_.empty()) {
						current_owner_name = struct_parsing_context_stack_.back().struct_name;
					}
					if (current_owner_name.empty()) {
						return false;
					}
					std::vector<QualifiedTypeMemberAccess> owner_member_chain;
					owner_member_chain.reserve(namespaces.size());
					for (const auto& namespace_part : namespaces) {
						QualifiedTypeMemberAccess member_access;
						member_access.member_name =
							StringTable::getOrInternStringHandle(
								namespace_part.c_str());
						owner_member_chain.push_back(std::move(member_access));
					}
					return resolveBaseClassMemberTypeChain(
						current_owner_name,
						owner_member_chain) != nullptr;
				};
				if (currentTemplateParamKind(owner_handle).has_value() ||
					std::find(
						currentTemplateParamNames().begin(),
						currentTemplateParamNames().end(),
						owner_handle) != currentTemplateParamNames().end()) {
					owner_is_dependent = true;
				}
				if (!owner_is_dependent &&
					!owner_resolves_in_current_context()) {
					auto owner_type_it = getTypesByNameMap().find(owner_handle);
					const TypeInfo* owner_type_info =
						owner_type_it != getTypesByNameMap().end()
							? owner_type_it->second
							: nullptr;
					const bool owner_has_dependent_template_args =
						owner_type_info != nullptr &&
						std::any_of(
							owner_type_info->templateArgs().begin(),
							owner_type_info->templateArgs().end(),
							[](const TypeInfo::TemplateArgInfo& arg) {
								return arg.dependent_name.isValid() ||
									arg.dependent_expr().has_value() ||
									typeIndexContainsDependentPlaceholder(arg.type_index);
							});
					if (owner_type_info != nullptr &&
						(owner_type_info->isDependentPlaceholder() ||
						 (owner_type_info->is_incomplete_instantiation_ &&
						  (!owner_type_info->isTemplateInstantiation() ||
						   owner_type_info->templateArgs().empty() ||
						   owner_has_dependent_template_args)))) {
						owner_is_dependent = true;
						owner_type_index = owner_type_info->registeredTypeIndex();
					}
				}
				if (!owner_is_dependent) {
					std::string_view current_owner_name;
					if (!member_function_context_stack_.empty()) {
						const auto& member_ctx = member_function_context_stack_.back();
						current_owner_name =
							StringTable::getStringView(member_ctx.struct_name);
						owner_type_index = member_ctx.struct_type_index;
					} else if (!struct_parsing_context_stack_.empty()) {
						const auto& struct_ctx = struct_parsing_context_stack_.back();
						current_owner_name = struct_ctx.struct_name;
						if (auto owner_type_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(current_owner_name));
							owner_type_it != getTypesByNameMap().end() &&
							owner_type_it->second != nullptr) {
							owner_type_index = owner_type_it->second->registeredTypeIndex();
						}
					}
					if (!current_owner_name.empty()) {
						std::vector<QualifiedTypeMemberAccess> owner_member_chain;
						owner_member_chain.reserve(namespaces.size());
						for (const auto& namespace_part : namespaces) {
							QualifiedTypeMemberAccess member_access;
							member_access.member_name =
								StringTable::getOrInternStringHandle(
									namespace_part.c_str());
							owner_member_chain.push_back(std::move(member_access));
						}
						if (resolveBaseClassMemberTypeChain(
								current_owner_name,
								owner_member_chain) != nullptr) {
							std::vector<StringHandle> dependent_member_names;
							dependent_member_names.reserve(namespaces.size() + 1);
							for (const auto& namespace_part : namespaces) {
								dependent_member_names.push_back(
									StringTable::getOrInternStringHandle(
										namespace_part.c_str()));
							}
							dependent_member_names.push_back(final_identifier.handle());
							qual_id.setDependentQualifiedName(
								makeExpressionDependentQualifiedNameRecord(
									StringTable::getOrInternStringHandle(
										current_owner_name),
									owner_type_index,
									TypeInfo::DependentQualifiedNameRecord::OwnerKind::
										CurrentInstantiation,
									{},
									dependent_member_names));
						}
					}
				}
				if (owner_is_dependent) {
					std::vector<StringHandle> dependent_member_names;
					dependent_member_names.reserve(namespaces.size());
					for (size_t namespace_index = 1;
						namespace_index < namespaces.size();
						++namespace_index) {
						dependent_member_names.push_back(
							StringTable::getOrInternStringHandle(
								namespaces[namespace_index].c_str()));
					}
					dependent_member_names.push_back(final_identifier.handle());
					qual_id.setDependentQualifiedName(
						makeExpressionDependentQualifiedNameRecord(
							owner_handle,
							owner_type_index,
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::
								UnknownSpecialization,
							{},
							dependent_member_names));
				}
			}

			// Check for std::forward intrinsic
			// std::forward<T>(arg) is a compiler intrinsic for perfect forwarding
			// Check if namespace is "std" (single-level namespace with name "std")
			std::string_view ns_qualified_name = gNamespaceRegistry.getQualifiedName(qual_id.namespace_handle());
			if (ns_qualified_name == "std" && qual_id.name() == "forward") {

				// Handle std::forward<T>(arg)
				// For now, we'll treat it as an identity function that preserves references
				// Skip template arguments if present
				if (current_token_.value() == "<") {
					// Skip template arguments: <T> or <iter_reference_t<_It>>
					int angle_bracket_depth = 1;
					advance(); // consume <

					while (angle_bracket_depth > 0 && !current_token_.kind().is_eof()) {
						if (current_token_.value() == "<")
							angle_bracket_depth++;
						else if (current_token_.value() == ">")
							angle_bracket_depth--;
						else if (current_token_.value() == ">>")
							angle_bracket_depth -= 2;
						advance();
					}
				}

				// Now expect (arg)
				if (current_token_.kind().is_eof() || current_token_.value() != "(") {
					return ParseResult::error("Expected '(' after std::forward", final_identifier);
				}
				advance(); // consume '('

				// Parse the single argument
				auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (arg_result.is_error()) {
					return arg_result;
				}

				if (current_token_.kind().is_eof() || current_token_.value() != ")") {
					return ParseResult::error("Expected ')' after std::forward argument", current_token_);
				}
				advance(); // consume ')'

				// std::forward<T>(arg) is essentially an identity function
				// Just return the argument expression itself
				// The type system already preserves the reference type
				result = arg_result.node();
				return ParseResult::success(*result);
			}

			// Check if qualified identifier is followed by template arguments: ns::Template<Args>
			// This must come BEFORE we try to use current_token_ as an operator
			// Phase 1: C++20 Template Argument Disambiguation - try to parse template arguments
			// after qualified identifiers, BUT check if the member is actually a template first
			// to avoid misinterpreting comparisons like _R1::num < _R2::num
			std::optional<TemplateArgumentVector> template_args;
			TemplateAstNodeVector template_arg_nodes;	 // Store the actual expression nodes
			if (current_token_.value() == "<") {
				// Build the qualified name from namespace handle
				StringHandle qualified_name = StringTable::getOrInternStringHandle(buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name()));
				StringHandle member_name = qual_id.nameHandle();

				// Check if the member is a known template before parsing < as template arguments
				// This prevents misinterpreting patterns like _R1::num < _R2::num> where < is comparison
				TemplateNameLookupResult qualified_template_lookup =
					gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							qualified_name,
							TemplateNameLookupKind::Qualified,
							false));
				TemplateNameLookupResult member_template_lookup =
					gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							member_name,
							TemplateNameLookupKind::Ordinary,
							false));
				bool is_known_template =
					!qualified_template_lookup.empty() ||
					!member_template_lookup.empty();

				// Also check if the base is a template parameter - if so, the member is likely NOT a template
				bool base_is_template_param = false;
				if (!qual_id.namespace_handle().isGlobal()) {
					std::string_view base_name = gNamespaceRegistry.getRootNamespaceName(qual_id.namespace_handle());
					for (const auto& param_name : currentTemplateParamNames()) {
						if (StringTable::getStringView(param_name) == base_name) {
							base_is_template_param = true;
							break;
						}
					}
				}

				// Decide whether to parse template arguments
				bool should_parse_template_args = true;
				if (!is_known_template && (context == ExpressionContext::TemplateTypeArg || base_is_template_param)) {
					// Member is NOT a known template and we're in a context where < is likely comparison
					FLASH_LOG_FORMAT(Parser, Debug,
									 "Qualified identifier '{}' member is not a known template - treating '<' as comparison operator (context={}, base_is_param={})",
									 qualified_name.view(), static_cast<int>(context), base_is_template_param);
					should_parse_template_args = false;
				}

				if (should_parse_template_args) {
					FLASH_LOG_FORMAT(Parser, Debug, "Qualified identifier '{}' followed by '<', attempting template argument parsing", qualified_name.view());
					if (is_known_template) {
						template_args = parse_explicit_template_arguments(
							!qualified_template_lookup.empty()
								? qualified_template_lookup
								: member_template_lookup,
							&template_arg_nodes);
					} else {
						template_args = parse_explicit_template_arguments(&template_arg_nodes);
					}
				}

				if (template_args.has_value()) {
					FLASH_LOG_FORMAT(Parser, Debug, "Successfully parsed {} template arguments for '{}'", template_args->size(), qualified_name.view());

					// First, check if this is a variable template (most common case for traits like is_reference_v<T>)
					auto var_template_opt = gTemplateRegistry.lookupVariableTemplate(qualified_name);
					if (!var_template_opt.has_value()) {
						// Try with simple name
						var_template_opt = gTemplateRegistry.lookupVariableTemplate(qual_id.name());
					}

					// If still not found, check if the base is a struct/class name (not a namespace)
					// For patterns like StructName::member_template<Args>, we need to build the qualified name manually
					std::string_view struct_qualified_name;
					if (!var_template_opt.has_value() && !namespaces.empty()) {
						// Build struct-qualified name: "StructName::member"
						struct_qualified_name = buildQualifiedNameFromStrings(namespaces, qual_id.name());

						FLASH_LOG_FORMAT(Templates, Trace, "Trying struct-qualified variable template lookup: '{}'", struct_qualified_name);
						var_template_opt = gTemplateRegistry.lookupVariableTemplate(struct_qualified_name);
						if (var_template_opt.has_value()) {
							FLASH_LOG(Templates, Trace, "Found variable template with struct-qualified name!");
						} else {
							FLASH_LOG(Templates, Trace, "Variable template NOT found with struct-qualified name");
						}
					}

					if (var_template_opt.has_value()) {
						// Determine which name to use for instantiation
						std::string_view template_name_for_instantiation = qualified_name.view();
						if (!struct_qualified_name.empty()) {
							template_name_for_instantiation = struct_qualified_name;
						}

						FLASH_LOG(Templates, Trace, "Found variable template, instantiating: ", template_name_for_instantiation);
						// Try instantiation with determined name first, fall back to simple name
						auto instantiated_var = try_instantiate_variable_template(template_name_for_instantiation, *template_args, nullptr);
						if (!instantiated_var.has_value()) {
							instantiated_var = try_instantiate_variable_template(qual_id.name(), *template_args, nullptr);
						}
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
								inst_name = qualified_name.view();	// Fallback
							}

							FLASH_LOG(Templates, Debug, "Successfully instantiated variable template: ", qualified_name);

							// Return identifier reference to the instantiated variable
							Token inst_token(Token::Type::Identifier, inst_name,
											 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
							result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
							return ParseResult::success(*result);
						}
					}

					// Check if this is a concept application (e.g., std::same_as<T, U>)
					// Concepts evaluate to boolean values at compile time
					auto concept_opt = gConceptRegistry.lookupConcept(qualified_name.view());
					if (!concept_opt.has_value()) {
						// Try with simple name
						concept_opt = gConceptRegistry.lookupConcept(qual_id.name());
					}

					const bool has_dependent_explicit_template_args =
						explicitTemplateArgsRequireDeferredInstantiation(*template_args);
					if (concept_opt.has_value() && !has_dependent_explicit_template_args) {
						FLASH_LOG_FORMAT(Parser, Debug, "Found concept '{}' with template arguments (qualified lookup)", qualified_name.view());

						// Evaluate the concept constraint with the provided template arguments
						const auto& concept_node = concept_opt->as<ConceptDeclarationNode>();
						auto constraint_result = evaluateConstraint(concept_node, *template_args, *this);

						// Create a BoolLiteralNode with the result
						bool concept_satisfied = constraint_result.satisfied();
						Token bool_token(Token::Type::Keyword, concept_satisfied ? "true"sv : "false"sv,
										 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
						result = emplace_node<ExpressionNode>(BoolLiteralNode(bool_token, concept_satisfied));
						return ParseResult::success(*result);
					}
					if (concept_opt.has_value() && has_dependent_explicit_template_args) {
						FLASH_LOG_FORMAT(
							Parser,
							Debug,
							"Deferring eager concept evaluation for dependent concept-id '{}'",
							qualified_name.view());
					}

					// Check if this is an alias template (like detail::cref<int> -> int)
					// Alias templates should resolve to their underlying type
					auto alias_opt = gTemplateRegistry.lookup_alias_template(qualified_name);
					std::string_view alias_lookup_name = qualified_name.view();
					if (!alias_opt.has_value()) {
						// Try with simple name
						alias_opt = gTemplateRegistry.lookup_alias_template(qual_id.name());
						alias_lookup_name = qual_id.name();
					}

					if (alias_opt.has_value()) {
						FLASH_LOG(Templates, Trace, "Found alias template, resolving: ", qualified_name);
						const TemplateAliasNode& alias_node = alias_opt->as<TemplateAliasNode>();
						AliasTemplateMaterializationResult materialized_alias =
							materializeAliasTemplateInstantiation(alias_lookup_name, *template_args);
						if (materialized_alias.resolved_type_info != nullptr) {
							const TypeInfo* resolved_alias_type = materialized_alias.resolved_type_info;
							ResolvedAliasTypeInfo resolved_terminal_alias = resolveAliasTypeInfo(
								resolved_alias_type->registeredTypeIndex().withCategory(
									resolved_alias_type->typeEnum()));
							if (resolved_terminal_alias.terminal_type_info != nullptr) {
								resolved_alias_type = resolved_terminal_alias.terminal_type_info;
							}
							if (!is_struct_type(resolved_alias_type->typeEnum())) {
								std::string_view resolved_type_name =
									StringTable::getStringView(resolved_alias_type->name());
								Token resolved_token(
									Token::Type::Identifier,
									resolved_type_name,
									final_identifier.line(),
									final_identifier.column(),
									final_identifier.file_index());
								result = emplace_node<ExpressionNode>(IdentifierNode(resolved_token));
								return ParseResult::success(*result);
							}
						}
						if (std::optional<TemplateTypeArg> rebound_alias_arg =
								tryRebindAliasTargetTemplateArg(alias_node, *template_args);
							rebound_alias_arg.has_value() && !rebound_alias_arg->is_value) {
							std::string_view rebound_type_name;
							if (const TypeInfo* rebound_type_info =
									tryGetTypeInfo(rebound_alias_arg->type_index);
								rebound_type_info != nullptr) {
								rebound_type_name = StringTable::getStringView(rebound_type_info->name());
							} else {
								rebound_type_name = getTypeName(rebound_alias_arg->category());
							}
							if (!rebound_type_name.empty()) {
								Token rebound_token(
									Token::Type::Identifier,
									rebound_type_name,
									final_identifier.line(),
									final_identifier.column(),
									final_identifier.file_index());
								result = emplace_node<ExpressionNode>(IdentifierNode(rebound_token));
								return ParseResult::success(*result);
							}
						}

						// Get the target type of the alias
						// For a simple alias like `template<typename T> using cref = T;`, the target type is T
						// We need to substitute the template parameter with the actual argument
						const TypeSpecifierNode& target_type = alias_node.target_type_node();
						const auto& param_names = alias_node.template_param_names();

						// Check if the target type is one of the template parameters
						Token target_token = target_type.token();
						if (target_token.type() == Token::Type::Identifier) {
							std::string_view target_name = target_token.value();
							for (size_t i = 0; i < param_names.size() && i < template_args->size(); ++i) {
								if (target_name == param_names[i].view()) {
									// The target type is the i-th template parameter
									// Substitute it with the actual argument
									const TemplateTypeArg& arg = (*template_args)[i];
									if (!arg.is_value) {
										const TypeInfo* type_info = tryGetTypeInfo(arg.type_index);
										if (!type_info)
											continue;
										// It's a type argument - get the type name and create an identifier
										StringHandle type_name_handle = type_info->name();
										std::string_view type_name = StringTable::getStringView(type_name_handle);
										FLASH_LOG_FORMAT(Templates, Trace, "Alias template parameter '{}' resolved to type '{}'", target_name, type_name);

										// Return an IdentifierNode for the resolved type
										Token resolved_token(Token::Type::Identifier, type_name,
															 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
										result = emplace_node<ExpressionNode>(IdentifierNode(resolved_token));
										return ParseResult::success(*result);
									}
									break;
								}
							}
						}

						// If the target type is not a direct parameter reference, fall through to other handling
						FLASH_LOG(Templates, Trace, "Alias template target is not a direct parameter, continuing with class template instantiation");
					}

					Parser::AliasTemplateMaterializationResult materialized_owner =
						materializePrimaryTemplateOwnerForLookup(
							qualified_name.view(),
							qual_id.name(),
							*template_args);
					std::string_view instantiated_name = materialized_owner.instantiated_name;
					if (instantiated_name.empty() && materialized_owner.resolved_type_info != nullptr) {
						instantiated_name =
							StringTable::getStringView(materialized_owner.resolved_type_info->name());
					}
					if (instantiated_name.empty()) {
						auto instantiation_result = try_instantiate_template_explicit(qual_id.name(), *template_args);
						if (!instantiation_result.has_value()) {
							instantiation_result = try_instantiate_template_explicit(qualified_name.view(), *template_args);
							if (!instantiation_result.has_value()) {
								// Template instantiation failed - this might not be a template after all
								// But we successfully parsed template arguments, so continue with the parsed args
								FLASH_LOG_FORMAT(Parser, Warning, "Parsed template arguments but instantiation failed for '{}'", qualified_name.view());
							}
						}
					}

					// Check if followed by :: for member access (Template<T>::member)
					if (!instantiated_name.empty() && current_token_.value() == "::") {
						// Build the owner scope from the concrete materialized owner, not the
						// original qualifier chain. This keeps struct-local alias templates
						// like `Outer::alias_t<...>::member` anchored to the resolved target
						// type instead of incorrectly nesting the target under `Outer`.
						std::string_view concrete_owner_name = instantiated_name;
						if (materialized_owner.resolved_type_info != nullptr) {
							concrete_owner_name = StringTable::getStringView(
								materialized_owner.resolved_type_info->name());
						}
						std::vector<std::string_view> owner_components =
							splitQualifiedNamespace(concrete_owner_name);
						NamespaceHandle full_ns_handle = owner_components.empty()
							? NamespaceRegistry::GLOBAL_NAMESPACE
							: gNamespaceRegistry.getOrCreatePath(
								NamespaceRegistry::GLOBAL_NAMESPACE,
								std::span<const std::string_view>(
									owner_components.data(),
									owner_components.size()));

						// Parse the :: and the member name
						advance(); // consume ::
						// Handle ::template syntax for dependent names (e.g., Host2::template value<int>(2))
						bool member_had_template_keyword = false;
						if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "template") {
							advance(); // consume optional 'template' keyword
							member_had_template_keyword = true;
						}
						if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
							return ParseResult::error("Expected identifier after '::'", current_token_);
						}

						Token member_token = current_token_;
						advance(); // consume member identifier

						// Handle additional :: if present (nested member access)
						while (current_token_.value() == "::") {
							// Add current member to namespace path
							StringHandle member_handle = member_token.handle();
							full_ns_handle = gNamespaceRegistry.getOrCreateNamespace(full_ns_handle, member_handle);
							advance(); // consume ::
							// Handle ::template syntax for dependent names
							member_had_template_keyword = false;
							if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "template") {
								advance(); // consume optional 'template' keyword
								member_had_template_keyword = true;
							}
							if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Identifier) {
								return ParseResult::error("Expected identifier after '::'", current_token_);
							}
							member_token = current_token_;
							advance(); // consume identifier
						}

						if (current_token_.value() == "<" || current_token_.value() == "(") {
							auto member_call_result = try_parse_member_template_function_call(
								gNamespaceRegistry.getQualifiedName(full_ns_handle),
								member_token.value(),
								member_token,
								std::nullopt,
								{});
							if (member_call_result.has_value()) {
								if (member_call_result->is_error()) {
									return *member_call_result;
								}
								result = *member_call_result->node();
								return ParseResult::success(*result);
							}
							if (auto member_var_result =
									try_parse_instantiated_owner_member_variable_template(
										instantiated_name,
										member_token.value(),
										member_token,
										std::nullopt);
								member_var_result.has_value()) {
								return *member_var_result;
							}
						}

						std::optional<TemplateArgumentVector> member_template_args;
						std::vector<ASTNode> member_template_arg_nodes;
						if (current_token_.value() == "<") {
							SaveHandle member_template_arg_start = save_token_position();
							member_template_args = parse_explicit_template_arguments(&member_template_arg_nodes);
							if (!member_template_args.has_value()) {
								restore_token_position(member_template_arg_start);
							} else {
								const bool template_id_disambiguated =
									current_token_.value() == "::" ||
									current_token_.value() == "(";
								const bool known_template =
									qualifiedMemberTemplateIdIsKnown(
										*this,
										gNamespaceRegistry.getQualifiedName(full_ns_handle),
										member_token.handle());
								if (!template_id_disambiguated &&
									!member_had_template_keyword &&
									!known_template) {
									restore_token_position(member_template_arg_start);
									member_template_args.reset();
									member_template_arg_nodes.clear();
								}
							}
						}

						// Create QualifiedIdentifierNode with the complete path (stack-local; copied into ExpressionNode before returning)
						QualifiedIdentifierNode full_qual_id(full_ns_handle, member_token);

						if (member_template_args.has_value() &&
							!member_template_args->empty() &&
							current_token_.value() != "(") {
							std::string_view qualified_member_name =
								buildQualifiedNameFromHandle(
									full_ns_handle,
									member_token.value());
							auto instantiated_var =
								try_instantiate_variable_template(
									qualified_member_name,
									*member_template_args,
									nullptr);
							if (!instantiated_var.has_value()) {
								instantiated_var =
									try_instantiate_variable_template(
										member_token.value(),
										*member_template_args,
										nullptr);
							}
							if (instantiated_var.has_value()) {
								std::string_view inst_name;
								if (instantiated_var->is<VariableDeclarationNode>()) {
									const auto& var_decl =
										instantiated_var->as<VariableDeclarationNode>();
									inst_name =
										var_decl.declaration().identifier_token().value();
								} else if (instantiated_var->is<DeclarationNode>()) {
									inst_name =
										instantiated_var->as<DeclarationNode>()
											.identifier_token()
											.value();
								}
								if (!inst_name.empty()) {
									Token inst_token(
										Token::Type::Identifier,
										inst_name,
										member_token.line(),
										member_token.column(),
										member_token.file_index());
									result = emplace_node<ExpressionNode>(
										IdentifierNode(inst_token));
									return ParseResult::success(*result);
								}
							}
						}

						// Look up the member in the instantiated struct's symbol table
						auto member_lookup = gSymbolTable.lookup_qualified(full_ns_handle, member_token.value());

						// A member alias of the instantiated owner that resolves to a
						// constructible class is itself a type: Owner<Args>::Alias{...}
						// or Owner<Args>::Alias(...) constructs the target through the
						// shared class-construction path instead of a member call.
						if (current_token_.value() == "{" || current_token_.value() == "(") {
							std::string_view member_qualified_name = buildQualifiedNameFromHandle(full_ns_handle, member_token.value());
							Token member_type_token(Token::Type::Identifier, member_qualified_name, member_token.line(), member_token.column(), member_token.file_index());
							if (auto resolved_member_type = tryResolveConstructibleClassAlias(member_type_token)) {
								return parseResolvedClassConstruction(member_type_token, resolved_member_type->first, resolved_member_type->second);
							}
						}

						// If followed by '(', handle as function call (e.g., Template<T>::method())
						if (current_token_.value() == "(") {
							advance(); // consume '('

							auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
								.handle_pack_expansion = true,
								.collect_types = true,
								.expand_simple_packs = true});
							if (!args_result.success) {
								return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
							}
							ChunkedVector<ASTNode> args = std::move(args_result.args);

							if (!consume(")"_tok)) {
								return ParseResult::error("Expected ')' after function call arguments", current_token_);
							}

							// Get the declaration node for the function
							const DeclarationNode* decl_ptr = nullptr;
							std::optional<ASTNode> instantiated_member_lookup;
							std::vector<TypeSpecifierNode> deduced_arg_types =
								apply_lvalue_reference_deduction(args, args_result.arg_types);
							const bool has_dependent_call_arg =
								argTypesAreDeferredTemplateDependent(
									deduced_arg_types,
									currentTemplateParamNames());
							if (member_template_args.has_value()) {
								instantiated_member_lookup =
									tryInstantiateMemberFunctionTemplateCall(gNamespaceRegistry.getQualifiedName(full_ns_handle), member_token.value(), member_template_args,
										deduced_arg_types, !args.empty(), has_dependent_call_arg, std::nullopt, nullptr);
								if (instantiated_member_lookup.has_value() &&
									instantiated_member_lookup->is<FunctionDeclarationNode>()) {
									member_lookup = *instantiated_member_lookup;
									decl_ptr =
										&instantiated_member_lookup
											 ->as<FunctionDeclarationNode>()
											 .decl_node();
								}
							}
							if (member_lookup.has_value()) {
								decl_ptr = getDeclarationNode(*member_lookup);
							}
							if (!decl_ptr) {
								// Member may not be in namespace symbol table - resolve from instantiated struct members.
								auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
								if (type_it != getTypesByNameMap().end() && type_it->second) {
									const StructTypeInfo* struct_info = type_it->second->getStructInfo();
									if (struct_info) {
										StringHandle member_name_handle = member_token.handle();
										const FunctionDeclarationNode* first_name_match = nullptr;
										size_t call_arg_count = args.size();
										for (const auto& member_func : struct_info->member_functions) {
											if (member_func.getName() == member_name_handle && member_func.function_decl.is<FunctionDeclarationNode>()) {
												const FunctionDeclarationNode& candidate = member_func.function_decl.as<FunctionDeclarationNode>();
												if (!first_name_match) {
													first_name_match = &candidate;
												}
												if (candidate.parameter_nodes().size() == call_arg_count) {
													member_lookup = member_func.function_decl;
													decl_ptr = &candidate.decl_node();
													break;
												}
											}
										}
										if (!decl_ptr && first_name_match) {
											decl_ptr = &first_name_match->decl_node();
										}
									}
								}
							}
							if (member_lookup.has_value() && member_lookup->is<FunctionDeclarationNode>()) {
								const FunctionDeclarationNode& func_decl = member_lookup->as<FunctionDeclarationNode>();
								StringHandle class_name_handle = StringTable::getOrInternStringHandle(instantiated_name);
								auto inst_type_it = getTypesByNameMap().find(class_name_handle);
								if (!func_decl.is_materialized() && inst_type_it != getTypesByNameMap().end() && inst_type_it->second->isTemplateInstantiation()) {
									LazyMemberKey member_key = LazyMemberKey::exact(
										class_name_handle,
										func_decl);
									if (isHardUseLikeInstantiationMode() &&
										LazyMemberInstantiationRegistry::getInstance().needsInstantiation(member_key)) {
										auto instantiated_func = instantiateLazyMemberIfNeeded(member_key);
										if (!instantiated_func.has_value() || !instantiated_func->is<FunctionDeclarationNode>()) {
											return ParseResult::error(
												"Failed to materialize lazy member function '" + std::string(member_token.value()) + "'",
												member_token);
										}
										member_lookup = instantiated_func;
										decl_ptr = &instantiated_func->as<FunctionDeclarationNode>().decl_node();
									}
								}
							}
							if (!decl_ptr) {
							// Create a forward declaration
								auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, Token(), CVQualifier::None);
								auto forward_decl = emplace_node<DeclarationNode>(type_node, member_token);
								member_lookup = forward_decl;
								decl_ptr = &forward_decl.as<DeclarationNode>();
							}

							result = emplace_node<ExpressionNode>(
								makeCallExprFromNode(*member_lookup, std::move(args), member_token));
							if (member_template_args.has_value() &&
								!member_template_args->empty() &&
								!member_template_arg_nodes.empty()) {
								setCallTemplateArguments(
									result->as<ExpressionNode>(),
									std::move(member_template_arg_nodes));
							}
							if (member_lookup.has_value() && member_lookup->is<FunctionDeclarationNode>()) {
								const FunctionDeclarationNode& func_decl = member_lookup->as<FunctionDeclarationNode>();
								attachResolvedOrdinaryDirectCallMetadata(
									result->as<ExpressionNode>(),
									current_template_definition_lookup_context_,
									member_token,
									deduced_arg_types,
									has_dependent_call_arg,
									func_decl,
									true,
									false,
									buildQualifiedNameFromHandle(
										full_ns_handle,
										member_token.value()));
							}

							return ParseResult::success(*result);
						}

						attachQualifiedIdentifierTemplateArguments(
							full_qual_id,
							member_template_args,
							member_template_arg_nodes);
						if (context == ExpressionContext::Normal) {
							const TypeInfo* designator_owner_type = materialized_owner.resolved_type_info;
							if (designator_owner_type == nullptr) {
								designator_owner_type = findTypeByName(StringTable::getOrInternStringHandle(instantiated_name));
							}
							const StructDeclarationNode* designator_owner_struct = nullptr;
							if (materialized_owner.instantiated_struct_node.has_value()) {
								designator_owner_struct = &materialized_owner.instantiated_struct_node->as<StructDeclarationNode>();
							}
							const auto materialization_error = materializeQualifiedTemplateStaticFunctionDesignator(
								designator_owner_type, designator_owner_struct, member_token);
							if (materialization_error.has_value()) {
								return *materialization_error;
							}
						}
						result = emplace_node<ExpressionNode>(full_qual_id);
						return ParseResult::success(*result);
					}

					// Template instantiation succeeded
					// Don't return early - let it fall through to normal lookup which will find the instantiated type
				}
				// Not a template - let it fall through to be parsed as operator<
			}

			// Try to look up the qualified identifier
			auto identifierType = gSymbolTable.lookup_qualified(qual_id.qualifiedIdentifier());

			// Check if this is a brace initialization: ns::Template<Args>{}
			if (template_args.has_value() && current_token_.value() == "{") {
				// Parse the brace initialization using the helper
				ParseResult brace_init_result = parse_template_brace_initialization(*template_args, qual_id.name(), final_identifier);
				if (!brace_init_result.is_error() && brace_init_result.node().has_value()) {
					return brace_init_result;
				}
				// If parsing failed, fall through to function call check
			}

			// Resolve aliases before classifying qualified value construction.
			if (!template_args.has_value() && (peek() == "{"_tok || peek() == "("_tok)) {
				std::string_view qualified_name = buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name());
				Token type_token(Token::Type::Identifier, qualified_name, final_identifier.line(), final_identifier.column(),
					final_identifier.file_index());
				if (auto resolved_type = tryResolveConstructibleClassAlias(type_token)) {
					return parseResolvedClassConstruction(type_token, resolved_type->first, resolved_type->second);
				}
				if (const TypeInfo* type_info = lookupTypeInCurrentContext(type_token.handle());
					type_info && (type_info->isTypeAlias() || type_info->isEnum())) {
					return parse_functional_cast(qualified_name, type_token);
				}
			}

			// Check if this is a qualified class-template functional-style cast: ns::Template<Args>()
			if (template_args.has_value() && current_token_.value() == "(") {
				bool has_dependent_template_args = false;
				for (const auto& template_arg : *template_args) {
					if (template_arg.is_dependent || template_arg.dependent_name.isValid()) {
						has_dependent_template_args = true;
						break;
					}
				}
				if (!has_dependent_template_args) {
					std::string_view qualified_name = buildQualifiedNameFromHandle(
						qual_id.namespace_handle(),
						qual_id.name());
					AliasTemplateMaterializationResult materialized_owner =
						materializePrimaryTemplateOwnerForConstructorLookup(
							qualified_name,
							qual_id.name(),
							*template_args);
					if (!materialized_owner.instantiated_name.empty()) {
						return parseMaterializedTemplateFunctionalCast(
							materialized_owner,
							final_identifier);
					}
				}
			}

			// Check if followed by '(' for function call
			if (current_token_.value() == "(") {
				Token open_paren_token = current_token_;
				advance(); // consume '('

				// Parse function arguments using unified helper (expand simple packs for qualified calls)
				auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
					.handle_pack_expansion = true,
					.collect_types = true,
					.expand_simple_packs = true});
				if (!args_result.success) {
					return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
				}
				ChunkedVector<ASTNode> args = std::move(args_result.args);
				std::vector<TypeSpecifierNode> arg_types =
					apply_lvalue_reference_deduction(args, args_result.arg_types);
				const bool has_deferred_qualified_call_args =
					argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
					argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after function call arguments", current_token_);
				}

				const std::string_view parsed_qualified_name =
					buildQualifiedNameFromHandle(
						qual_id.namespace_handle(),
						qual_id.name());
				std::string_view resolved_qualified_name =
					parsed_qualified_name;
				if (const size_t parsed_scope_sep =
						parsed_qualified_name.rfind("::");
					parsed_scope_sep != std::string_view::npos) {
					const std::string_view owner_name =
						parsed_qualified_name.substr(0, parsed_scope_sep);
					const std::string_view member_name =
						parsed_qualified_name.substr(parsed_scope_sep + 2);
					ResolvedQualifiedOwner resolved_owner =
						resolveQualifiedOwnerForLookup(owner_name);
					if (resolved_owner.resolved_as_nested_owner_extension) {
						resolved_qualified_name =
							StringBuilder()
								.append(resolved_owner.lookup_name)
								.append("::")
								.append(member_name)
								.commit();
					}
				}

				if (!template_args.has_value()) {
					const auto& types_by_name = getTypesByNameMap();
					StringHandle qualified_handle =
						StringTable::getOrInternStringHandle(
							resolved_qualified_name);
					auto type_it = types_by_name.find(qualified_handle);
					const bool supports_constructor_call =
						type_it != types_by_name.end() &&
						(type_it->second->isStruct() || type_it->second->isEnum());
					if (supports_constructor_call) {
						const TypeInfo& type_info = *type_it->second;
						const SizeInBits type_size = type_info.sizeInBits();
						auto type_spec_node = emplace_node<TypeSpecifierNode>(
							type_info.type_index_.withCategory(type_info.category()),
							type_size,
							final_identifier,
							CVQualifier::None,
							ReferenceQualifier::None);
						result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), final_identifier));
						return ParseResult::success(*result);
					}
				}

				if (!template_args.has_value() &&
					identifierType.has_value() &&
					!identifierType->is<FunctionDeclarationNode>() &&
					!identifierType->is<TemplateFunctionDeclarationNode>()) {
					result = emplace_node<ExpressionNode>(
						QualifiedIdentifierNode(
							qual_id.namespace_handle(),
							qual_id.identifier_token()));
					if (ParseResult call_result = finalizePostfixCallExpression(
							result,
							open_paren_token,
							std::move(args),
							std::move(arg_types));
						call_result.is_error()) {
						return call_result;
					}
					return ParseResult::success(*result);
				}

				if (auto err = tryQualifiedPhase1Lookup(qual_id,
						resolved_qualified_name,
						template_args, has_deferred_qualified_call_args, arg_types, args, identifierType)) {
					return *err;
				}

				// If not found OR if it's a template (not an instantiated function), try template instantiation
				// Also try if explicit template arguments were provided (to handle overload resolution)
				const bool has_any_explicit_template_args =
					template_args.has_value() && !template_args->empty();
				bool has_dependent_explicit_template_args = false;
				if (((!identifierType.has_value() || identifierType->is<TemplateFunctionDeclarationNode>()) ||
					 has_any_explicit_template_args) &&
					current_linkage_ != Linkage::C &&
					!has_deferred_qualified_call_args) {
					// Build qualified template name
					std::string_view qualified_name = resolved_qualified_name;

					// Phase 1 C++20: If we have explicit template arguments, use them instead of deducing
					if (has_any_explicit_template_args) {
						FLASH_LOG_FORMAT(Parser, Debug, "Using explicit template arguments for function call to '{}'", qualified_name);

						has_dependent_explicit_template_args =
							explicitTemplateArgsRequireDeferredInstantiation(*template_args);

						if (!has_dependent_explicit_template_args) {
							std::optional<ASTNode> template_inst = try_instantiate_template_explicit(qualified_name, *template_args, arg_types);
							if (!template_inst.has_value()) {
								template_inst = try_instantiate_template_explicit(qual_id.name(), *template_args, arg_types);
							}

							if (const FunctionDeclarationNode* func_decl =
									get_function_decl_node(template_inst);
								func_decl != nullptr) {
								identifierType = ASTNode(func_decl);
								FLASH_LOG_FORMAT(Parser, Debug, "Successfully instantiated function template '{}' with explicit arguments", qualified_name);
							}
						}
					}

					// If still not found, try deducing from function arguments.
					// But skip deduction when explicit template args are dependent -
					// deduction cannot correctly handle this case and the expression
					// must be deferred to template instantiation time.
					if ((!identifierType.has_value() || identifierType->is<TemplateFunctionDeclarationNode>()) &&
						!has_dependent_explicit_template_args) {
						// Try to instantiate the qualified template function
						if (!arg_types.empty()) {
							std::optional<ASTNode> template_inst = try_instantiate_template(qualified_name, arg_types);
							if (const FunctionDeclarationNode* func_decl =
									get_function_decl_node(template_inst);
								func_decl != nullptr) {
								identifierType = ASTNode(func_decl);
							}
						}
					}
				}

				// When explicit template arguments are dependent and instantiation failed,
				// the call expression must use a dependent placeholder return type so that
				// decltype(...) defers resolution to template instantiation time.
				bool keep_single_template_decl_for_dependent_call = false;
				const void* definition_bound_template_declaration = nullptr;
				if (has_dependent_explicit_template_args &&
					identifierType.has_value() &&
					identifierType->is<TemplateFunctionDeclarationNode>()) {
					const std::vector<TemplateNameLookupCandidate> template_candidates =
						lookupFunctionTemplateCandidatesForInstantiation(
							resolved_qualified_name,
							0);
					keep_single_template_decl_for_dependent_call =
						template_candidates.size() == 1 &&
						!gTemplateRegistry.hasExactSpecializationsForName(
							resolved_qualified_name);
					if (keep_single_template_decl_for_dependent_call) {
						definition_bound_template_declaration =
							identifierType->raw_pointer();
					}
				}
				if (has_dependent_explicit_template_args &&
					(!identifierType.has_value() ||
					 (identifierType->is<TemplateFunctionDeclarationNode>() &&
					  !keep_single_template_decl_for_dependent_call))) {
					// Use Auto category to signal that the return type is dependent
					TypeSpecifierNode placeholder_type(TypeCategory::Auto, TypeQualifier::None,
						get_type_size_bits(TypeCategory::Auto), final_identifier, CVQualifier::None);
					auto type_node = emplace_node<TypeSpecifierNode>(placeholder_type);
					auto placeholder_decl = emplace_node<DeclarationNode>(type_node, final_identifier);
					identifierType = placeholder_decl;
				}

				// If still not found, create a forward declaration
				if (!identifierType) {
					// Validate namespace exists before creating forward declaration (catches f2::func when f2 undeclared)
					if (!validateQualifiedNamespace(qual_id.namespace_handle(), qual_id.identifier_token(), parsing_template_depth_ > 0)) {
						const std::string message = std::string(StringBuilder()
							.append("Use of undeclared identifier '")
							.append(buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name()))
							.append("'")
							.commit());
						context_.diagnostics().report(
							DiagnosticId::UndeclaredQualifiedIdentifier,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(qual_id.identifier_token()),
							message,
							{});
						return ParseResult::error(message, qual_id.identifier_token());
					}
					auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, Token(), CVQualifier::None);
					auto forward_decl = emplace_node<DeclarationNode>(type_node, qual_id.identifier_token());
					identifierType = forward_decl;
				}

				// Get the DeclarationNode (works for both DeclarationNode and FunctionDeclarationNode)
				const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType);
				if (!decl_ptr) {
					return ParseResult::error("Invalid function declaration (template args path)", current_token_);
				}

				FLASH_LOG(Parser, Debug, "Creating CallExprNode for qualified identifier with template args");
				// Create function call node with the qualified identifier
				result = emplace_node<ExpressionNode>(
					makeCallExprFromNode(*identifierType, std::move(args), qual_id.identifier_token()));
				if (const TypeInfo::DependentQualifiedNameRecord* dependent_record =
						qual_id.dependentQualifiedName();
					dependent_record != nullptr) {
					setCallDependentQualifiedLookupRecord(
						result->as<ExpressionNode>(),
						*dependent_record);
				}

				// If explicit template arguments were provided, store them in the call expression
				// This is needed for deferred template-dependent expressions (e.g., decltype(base_trait<T>()))
				if (has_any_explicit_template_args && template_arg_nodes.empty()) {
					template_arg_nodes = materializeTemplateArgumentNodes(*template_args, qual_id.identifier_token());
				} else if (has_any_explicit_template_args) {
					syncTemplateArgumentNodeMetadata(template_arg_nodes, *template_args);
				}
				bool has_explicit_template_args = has_any_explicit_template_args && !template_arg_nodes.empty();
				if (has_explicit_template_args) {
					setCallTemplateArguments(result->as<ExpressionNode>(), std::move(template_arg_nodes));
					FLASH_LOG(Templates, Trace, "Stored ", template_arg_nodes.size(), " template argument nodes in call expression (path 1)");
				}

				// Store the qualified source name for template lookup during constexpr evaluation
				std::string_view qualified_name = resolved_qualified_name;
				if (identifierType->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
					attachResolvedQualifiedDirectCallMetadata(
						result->as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						qual_id.identifier_token(),
						arg_types,
						has_deferred_qualified_call_args,
						func_decl,
						qualified_name);
				} else {
					setCallQualifiedName(result->as<ExpressionNode>(), qualified_name);
				}
				if (!identifierType->is<FunctionDeclarationNode>() &&
					has_explicit_template_args) {
					std::optional<TemplateDefinitionLookupContext>
						deferred_definition_lookup_context;
					if ((current_template_definition_lookup_context_ != nullptr &&
						 current_template_definition_lookup_context_->is_valid()) ||
						parsing_template_depth_ > 0 ||
						hasActiveTemplateParameters()) {
						StringHandle current_instantiation_name{};
						if (!member_function_context_stack_.empty()) {
							current_instantiation_name =
								member_function_context_stack_.back().struct_name;
						} else if (!struct_parsing_context_stack_.empty() &&
								   !struct_parsing_context_stack_.back().struct_name.empty()) {
							current_instantiation_name =
								StringTable::getOrInternStringHandle(
									struct_parsing_context_stack_.back().struct_name);
						}
						deferred_definition_lookup_context =
							buildDefinitionLookupContextFromToken(
								qual_id.identifier_token(),
								current_instantiation_name);
					}
					const TemplateDefinitionLookupContext* definition_lookup_context =
						deferred_definition_lookup_context.has_value()
							? &*deferred_definition_lookup_context
							: current_template_definition_lookup_context_;
					attachDeferredQualifiedDirectCallMetadata(
						result->as<ExpressionNode>(),
						definition_lookup_context,
						qual_id.identifier_token(),
						qualified_name,
						definition_bound_template_declaration);
				}
			} else {
				// Just a qualified identifier reference
				attachQualifiedIdentifierTemplateArguments(
					qual_id,
					template_args,
					template_arg_nodes);
				result = emplace_node<ExpressionNode>(qual_id);
			}

			if (result.has_value())
				return ParseResult::success(*result);
		}

		// Get the identifier's type information from the symbol table
		// Use template-aware lookup if we're parsing a template body OR if we have template parameters
		// in scope (e.g., when parsing template parameter defaults that reference earlier parameters)
		std::optional<ASTNode> identifierType;
		if (hasActiveTemplateParameters()) {
			// Template-aware lookup: checks if identifier is a template parameter first
			identifierType = gSymbolTable.lookup(identifier_token.handle(), gSymbolTable.get_current_scope_handle(), &currentTemplateParamNames());
			FLASH_LOG_FORMAT(Parser, Debug, "Template-aware lookup for '{}', template_params_count={}", identifier_token.value(), currentTemplateParamCount());
		} else {
			identifierType = lookup_symbol(identifier_token.handle());
		}
		if (!identifierType.has_value() &&
			current_template_definition_lookup_context_ != nullptr &&
			current_template_definition_lookup_context_->is_valid()) {
			std::vector<ASTNode> definition_candidates =
				lookupDefinitionContextOrdinaryCandidates(
					*current_template_definition_lookup_context_,
					identifier_token.handle());
			filterPhase1OrdinaryFunctionOverloads(definition_candidates);
			for (const ASTNode& candidate : definition_candidates) {
				if (is_function_or_template_function(candidate)) {
					(void)gSymbolTable.insert(identifier_token.handle(), candidate);
				}
			}
			if (!definition_candidates.empty()) {
				identifierType = definition_candidates.front();
			}
		}

		FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' lookup result: {}, peek='{}', member_function_context_stack_ size={}",
						 identifier_token.value(), identifierType.has_value() ? "found" : "not found",
						 !peek().is_eof() ? peek_info().value() : "N/A",
						 member_function_context_stack_.size());

		struct CurrentStructFunctionLookupResult {
			bool found_any = false;
			bool found_non_static = false;
		};

		auto registerCurrentStructFunctionOverloadsForContext =
			[&](const StructDeclarationNode* struct_node,
				const StructTypeInfo* struct_info,
				std::string_view log_context) -> CurrentStructFunctionLookupResult {
			CurrentStructFunctionLookupResult lookup_result;

			auto registerFunctionDecl = [&](const ASTNode& function_decl) {
				if (!function_decl.is<FunctionDeclarationNode>()) {
					return false;
				}
				const auto& func_decl = function_decl.as<FunctionDeclarationNode>();
				if (func_decl.decl_node().identifier_token().handle() != identifier_token.handle()) {
					return false;
				}
				gSymbolTable.insert(identifier_token.value(), function_decl);
				identifierType = function_decl;
				lookup_result.found_any = true;
				lookup_result.found_non_static |= !func_decl.is_static();
				FLASH_LOG_FORMAT(Parser, Debug,
								 "Resolved {} member function '{}' from {}",
								 func_decl.is_static() ? "static" : "non-static",
								 identifier_token.value(),
								 log_context);
				return true;
			};

			auto registerCurrentStructDecls = [&](const StructDeclarationNode* current_struct_node) {
				bool found_in_current_struct = false;
				if (current_struct_node == nullptr) {
					return false;
				}
				for (const auto& member_func : current_struct_node->member_functions()) {
					found_in_current_struct |= registerFunctionDecl(member_func.function_declaration);
				}
				return found_in_current_struct;
			};

			auto registerCurrentStructInfoDecls = [&](const StructTypeInfo* current_struct_info) {
				bool found_in_current_struct = false;
				if (current_struct_info == nullptr) {
					return false;
				}
				for (const auto& member_func : current_struct_info->member_functions) {
					found_in_current_struct |= registerFunctionDecl(member_func.function_decl);
				}
				return found_in_current_struct;
			};

			bool found_in_current_struct = registerCurrentStructDecls(struct_node);
			if (!found_in_current_struct) {
				found_in_current_struct = registerCurrentStructInfoDecls(struct_info);
			}
			if (found_in_current_struct || struct_info == nullptr) {
				return lookup_result;
			}

			std::vector<TypeIndex> base_classes_to_search;
			base_classes_to_search.reserve(struct_info->base_classes.size());
			for (const auto& base : struct_info->base_classes) {
				base_classes_to_search.push_back(base.type_index);
			}

			for (size_t i = 0; i < base_classes_to_search.size(); ++i) {
				TypeIndex base_idx = base_classes_to_search[i];
				const TypeInfo* base_type_info = tryGetTypeInfo(base_idx);
				if (!base_type_info) {
					continue;
				}

				const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
				if (!base_struct_info) {
					continue;
				}

				for (const auto& member_func : base_struct_info->member_functions) {
					registerFunctionDecl(member_func.function_decl);
				}

				for (const auto& nested_base : base_struct_info->base_classes) {
					bool already_in_list = false;
					for (TypeIndex existing : base_classes_to_search) {
						if (existing == nested_base.type_index) {
							already_in_list = true;
							break;
						}
					}
					if (!already_in_list) {
						base_classes_to_search.push_back(nested_base.type_index);
					}
				}
			}

			return lookup_result;
		};

		auto registerCurrentStructFunctionOverloads = [&]() -> CurrentStructFunctionLookupResult {
			if (!member_function_context_stack_.empty()) {
				const auto& member_ctx = member_function_context_stack_.back();
				const StructTypeInfo* struct_info = member_ctx.local_struct_info;
				if (struct_info == nullptr) {
					if (const TypeInfo* type_info = tryGetTypeInfo(member_ctx.struct_type_index)) {
						struct_info = type_info->getStructInfo();
					}
				}

				CurrentStructFunctionLookupResult lookup_result =
					registerCurrentStructFunctionOverloadsForContext(
						member_ctx.struct_node,
						struct_info,
						"member function context");
				if (lookup_result.found_any) {
					return lookup_result;
				}
			}

			if (!struct_parsing_context_stack_.empty()) {
				const auto& struct_ctx = struct_parsing_context_stack_.back();
				const StructTypeInfo* struct_info = struct_ctx.local_struct_info;
				if (struct_info == nullptr && !struct_ctx.struct_name.empty()) {
					auto struct_it = getTypesByNameMap().find(
						StringTable::getOrInternStringHandle(struct_ctx.struct_name));
					if (struct_it != getTypesByNameMap().end()) {
						struct_info = struct_it->second->getStructInfo();
					}
				}
				return registerCurrentStructFunctionOverloadsForContext(
					struct_ctx.struct_node,
					struct_info,
					"struct parsing context");
			}

			return {};
		};

		// BUGFIX: Check if we're in member-function or class-body parsing context and this identifier is a member function.
		// This handles both member bodies and expressions inside the class body such as using-alias decltype(...) probes.
		// Declare these flags here so they're visible throughout the rest of the function.
		bool found_member_function_in_context = false;
		bool resolved_member_function_from_context = false;
		if (peek() == "("_tok &&
			(!identifierType.has_value() || identifierType->is<FunctionDeclarationNode>())) {
			CurrentStructFunctionLookupResult current_struct_lookup =
				registerCurrentStructFunctionOverloads();
			const bool class_scope_decltype_without_implicit_object =
				member_function_context_stack_.empty() &&
				context == ExpressionContext::Decltype;
			found_member_function_in_context =
				current_struct_lookup.found_non_static &&
				!class_scope_decltype_without_implicit_object;
			resolved_member_function_from_context = current_struct_lookup.found_any;
			if (class_scope_decltype_without_implicit_object &&
				current_struct_lookup.found_non_static &&
				identifierType.has_value() &&
				identifierType->is<FunctionDeclarationNode>() &&
				!identifierType->as<FunctionDeclarationNode>().is_static()) {
				const std::string message =
					"Call of non-static member function requires an object";
				context_.diagnostics().report(
					DiagnosticId::NonStaticMemberFunctionCall,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(identifier_token),
					message,
					{});
				return ParseResult::error(
					message,
					identifier_token);
			}
		}

		// BUGFIX: If we detected a member function call with implicit 'this', handle it here
		// This must be done BEFORE the `if (!identifierType)` block, because identifierType IS set
		if (found_member_function_in_context && peek() == "("_tok) {
			FLASH_LOG_FORMAT(Parser, Debug, "Handling member function call '{}' with implicit 'this'", identifier_token.value());
			advance(); // consume '('

			// Parse function arguments
			ChunkedVector<ASTNode> args;
			while (!current_token_.kind().is_eof() &&
				   (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")")) {
				ParseResult argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (argResult.is_error()) {
					return argResult;
				}
				if (auto node = argResult.node()) {
					// Check for pack expansion (...) after the argument
					if (peek() == "..."_tok) {
						Token ellipsis_token = peek_info();
						advance(); // consume '...'
						auto pack_expr = emplace_node<ExpressionNode>(
							PackExpansionExprNode(*node, ellipsis_token));
						args.push_back(pack_expr);
					} else {
						args.push_back(*node);
					}
				}

				if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == ",") {
					advance(); // consume ','
				} else if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")") {
					return ParseResult::error("Expected ',' or ')' in function arguments", current_token_);
				}
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after function arguments", current_token_);
			}

			// Create implicit 'this' expression
			Token this_token(Token::Type::Keyword, "this"sv, identifier_token.line(), identifier_token.column(), identifier_token.file_index());
			auto this_node = emplace_node<ExpressionNode>(IdentifierNode(this_token));

			// Rank overloads against the implied object parameter's cv so a const
			// method body selects the const overload (declaration order must not win).
			const FunctionDeclarationNode* resolved_func =
				tryResolveConcreteMemberFunction(this_node, identifier_token.value());
			const FunctionDeclarationNode& func_decl =
				resolved_func != nullptr
					? *resolved_func
					: identifierType->as<FunctionDeclarationNode>();

			// Create unified member call with implicit 'this'
			result = emplace_node<ExpressionNode>(
				makeResolvedMemberCallExpr(this_node, func_decl, std::move(args), identifier_token));
			std::vector<TypeSpecifierNode> member_arg_types;
			CallExprNode& implicit_this_call =
				std::get<CallExprNode>(result->as<ExpressionNode>());
			if (tryCollectOrdinaryDirectCallArgTypes(
					implicit_this_call.arguments(),
					&member_arg_types)) {
				attachResolvedReceiverDirectCallMetadata(
					result->as<ExpressionNode>(),
					current_template_definition_lookup_context_,
					identifier_token,
					member_arg_types,
					argsHaveDeferredTemplateDependency(
						implicit_this_call.arguments(),
						currentTemplateParamNames()) ||
						argTypesAreDeferredTemplateDependent(
							member_arg_types,
							currentTemplateParamNames()),
					func_decl,
					!member_function_context_stack_.empty()
						? StringTable::getStringView(member_function_context_stack_.back().struct_name)
						: (!struct_parsing_context_stack_.empty()
							? std::string_view(struct_parsing_context_stack_.back().struct_name)
							: std::string_view{}));
			}

			FLASH_LOG_FORMAT(Parser, Debug, "Created CallExprNode for implicit this-call '{}'", identifier_token.value());
			return ParseResult::success(*result);
		}

		// BUGFIX: If identifier not found in symbol table, check static members of current struct first.
		// This handles cases like: static_assert(value == 42, "msg"); where value is a static member.
		// Static members should be visible in expressions within the same struct.
		bool found_as_type_alias = false;
		if (!identifierType && !struct_parsing_context_stack_.empty()) {
			StringHandle identifier_handle = identifier_token.handle();
			const auto& ctx = struct_parsing_context_stack_.back();
			FLASH_LOG_FORMAT(Parser, Debug, "Checking struct context for '{}': struct_node={}, local_struct_info={}",
							 identifier_token.value(), ctx.struct_node != nullptr, ctx.local_struct_info != nullptr);

			// Check the struct_node's static_members (for non-template structs)
			if (ctx.struct_node != nullptr) {
				for (const auto& static_member : ctx.struct_node->static_members()) {
					if (static_member.name == identifier_handle) {
						FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in current struct node (early lookup)",
										 identifier_token.value());
						found_as_type_alias = true;	// Reuse this flag to prevent "Missing identifier" error
						break;
					}
				}
			}

			// Check local_struct_info (for template classes being parsed)
			if (!found_as_type_alias && ctx.local_struct_info != nullptr) {
				for (const auto& static_member : ctx.local_struct_info->static_members) {
					if (static_member.getName() == identifier_handle) {
						FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in local_struct_info (early lookup)",
										 identifier_token.value());
						found_as_type_alias = true;
						break;
					}
				}
			}

			// BUGFIX: Check for members imported via using-declarations
			// This handles cases like: using BaseClass::__value;
			// where the base class is a dependent template type that can't be resolved yet
			if (!found_as_type_alias) {
				for (const auto& imported_member : ctx.imported_members) {
					if (imported_member == identifier_handle) {
						FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as imported member via using-declaration",
										 identifier_token.value());
						found_as_type_alias = true;
						break;
					}
				}
			}

			// Also search base classes for static members (if base classes are resolved)
			// This handles using-declarations like: using BaseClass::__value;
			// which make base class static members accessible by their simple name
			if (!found_as_type_alias && ctx.local_struct_info != nullptr && !ctx.local_struct_info->base_classes.empty()) {
				FLASH_LOG_FORMAT(Parser, Debug, "Searching base classes for '{}', num_bases={}",
								 identifier_token.value(), ctx.local_struct_info->base_classes.size());
				auto [base_static_member, owner_struct] = ctx.local_struct_info->findStaticMemberRecursive(identifier_handle);
				if (base_static_member) {
					FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in base class '{}'",
									 identifier_token.value(), StringTable::getStringView(owner_struct->getName()));
					found_as_type_alias = true;	// Found it, suppress "Missing identifier" error
				}
			}
		}

		// BUGFIX: If identifier not found in symbol table, check if it's a type alias in getTypesByNameMap()
		// This allows type aliases like false_type, true_type, enable_if_t to be used in specific contexts
		// Only apply this fallback when the identifier is followed by '::' or '(' to ensure
		// we don't break legitimate cases where an identifier should be an error
		// ENHANCED: In TemplateTypeArg context, also check for ',' or '>' or '<' because type aliases
		// and template class names are commonly used as template arguments in <type_traits>
		if (!identifierType && !found_as_type_alias && !peek().is_eof()) {
			std::string_view lookahead_value = peek_info().value();
			// Check getTypesByNameMap() if identifier is followed by :: (qualified name), ( (constructor call), or { (brace init)
			bool should_check_types = (lookahead_value == "::" || lookahead_value == "(" || lookahead_value == "{");

			// In template argument context, also check for various tokens that indicate a type context.
			// Type aliases and template class names are commonly used as template arguments
			// (e.g., first_t<false_type, ...>, __or_<is_reference<T>, is_function<T>>, declval<_Tp&>())
			// The '&' and '&&' handle reference type declarators like T& or T&&
			if (!should_check_types && context == ExpressionContext::TemplateTypeArg) {
				should_check_types = (lookahead_value == "," || lookahead_value == ">" || lookahead_value == ">>" || lookahead_value == "<" ||
									  lookahead_value == "&" || lookahead_value == "&&");
			}

			if (should_check_types) {
				StringHandle identifier_handle = identifier_token.handle();
				const TypeInfo* contextual_type_info = lookupTypeInCurrentContext(identifier_handle);
				if (contextual_type_info) {
					FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as type alias in getTypesByNameMap() (peek='{}', context={})",
									 identifier_token.value(), lookahead_value, context == ExpressionContext::TemplateTypeArg ? "TemplateTypeArg" : "other");
					found_as_type_alias = true;
					// Mark that we found it as a type so it can be used for type references
					// The actual type info will be retrieved later when needed
				} else {
					auto type_it = getTypesByNameMap().find(identifier_handle);
					if (type_it != getTypesByNameMap().end()) {
						FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as type alias in getTypesByNameMap() (peek='{}', context={})",
										 identifier_token.value(), lookahead_value, context == ExpressionContext::TemplateTypeArg ? "TemplateTypeArg" : "other");
						found_as_type_alias = true;
						// Mark that we found it as a type so it can be used for type references
						// The actual type info will be retrieved later when needed
					} else {
					// Try namespace-qualified lookup: if we're inside a namespace, the type alias
					// might be registered with a qualified name (e.g., "std::size_t")
					NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
					if (!current_namespace.isGlobal()) {
						StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, identifier_handle);
						auto qualified_type_it = getTypesByNameMap().find(qualified_handle);
						if (qualified_type_it != getTypesByNameMap().end()) {
							FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as namespace-qualified type alias '{}' in getTypesByNameMap()",
											 identifier_token.value(), StringTable::getStringView(qualified_handle));
							found_as_type_alias = true;
						}
					}

					// If still not found, check for member type aliases in the current struct/class being parsed
					// This handles cases like: using inner_type = int; using outer_type = wrapper<inner_type>;
					if (!found_as_type_alias) {
						// Try member_function_context_stack_ first (for code inside member function bodies)
						if (!member_function_context_stack_.empty()) {
							const auto& ctx = member_function_context_stack_.back();
							if (ctx.struct_node != nullptr) {
								for (const auto& alias : ctx.struct_node->type_aliases()) {
									if (alias.alias_name == identifier_handle) {
										FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as member type alias in current struct (member func context)",
														 identifier_token.value());
										found_as_type_alias = true;
										break;
									}
								}
							}
						}

						// Then try struct_parsing_context_stack_ (for code inside struct body, e.g., type alias definitions)
						if (!found_as_type_alias && !struct_parsing_context_stack_.empty()) {
							const auto& ctx = struct_parsing_context_stack_.back();
							if (ctx.struct_node != nullptr) {
								for (const auto& alias : ctx.struct_node->type_aliases()) {
									if (alias.alias_name == identifier_handle) {
										FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as member type alias in current struct (struct parsing context)",
														 identifier_token.value());
										found_as_type_alias = true;
										break;
									}
								}
							}
						}
					}

					// If still not found, check for static data members in the current struct/class being parsed
					// This handles cases like: using type = typename aligned_storage<_S_len, alignment_value>::type;
					// where _S_len and alignment_value are static const members of the same struct
					if (!found_as_type_alias && !struct_parsing_context_stack_.empty()) {
						const auto& ctx = struct_parsing_context_stack_.back();
						// First try the struct_node's static_members (for member struct templates)
						if (ctx.struct_node != nullptr) {
							for (const auto& static_member : ctx.struct_node->static_members()) {
								if (static_member.name == identifier_handle) {
									FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in current struct node (struct parsing context)",
													 identifier_token.value());
									found_as_type_alias = true;	// Reuse this flag to prevent "Missing identifier" error
									break;
								}
							}
						}

						// Then check local_struct_info (for template classes being parsed where static members are added)
						if (!found_as_type_alias && ctx.local_struct_info != nullptr) {
							for (const auto& static_member : ctx.local_struct_info->static_members) {
								if (static_member.getName() == identifier_handle) {
									FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in local_struct_info (struct parsing context)",
													 identifier_token.value());
									found_as_type_alias = true;	// Reuse this flag to prevent "Missing identifier" error
									break;
								}
							}
						}

						// Finally check StructTypeInfo from getTypesByNameMap() (for already-registered types)
						if (!found_as_type_alias) {
							StringHandle struct_name_handle = StringTable::getOrInternStringHandle(ctx.struct_name);
							auto struct_type_it = getTypesByNameMap().find(struct_name_handle);
							if (struct_type_it != getTypesByNameMap().end() && struct_type_it->second->getStructInfo()) {
								const StructTypeInfo* struct_info = struct_type_it->second->getStructInfo();
								for (const auto& static_member : struct_info->static_members) {
									if (static_member.getName() == identifier_handle) {
										FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as static member in StructTypeInfo (struct parsing context)",
														 identifier_token.value());
										found_as_type_alias = true;	// Reuse this flag to prevent "Missing identifier" error
										break;
									}
								}
							}
						}
					}
					}
				}
			}
		}

		// If identifier is followed by '<' and we're inside a struct context, check if it's a member struct template
		// This handles patterns like: template<typename T> struct Outer<_Tp, Inner<T>> { }
		// where Inner is a member struct template of the enclosing class
		if (!identifierType && !found_as_type_alias && peek() == "<"_tok) {
			if (!struct_parsing_context_stack_.empty()) {
				const auto& ctx = struct_parsing_context_stack_.back();
				// Build qualified name: EnclosingClass::MemberTemplate
				StringBuilder qualified_name;
				qualified_name.append(ctx.struct_name).append("::"sv).append(identifier_token.value());
				std::string_view qualified_name_sv = qualified_name.commit();
				auto member_template = gTemplateRegistry.lookupTemplate(qualified_name_sv);
				if (member_template.has_value()) {
					FLASH_LOG_FORMAT(Parser, Debug, "Identifier '{}' found as member struct template '{}' in enclosing class",
									 identifier_token.value(), qualified_name_sv);
					found_as_type_alias = true;	// Reuse this flag to prevent "Missing identifier" error
				}
			}
		}

		// If identifier is followed by ::, it might be a namespace-qualified identifier
		// This handles both:
		// 1. Identifier not found (might be namespace name)
		// 2. Identifier found but followed by :: (namespace or class scope resolution)
		if (peek() == "::"_tok) {
			// Parse as qualified identifier: Namespace::identifier
			// Even if we don't know if it's a namespace, try parsing it as a qualified identifier
			std::vector<StringType<32>> namespaces;
			Token final_identifier = identifier_token;

			// Collect the qualified path
			while (peek() == "::"_tok) {
				namespaces.emplace_back(StringType<32>(final_identifier.value()));
				advance(); // consume ::

				// Handle qualified operator call: Type::operator=()
				if (peek() == "operator"_tok) {
					advance(); // consume 'operator'
					return parse_qualified_operator_call(final_identifier, namespaces);
				}

				// Get next identifier
				if (!peek().is_identifier()) {
					return ParseResult::error("Expected identifier after '::'", peek_info());
				}
				final_identifier = peek_info();
				advance(); // consume the identifier
			}

			FLASH_LOG(Parser, Debug, "Qualified identifier: final name = '{}'", final_identifier.value());

			// Check if final identifier is followed by template arguments: ns::Template<Args>
			std::optional<TemplateArgumentVector> template_args;
			TemplateAstNodeVector template_arg_nodes;	 // Store the actual expression nodes
			if (peek() == "<"_tok) {
				// Before parsing < as template arguments, check if the identifier is actually a template
				// This prevents misinterpreting patterns like R1<T>::num < R2<T>::num> where < is comparison

				// Build the full qualified name for template lookup
				StringBuilder lookup_name_builder;
				for (const auto& ns : namespaces) {
					lookup_name_builder.append(ns.c_str()).append("::");
				}
				lookup_name_builder.append(final_identifier.value());
				StringHandle qualified_lookup_handle =
					StringTable::getOrInternStringHandle(lookup_name_builder.preview());
				TemplateNameLookupResult qualified_lookup_result =
					gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							qualified_lookup_handle,
							TemplateNameLookupKind::Qualified,
							false));
				TemplateNameLookupResult simple_lookup_result =
					gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							final_identifier.handle(),
							TemplateNameLookupKind::Ordinary,
							false));
				bool is_known_template =
					!qualified_lookup_result.empty() ||
					!simple_lookup_result.empty();
				lookup_name_builder.reset();

				if (is_known_template) {
					FLASH_LOG(Parser, Debug, "Qualified identifier followed by '<', attempting to parse template arguments");
					template_args = parse_explicit_template_arguments(
						!qualified_lookup_result.empty()
							? qualified_lookup_result
							: simple_lookup_result,
						&template_arg_nodes);
					// If parsing failed, it might be a less-than operator, continue normally
				} else if (context == ExpressionContext::TemplateTypeArg) {
					// In template argument context, if the identifier is NOT a known template,
					// treat '<' as a comparison operator (e.g., R1<T>::num < R2<T>::num>)
					FLASH_LOG_FORMAT(Parser, Debug,
									 "In TemplateTypeArg context, qualified identifier '{}' is not a known template - treating '<' as comparison operator",
									 final_identifier.value());
					// Don't parse template arguments - let the binary operator loop handle '<' as comparison
				} else {
					// Not in template argument context and not a known template
					// Try parsing template arguments anyway (might be a forward-declared template)
					FLASH_LOG(Parser, Debug, "Qualified identifier followed by '<', attempting to parse template arguments (unknown template)");
					template_args = parse_explicit_template_arguments(&template_arg_nodes);
					// If parsing failed, it might be a less-than operator, continue normally
				}
			}

			// Create a QualifiedIdentifierNode with namespace handle (stack-local; copied into ExpressionNode before returning)
			NamespaceHandle ns_handle = rebindConcreteQualifiedExpressionOwner(
				namespaces,
				gSymbolTable.resolve_namespace_handle(namespaces));
			QualifiedIdentifierNode qual_id(ns_handle, final_identifier);
			if (!namespaces.empty()) {
				StringHandle owner_handle =
					StringTable::getOrInternStringHandle(namespaces.front().c_str());
				TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind =
					TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
				TypeIndex owner_type_index{};
				TemplateArgInfoVector owner_template_arg_infos;
				bool owner_is_dependent = false;
				std::string_view current_owner_name;
				if (!member_function_context_stack_.empty()) {
					const auto& member_ctx = member_function_context_stack_.back();
					current_owner_name =
						StringTable::getStringView(member_ctx.struct_name);
					owner_type_index = member_ctx.struct_type_index;
				} else if (!struct_parsing_context_stack_.empty()) {
					const auto& struct_ctx = struct_parsing_context_stack_.back();
					current_owner_name = struct_ctx.struct_name;
					auto current_owner_it = getTypesByNameMap().find(
						StringTable::getOrInternStringHandle(current_owner_name));
					if (current_owner_it != getTypesByNameMap().end() &&
						current_owner_it->second != nullptr) {
						owner_type_index =
							current_owner_it->second->registeredTypeIndex();
					}
				}
				if (auto param_kind = currentTemplateParamKind(owner_handle);
					param_kind.has_value() &&
					*param_kind == TemplateParameterKind::Type) {
					owner_is_dependent = true;
				} else {
					const auto& active_template_params = currentTemplateParamNames();
					owner_is_dependent =
						std::find(active_template_params.begin(), active_template_params.end(), owner_handle) !=
						active_template_params.end();
				}
				if (!owner_is_dependent && !current_owner_name.empty()) {
					std::vector<QualifiedTypeMemberAccess> namespace_member_chain;
					namespace_member_chain.reserve(namespaces.size());
					for (const auto& namespace_part : namespaces) {
						QualifiedTypeMemberAccess member_access;
						member_access.member_name =
							StringTable::getOrInternStringHandle(
								namespace_part.c_str());
						namespace_member_chain.push_back(std::move(member_access));
					}
					if (resolveBaseClassMemberTypeChain(
							current_owner_name,
							namespace_member_chain) != nullptr) {
						owner_is_dependent = true;
						owner_handle =
							StringTable::getOrInternStringHandle(current_owner_name);
						owner_kind =
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::
								CurrentInstantiation;
					}
				}
				if (!owner_is_dependent) {
					auto owner_type_it = getTypesByNameMap().find(owner_handle);
					const TypeInfo* owner_type_info =
						owner_type_it != getTypesByNameMap().end()
							? owner_type_it->second
							: nullptr;
					const bool owner_has_dependent_template_args =
						owner_type_info != nullptr &&
						std::any_of(
							owner_type_info->templateArgs().begin(),
							owner_type_info->templateArgs().end(),
							[](const TypeInfo::TemplateArgInfo& arg) {
								return arg.dependent_name.isValid() ||
									arg.dependent_expr().has_value() ||
									typeIndexContainsDependentPlaceholder(arg.type_index);
							});
					if (owner_type_info != nullptr &&
						(owner_type_info->isDependentPlaceholder() ||
						 (owner_type_info->is_incomplete_instantiation_ &&
						  (!owner_type_info->isTemplateInstantiation() ||
						   owner_type_info->templateArgs().empty() ||
						   owner_has_dependent_template_args)))) {
						owner_is_dependent = true;
						owner_kind = owner_type_info->isTemplateInstantiation()
							? TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation
							: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization;
						owner_type_index = owner_type_info->registeredTypeIndex();
						owner_template_arg_infos = owner_type_info->templateArgs();
					}
				}
				if (owner_is_dependent) {
					std::vector<StringHandle> dependent_member_names;
					dependent_member_names.reserve(namespaces.size());
					const size_t first_member_index =
						owner_kind ==
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::
								CurrentInstantiation
							? 0
							: 1;
					for (size_t ns_index = first_member_index;
						ns_index < namespaces.size();
						++ns_index) {
						dependent_member_names.push_back(
							StringTable::getOrInternStringHandle(namespaces[ns_index].c_str()));
					}
					dependent_member_names.push_back(final_identifier.handle());
					qual_id.setDependentQualifiedName(
						makeExpressionDependentQualifiedNameRecord(
							owner_handle,
							owner_type_index,
							owner_kind,
							std::move(owner_template_arg_infos),
							dependent_member_names));
				}
			}

			// Look up the qualified identifier (either the template name or instantiated template)
			if (template_args.has_value()) {
				// Try to instantiate the template with namespace qualification
				// Build the qualified template name for lookup
				std::string_view qualified_template_name = buildQualifiedNameFromHandle(ns_handle, final_identifier.value());

				FLASH_LOG_FORMAT(Parser, Debug, "Looking up template '{}' with {} template arguments", qualified_template_name, template_args->size());

				// First, check if this is a variable template
				TemplateNameLookupResult qualified_lookup_result =
					gTemplateRegistry.lookupTemplateName(
						buildTemplateNameLookupRequest(
							StringTable::getOrInternStringHandle(qualified_template_name),
							TemplateNameLookupKind::Qualified,
							false));
				if (qualified_lookup_result.hasVariableTemplate()) {
					// Instantiate the variable template
					auto instantiated_var = try_instantiate_variable_template(qualified_template_name, *template_args, nullptr);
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
							inst_name = qualified_template_name;	 // Fallback
						}

						FLASH_LOG(Templates, Debug, "Successfully instantiated qualified variable template: ", qualified_template_name);

						// Return identifier reference to the instantiated variable
						Token inst_token(Token::Type::Identifier, inst_name,
										 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
						result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
						return ParseResult::success(*result);
					}
				}

				AliasTemplateMaterializationResult materialized_owner =
					materializePrimaryTemplateOwnerForConstructorLookup(
						qualified_template_name,
						final_identifier.value(),
						*template_args);
				if (!materialized_owner.instantiated_name.empty()) {
					std::string_view instantiated_name = materialized_owner.instantiated_name;
					const TypeInfo* instantiated_type_info = materialized_owner.resolved_type_info;

					// Look up the instantiated template
					identifierType = gSymbolTable.lookup(instantiated_name);

					// Check for :: after template arguments (Template<T>::member)
					if (peek() == "::"_tok) {
						Token instantiated_token(
							Token::Type::Identifier,
							instantiated_name,
							final_identifier.line(),
							final_identifier.column(),
							final_identifier.file_index());
						auto qualified_result = parse_qualified_identifier_after_template(instantiated_token, nullptr);
						if (!qualified_result.is_error() && qualified_result.node().has_value()) {
							const auto& qualified_node2 = asQualifiedIdentifier(*qualified_result.node());
							auto member_call_result = try_parse_member_template_function_call(
								instantiated_name,
								qualified_node2.name(),
								qualified_node2.identifier_token(),
								std::nullopt,
								{});
							if (member_call_result.has_value()) {
								if (member_call_result->is_error()) {
									return *member_call_result;
								}
								return ParseResult::success(*member_call_result->node());
							}
							if (auto member_var_result =
									try_parse_instantiated_owner_member_variable_template(
										instantiated_name,
										qualified_node2.name(),
										qualified_node2.identifier_token(),
										std::nullopt);
								member_var_result.has_value()) {
								return *member_var_result;
							}
							return ParseResult::success(*qualified_result.node());
						}
					}

					// Check if this is a brace initialization: ns::Template<Args>{}
					if (peek() == "{"_tok) {
						advance(); // consume '{'

						ChunkedVector<ASTNode> args;
						while (!peek().is_eof() && peek() != "}"_tok) {
							auto argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
							if (argResult.is_error()) {
								return argResult;
							}
							if (auto node = argResult.node()) {
								args.push_back(*node);
							}

							if (peek() == ","_tok) {
								advance(); // consume ','
							} else if (peek() != "}"_tok) {
								return ParseResult::error("Expected ',' or '}' in brace initializer", current_token_);
							}
						}

						if (!consume("}"_tok)) {
							return ParseResult::error("Expected '}' after brace initializer", current_token_);
						}

						// Look up the instantiated type
						if (instantiated_type_info != nullptr) {
							// Create TypeSpecifierNode for the instantiated class
							const TypeInfo& type_info = *instantiated_type_info;
							TypeIndex type_index = type_info.type_index_;
							SizeInBits type_size{};
							if (type_info.getStructInfo()) {
								type_size = type_info.getStructInfo()->sizeInBits();
							}
							auto type_spec_node = emplace_node<TypeSpecifierNode>(type_index.withCategory(type_info.category()), type_size, final_identifier, CVQualifier::None, ReferenceQualifier::None);

							// Create ConstructorCallNode
							result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), final_identifier));
							return ParseResult::success(*result);
						} else {
							return ParseResult::error("Failed to look up instantiated template type", final_identifier);
						}
					}

					// Return identifier reference to the instantiated template
					Token inst_token(Token::Type::Identifier, instantiated_name,
									 final_identifier.line(), final_identifier.column(), final_identifier.file_index());
					result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
					return ParseResult::success(*result);
				}

				// If class/variable template instantiation failed, try function template instantiation
				// This handles cases like: ns::func<int, int>()
				if (!identifierType.has_value()) {
					FLASH_LOG_FORMAT(Templates, Trace, "Trying function template instantiation for '{}' with {} args",
									 qualified_template_name, template_args->size());
					auto func_template_inst = try_instantiate_template_explicit(qualified_template_name, *template_args);
					if (const FunctionDeclarationNode* func_decl =
							get_function_decl_node(func_template_inst);
						func_decl != nullptr) {
						identifierType = ASTNode(func_decl);
						FLASH_LOG(Templates, Debug, "Successfully instantiated function template with explicit arguments");
					}
				}
			} else {
				// No template arguments, lookup as regular qualified identifier
				identifierType = gSymbolTable.lookup_qualified(qual_id.qualifiedIdentifier());
			}

			FLASH_LOG(Parser, Debug, "Qualified lookup result: {}", identifierType.has_value() ? "found" : "not found");

			// Check if this is a function call (even if not found - might be a template)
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
				std::vector<TypeSpecifierNode> arg_types =
					apply_lvalue_reference_deduction(args, args_result.arg_types);
				const bool has_deferred_qualified_call_args =
					argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
					argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after function call arguments", current_token_);
				}

				// If not found and we're not in extern "C", try template instantiation
				if (!identifierType.has_value() && current_linkage_ != Linkage::C) {
					// Build qualified template name
					std::string_view qualified_name = buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name());

					// If explicit template arguments were provided, use them for instantiation
					if (template_args.has_value() && !template_args->empty()) {
						FLASH_LOG_FORMAT(Templates, Trace, "Instantiating function template '{}' with {} explicit template arguments",
										 qualified_name, template_args->size());
						std::optional<ASTNode> template_inst = try_instantiate_template_explicit(qualified_name, *template_args, arg_types);
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(template_inst);
							func_decl != nullptr) {
							identifierType = ASTNode(func_decl);
							FLASH_LOG(Templates, Debug, "Successfully instantiated function template with explicit arguments");
						}
					} else {
						// Try to instantiate the qualified template function using argument deduction
						if (!arg_types.empty()) {
							std::optional<ASTNode> template_inst = try_instantiate_template(qualified_name, arg_types);
							if (const FunctionDeclarationNode* func_decl =
									get_function_decl_node(template_inst);
								func_decl != nullptr) {
								identifierType = ASTNode(func_decl);
							} else {
							}
						} else {
						}
					}
				}

				// Get the DeclarationNode
				if (identifierType.has_value() && identifierType->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
					if (!func_decl.is_materialized()) {
						std::string_view qualified_scope = gNamespaceRegistry.getQualifiedName(qual_id.namespace_handle());
						StringHandle class_name_handle = StringTable::getOrInternStringHandle(qualified_scope);
						auto scope_type_it = getTypesByNameMap().find(class_name_handle);
						if (scope_type_it != getTypesByNameMap().end() && scope_type_it->second->isTemplateInstantiation()) {
							LazyMemberKey member_key = LazyMemberKey::exact(
								class_name_handle,
								func_decl);
							if (isHardUseLikeInstantiationMode() &&
								LazyMemberInstantiationRegistry::getInstance().needsInstantiation(member_key)) {
								auto instantiated_func = instantiateLazyMemberIfNeeded(member_key);
								if (!instantiated_func.has_value() || !instantiated_func->is<FunctionDeclarationNode>()) {
									return ParseResult::error(
										"Failed to materialize lazy member function '" + std::string(final_identifier.value()) + "'",
										final_identifier);
								}
								identifierType = *instantiated_func;
							}
						}
					}
				}

				const DeclarationNode* decl_ptr = identifierType.has_value() ? getDeclarationNode(*identifierType) : nullptr;
				if (!decl_ptr) {
					return ParseResult::error("Invalid function declaration (qualified id path)", final_identifier);
				}

				// Create function call node with the qualified identifier
				auto function_call_node = emplace_node<ExpressionNode>(
					makeCallExprFromNode(*identifierType, std::move(args), final_identifier));
				if (const TypeInfo::DependentQualifiedNameRecord* dependent_record =
						qual_id.dependentQualifiedName();
					dependent_record != nullptr) {
					setCallDependentQualifiedLookupRecord(
						function_call_node.as<ExpressionNode>(),
						*dependent_record);
				}

				// If explicit template arguments were provided, store them in the call expression
				// This is needed for deferred template-dependent expressions (e.g., decltype(base_trait<T>()))
				if (template_args.has_value() && !template_args->empty()) {
					if (template_arg_nodes.empty()) {
						template_arg_nodes = materializeTemplateArgumentNodes(*template_args, final_identifier);
					} else {
						syncTemplateArgumentNodeMetadata(template_arg_nodes, *template_args);
					}
					if (!template_arg_nodes.empty()) {
						setCallTemplateArguments(function_call_node.as<ExpressionNode>(), std::move(template_arg_nodes));
					}
				}

				// If the function has a pre-computed mangled name, set it on the call expression
				if (identifierType->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
					FLASH_LOG(Parser, Debug, "Namespace-qualified function has mangled name: {}, name: {}", func_decl.has_mangled_name(), func_decl.mangled_name());
					attachResolvedOrdinaryDirectCallMetadata(
						function_call_node.as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						final_identifier,
						arg_types,
						has_deferred_qualified_call_args,
						func_decl,
						true,
						false,
						buildQualifiedNameFromHandle(qual_id.namespace_handle(), qual_id.name()));
					if (func_decl.has_mangled_name()) {
						FLASH_LOG(Parser, Debug, "Set mangled name on namespace-qualified call expression: {}", func_decl.mangled_name());
					}
				}

				result = function_call_node;
				return ParseResult::success(*result);
			} else if (identifierType.has_value()) {
				if (template_args.has_value() && !template_args->empty() && identifierType->is<FunctionDeclarationNode>()) {
					if (const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType)) {
						result = emplace_node<ExpressionNode>(IdentifierNode(decl_ptr->identifier_token()));
						return ParseResult::success(*result);
					}
				}
				// Just a qualified identifier reference (e.g., Namespace::globalValue)
				attachQualifiedIdentifierTemplateArguments(
					qual_id,
					template_args,
					template_arg_nodes);
				result = emplace_node<ExpressionNode>(qual_id);
				return ParseResult::success(*result);
			}
			// If identifierType is still not found, fall through to error handling below
		}

		// If identifier not found in symbol table, check if it's a class/struct type name
		// This handles constructor calls like Widget(42)
		if (!identifierType.has_value()) {
			auto type_it = getTypesByNameMap().find(identifier_token.handle());
			if (type_it != getTypesByNameMap().end() && peek() == "("_tok) {
				// This is a constructor call - handle it directly here
				advance();  // consume '('

				// Parse constructor arguments with pack expansion support
				ChunkedVector<ASTNode> args;
				while (!current_token_.kind().is_eof() &&
					   (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")")) {
					auto argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (argResult.is_error()) {
						return argResult;
					}
					if (auto node = argResult.node()) {
						// Check for pack expansion: arg...
						if (current_token_.value() == "...") {
							Token ellipsis_token = current_token_;
							advance();  // consume '...'
							// Mirror append_function_call_argument: use identifier-pack path for
							// simple packs (correctly handles zero-size packs), expression-pack
							// path for complex expressions.
							bool added = false;
							if (node->is<ExpressionNode>()) {
								if (const auto* id = std::get_if<IdentifierNode>(&node->as<ExpressionNode>())) {
									std::string_view pack_name = id->name();
									if (auto pack_sz = get_pack_size(pack_name); pack_sz.has_value()) {
										StringBuilder sb;
										for (size_t i = 0; i < *pack_sz; ++i) {
											std::string_view elem = sb.append(pack_name).append("_").append(i).commit();
											Token t(Token::Type::Identifier, elem, 0, 0, 0);
											args.push_back(emplace_node<ExpressionNode>(createBoundIdentifier(t)));
										}
									} else {
										args.push_back(*node);
									}
									added = true;
								}
							}
							if (!added) {
								TemplateAstNodeVector expanded_args =
									expandPackExpressionArgument(*node);
								if (!expanded_args.empty()) {
									for (ASTNode expanded_arg : expanded_args) {
										args.push_back(std::move(expanded_arg));
									}
								} else {
									args.push_back(emplace_node<ExpressionNode>(
										PackExpansionExprNode(*node, ellipsis_token)));
								}
							}
						} else {
							args.push_back(*node);
						}
					}

					if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == ",") {
						advance();  // consume ','
					} else if (current_token_.kind().is_eof() || current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")") {
						return ParseResult::error("Expected ',' or ')' in constructor arguments", current_token_);
					}
				}

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after constructor arguments", current_token_);
				}

				// Create TypeSpecifierNode for the target type
				const TypeInfo& type_info = *type_it->second;
				TypeIndex type_index = type_info.type_index_;
				SizeInBits type_size = type_info.sizeInBits();
				if (type_info.getStructInfo()) {
					type_size = type_info.getStructInfo()->sizeInBits();
				}
				auto type_spec_node = emplace_node<TypeSpecifierNode>(type_index.withCategory(type_info.category()), type_size, identifier_token, CVQualifier::None, ReferenceQualifier::None);

				// Create ConstructorCallNode
				result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), identifier_token));
				return ParseResult::success(*result);
			}
		}

		// If the identifier is a template parameter reference, check for constructor calls
		// This handles both T(42) and T{} patterns for dependent type construction
		if (identifierType.has_value() && identifierType->is<TemplateParameterReferenceNode>()) {
			const auto& tparam_ref = identifierType->as<TemplateParameterReferenceNode>();

			// Check for brace initialization: T{} or T{args}
			if (peek() == "{"_tok) {
				advance(); // consume '{'

				// Parse brace initializer arguments
				ChunkedVector<ASTNode> args;
				while (current_token_.value() != "}") {
					auto argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (argResult.is_error()) {
						return argResult;
					}
					if (auto node = argResult.node()) {
						args.push_back(*node);
					}

					if (current_token_.value() == ",") {
						advance(); // consume ','
					} else if (current_token_.kind().is_eof() || current_token_.value() != "}") {
						return ParseResult::error("Expected ',' or '}' in brace initializer", current_token_);
					}
				}

				if (!consume("}"_tok)) {
					return ParseResult::error("Expected '}' after brace initializer", current_token_);
				}

				// Create TypeSpecifierNode for the template parameter (dependent type)
				auto type_spec_node = emplace_node<TypeSpecifierNode>(TypeCategory::UserDefined, TypeQualifier::None, 0, identifier_token, CVQualifier::None);

				// Create ConstructorCallNode for brace initialization
				result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), identifier_token));
				return ParseResult::success(*result);
			}

			// Wrap it in an ExpressionNode, but continue checking for '(' constructor calls below
			result = emplace_node<ExpressionNode>(tparam_ref);
			// Don't return - let it fall through to check for '(' below
		}

		// Special case: if the identifier is not found but is followed by '...',
		// it might be a pack parameter that was expanded (e.g., "args" -> "args_0", "args_1", etc.)
		// Allow it to proceed so pack expansion can handle it
		bool is_pack_expansion = false;
		if (!identifierType.has_value() && peek() == "..."_tok) {
			is_pack_expansion = true;
		}

		// Check if this is a template function call.
		// If ordinary lookup found a namespace template but the current class has
		// a static member with the same name, the member belongs to the class
		// scope searched before the enclosing namespace.  Do not apply this to
		// non-static members: a block-scope using-declaration such as
		// `using std::swap` must not be replaced by an unrelated instance member.
		if (identifierType && identifierType->is<TemplateFunctionDeclarationNode>() &&
			peek() == "("_tok) {
			auto check_class_static_members = [&](const StructDeclarationNode* struct_node) -> bool {
				if (!struct_node) {
					return false;
				}
				for (const auto& member_func : struct_node->member_functions()) {
					if (member_func.function_declaration.is<FunctionDeclarationNode>()) {
						const auto& func_decl = member_func.function_declaration.as<FunctionDeclarationNode>();
						if (func_decl.is_static() &&
							func_decl.decl_node().identifier_token().value() == identifier_token.value()) {
							identifierType = member_func.function_declaration;
							gSymbolTable.insert(identifier_token.value(), member_func.function_declaration);
							found_member_function_in_context = false;
							FLASH_LOG_FORMAT(Parser, Debug, "Resolved '{}' as static member function of current class (overrides namespace template)", identifier_token.value());
							return true;
						}
					}
				}
				return false;
			};

			if (!struct_parsing_context_stack_.empty()) {
				check_class_static_members(struct_parsing_context_stack_.back().struct_node);
			}
			if (identifierType->is<TemplateFunctionDeclarationNode>() && !member_function_context_stack_.empty()) {
				check_class_static_members(member_function_context_stack_.back().struct_node);
			}
		}
		if (identifierType && identifierType->is<TemplateFunctionDeclarationNode>() &&
			consume("("_tok)) {

			// Parse arguments to deduce template parameters
			if (peek().is_eof())
				return error(DiagnosticId::UnexpectedEndOfFile, identifier_token, "Unexpected end of file");

			ChunkedVector<ASTNode> args;
			std::vector<TypeSpecifierNode> arg_types;

			while (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")") {
				ParseResult argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (argResult.is_error()) {
					return argResult;
				}

				if (auto node = argResult.node()) {
					args.push_back(*node);

					// Try to deduce the type of this argument
					if (node->is<ExpressionNode>()) {
						const auto& expr = node->as<ExpressionNode>();
						std::optional<TypeSpecifierNode> arg_type_node_opt;
						TypeCategory arg_type = TypeCategory::Int;  // Default assumption
						bool is_lvalue = false;	// Track if this is an lvalue for perfect forwarding

						std::visit([&](const auto& inner) {
							using T = std::decay_t<decltype(inner)>;
							if constexpr (std::is_same_v<T, BoolLiteralNode>) {
								arg_type = TypeCategory::Bool;
								// Boolean literals are rvalues
							} else if constexpr (std::is_same_v<T, NumericLiteralNode>) {
								arg_type = inner.type();
								// Literals are rvalues
							} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
								arg_type = TypeCategory::Char;  // const char*
								// String literals are lvalues (but typically decay to pointers)
							} else if constexpr (std::is_same_v<T, IdentifierNode>) {
								// Look up the identifier's type
								auto id_type = lookup_symbol(StringTable::getOrInternStringHandle(inner.name()));
								if (id_type.has_value()) {
									if (const FunctionDeclarationNode* func_decl = FlashCpp::ParserFunctionTypeHelpers::findFunctionDeclarationForSymbol(*id_type)) {
										arg_type_node_opt = FlashCpp::ParserFunctionTypeHelpers::buildFunctionPointerTypeFromFunctionDeclaration(*func_decl);
								} else if (const DeclarationNode* decl = get_decl_from_symbol(*id_type)) {
									{
										// Preserve the full TypeSpecifierNode to retain type_index for structs
										const auto& type_spec = decl->type_specifier_node();
										arg_type_node_opt = type_spec;
										applyDeclarationArrayBoundsToTypeSpec(*decl, *arg_type_node_opt, *this);
										arg_type = type_spec.type();
										// Named variables are lvalues
										is_lvalue = true;
									}
								}
								}
							}
						},
								   expr);

						if (!arg_type_node_opt.has_value()) {
							if (auto expr_type = get_expression_type(*node)) {
								arg_type_node_opt = *expr_type;
								arg_type = expr_type->type();
							}
						}

						TypeSpecifierNode arg_type_node = arg_type_node_opt.value_or(
							TypeSpecifierNode(arg_type, TypeQualifier::None, get_type_size_bits(arg_type), Token(), CVQualifier::None));
						if (is_lvalue) {
							// Mark as lvalue reference for perfect forwarding template deduction
							arg_type_node.set_reference_qualifier(ReferenceQualifier::LValueReference);
						}
						arg_types.push_back(arg_type_node);
					}
				}

				// Check for pack expansion (...) after the argument in variadic template function calls
				if (peek() == "..."_tok && !args.empty()) {
					// Check if the last argument is an identifier matching a known pack parameter name
					const PackParamInfo* matching_pack = nullptr;
					if (!pack_param_info_.empty()) {
						ASTNode& last_arg = args[args.size() - 1];
						if (last_arg.is<ExpressionNode>()) {
							const auto& expr = last_arg.as<ExpressionNode>();
							if (std::holds_alternative<IdentifierNode>(expr)) {
								const auto& id = std::get<IdentifierNode>(expr);
								for (const auto& pack_info : pack_param_info_) {
									if (id.name() == pack_info.original_name) {
										matching_pack = &pack_info;
										break;
									}
								}
							}
						}
					}

					if (matching_pack) {
						advance(); // consume '...'

						size_t pre_pack_size = args.size();
						bool first_element = true;
						for (size_t pi = 0; pi < matching_pack->pack_size; ++pi) {
							StringBuilder param_name_builder;
							param_name_builder.append(matching_pack->original_name);
							param_name_builder.append('_');
							param_name_builder.append(pi);
							std::string_view expanded_name = param_name_builder.commit();

							auto sym = lookup_symbol(StringTable::getOrInternStringHandle(expanded_name));
							if (sym.has_value()) {
								Token id_token(Token::Type::Identifier, expanded_name, 0, 0, 0);
								auto id_node = emplace_node<ExpressionNode>(createBoundIdentifier(id_token));

								if (first_element && pre_pack_size > 0) {
									// Overwrite the last element (the unexpanded pack name)
									args[pre_pack_size - 1] = id_node;
									if (!arg_types.empty()) {
										if (const DeclarationNode* decl = get_decl_from_symbol(*sym)) {
											{
												arg_types.back() = decl->type_specifier_node();
												applyIdentifierArgumentArrayBounds(args[args.size() - 1], arg_types.back());
												arg_types.back().set_reference_qualifier(ReferenceQualifier::LValueReference);
											}
										}
									}
									first_element = false;
								} else {
									args.push_back(id_node);
									if (const DeclarationNode* decl = get_decl_from_symbol(*sym)) {
										{
											TypeSpecifierNode arg_type_node_pack = decl->type_specifier_node();
											applyIdentifierArgumentArrayBounds(id_node, arg_type_node_pack);
											arg_type_node_pack.set_reference_qualifier(ReferenceQualifier::LValueReference);
											arg_types.push_back(arg_type_node_pack);
										}
									}
								}
							}
						}
						if (matching_pack->pack_size == 0) {
							args.pop_back();
							if (arg_types.size() > args.size()) {
								arg_types.pop_back();
							}
						}
					} else {
						const ASTNode& pack_pattern = args[args.size() - 1];
						const bool expands_known_empty_pack =
							expressionReferencesKnownEmptyFunctionParameterPack(
								pack_pattern);
						if (expands_known_empty_pack) {
							advance(); // consume '...'
							args.pop_back();
							if (arg_types.size() > args.size()) {
								arg_types.pop_back();
							}
						} else {
							// Complex pack expansion: the argument is a complex expression
							// containing a pack parameter (e.g., identity(args)..., static_cast<Args>(args)...)
							// Wrap the expression in a PackExpansionExprNode for expansion during template substitution
							advance(); // consume '...'
							Token ellipsis_token(Token::Type::Punctuator, "..."sv, 0, 0, 0);
							ASTNode& last_arg_ref = args[args.size() - 1];
							auto pack_expansion = emplace_node<ExpressionNode>(
								PackExpansionExprNode(last_arg_ref, ellipsis_token));
							last_arg_ref = pack_expansion;
						}
					}
				}

				if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == ",") {
					advance(); // Consume comma
				} else if (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")") {
					return ParseResult::error("Expected ',' or ')' after function argument", current_token_);
				}

				if (peek().is_eof())
					return error(DiagnosticId::UnexpectedEndOfFile, Token(), "Unexpected end of file");
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after function call arguments", current_token_);
			}

			const bool has_dependent_call_args =
				argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
				argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());

			// Try to instantiate the template function (skip in extern "C" contexts - C has no templates).
			// Dependent calls are resolved at the point of instantiation; attempting overload
			// resolution here can emit false diagnostics for overloads that are not viable yet.
			const size_t diagnostics_before_instantiation = context_.diagnostics().count(DiagnosticSeverity::Error);
			std::optional<ASTNode> template_func_inst;
			if (current_linkage_ != Linkage::C && !has_dependent_call_args) {
				template_func_inst = try_instantiate_template(identifier_token.value(), arg_types);
			}

			const FunctionDeclarationNode* template_func_decl =
				template_func_inst.has_value()
					? get_function_decl_node(*template_func_inst)
					: nullptr;
			if (template_func_decl != nullptr) {
				// A non-template overload is preferred over an equally good function
				// template specialization ([over.match.best]). Compare parameter type
				// identity directly so the preference does not build extra conversions.
				const FunctionDeclarationNode* selected_func_decl = template_func_decl;
				const std::string_view template_parameter_identity =
					NameMangling::msvcFunctionParameterListIdentity(*template_func_decl);
				std::vector<ASTNode> ordinary_overloads = gSymbolTable.lookup_all(identifier_token.value());
				filterPhase1OrdinaryFunctionOverloads(ordinary_overloads);
				for (const ASTNode& overload : ordinary_overloads) {
					if (overload.is<TemplateFunctionDeclarationNode>()) {
						continue;
					}
					const FunctionDeclarationNode* ordinary = get_function_decl_node(overload);
					if (ordinary == nullptr || ordinary == template_func_decl || !ordinary->has_mangled_name() ||
						template_parameter_identity.empty() || ordinary->is_variadic() != template_func_decl->is_variadic() ||
						ordinary->parameter_nodes().size() != template_func_decl->parameter_nodes().size() ||
						args.size() < countMinRequiredArgs(*ordinary) ||
						(!ordinary->is_variadic() && args.size() > ordinary->parameter_nodes().size()) ||
						functionHasUnresolvedPlaceholderSignature(*ordinary)) {
						continue;
					}
					if (NameMangling::msvcFunctionParameterListIdentity(*ordinary) == template_parameter_identity) {
						selected_func_decl = ordinary;
						break;
					}
				}
				auto function_call_node = emplace_node<ExpressionNode>(
					makeResolvedCallExpr(*selected_func_decl, std::move(args), identifier_token));
				attachResolvedOrdinaryDirectCallMetadata(
					function_call_node.as<ExpressionNode>(),
					current_template_definition_lookup_context_,
					identifier_token,
					arg_types,
					false,
					*selected_func_decl,
					true,
					true);

				result = function_call_node;
				return ParseResult::success(*result);
			} else {
				if (has_dependent_call_args) {
					FLASH_LOG(Templates, Trace, "Creating dependent call expression for implicit call to '", identifier_token.value(), "'");
					auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, get_type_size_bits(TypeCategory::Auto), identifier_token, CVQualifier::None);
					auto placeholder_decl = emplace_node<DeclarationNode>(type_node, identifier_token);
					result = emplace_node<ExpressionNode>(
						makeDirectCallExpr(placeholder_decl.as<DeclarationNode>(), std::move(args), identifier_token));
					maybeAttachDependentUnqualifiedLookupRecord(
						result->as<ExpressionNode>(),
						identifier_token,
						has_dependent_call_args,
						current_template_definition_lookup_context_,
						true,
						nullptr);
					return ParseResult::success(*result);
				}

				auto all_overloads = gSymbolTable.lookup_all(identifier_token.value());
				filterPhase1OrdinaryFunctionOverloads(all_overloads);
				all_overloads.erase(
					std::remove_if(
						all_overloads.begin(),
						all_overloads.end(),
						[](const ASTNode& overload) {
							return overload.is<TemplateFunctionDeclarationNode>();
						}),
					all_overloads.end());
				auto resolution = resolveParserOverloadWithArgumentNodes(
					*this,
					all_overloads,
					arg_types,
					args);
				if (resolution.has_match && !resolution.is_ambiguous) {
					if (const FunctionDeclarationNode* function_decl =
							get_function_decl_node(*resolution.selected_overload);
						function_decl != nullptr &&
						!tryMaterializeSelectedFreeFunctionTemplateAddresses(
							*this,
							*function_decl,
							args)) {
						const std::string message =
							"Failed to materialize selected function-template address";
						context_.diagnostics().report(
							DiagnosticId::NoViableFunctionCall,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(identifier_token),
							message,
							{});
						return ParseResult::error(message, identifier_token);
					}
					result = emplace_node<ExpressionNode>(
						makeCallExprFromNode(*resolution.selected_overload, std::move(args), identifier_token));
					if (resolution.selected_overload->is<FunctionDeclarationNode>()) {
						const auto& func_decl = resolution.selected_overload->as<FunctionDeclarationNode>();
						attachResolvedOrdinaryDirectCallMetadata(
							result->as<ExpressionNode>(),
							current_template_definition_lookup_context_,
							identifier_token,
							arg_types,
							has_dependent_call_args,
							func_decl,
							true,
							true);
					}
					maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
						result->as<ExpressionNode>(),
						identifier_token,
						has_dependent_call_args,
						current_template_definition_lookup_context_,
						true,
						*resolution.selected_overload);
					return ParseResult::success(*result);
				}
				// Template instantiation failure is an expected substitution failure in
				// SFINAE contexts (e.g. decltype(...) inside a default template arg).
				// Let the caller reject the overload without emitting a hard parser error.
				if (!isHardUseLikeInstantiationMode()) {
					FLASH_LOG_FORMAT(Templates, Trace, "SFINAE: template instantiation failed for call to '{}'", identifier_token.value());
					return ParseResult::error("Failed to instantiate template function", identifier_token);
				}
				// Hard use: the name denotes a function template but no specialization is
				// viable, so report the missing-candidate owner rather than a bare string.
				FLASH_LOG(Parser, Error, "Template instantiation failed");
				if (context_.diagnostics().count(DiagnosticSeverity::Error) != diagnostics_before_instantiation) {
					// Instantiation already reported the specific failing construct; adding a
					// second missing-candidate error here would only duplicate it.
					return ParseResult::error("Failed to instantiate template function", identifier_token);
				}
				const std::string no_viable_message = std::string(StringBuilder().append("No matching function for call to '")
					.append(identifier_token.value()).append("'").commit());
				context_.diagnostics().report(
					DiagnosticId::NoViableFunctionCall,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(identifier_token),
					no_viable_message,
					{});
				return ParseResult::error(no_viable_message, identifier_token);
			}
		}

		if (!identifierType) {
			// Check if this is a template function before treating it as missing
			if (current_token_.value() == "(" &&
				gTemplateRegistry.lookupTemplate(identifier_token.value()).has_value()) {
				// Don't set identifierType - fall through to the function call handling below
				// which will trigger template instantiation
			}
			// If we're inside a member function, check if this is a member variable
			else if (!member_function_context_stack_.empty()) {
				const auto& member_func_ctx = member_function_context_stack_.back();
				const StructDeclarationNode* struct_node = member_func_ctx.struct_node;
				// A static member function has no implicit object, so an unqualified
				// non-static data member cannot be transformed into `this->member`.
				const bool implicit_this_must_be_rejected = current_function_ != nullptr && current_function_->is_static();
				const bool consider_implicit_members = member_func_ctx.has_implicit_this || implicit_this_must_be_rejected;
				auto rejectImplicitThisInStaticFunction = [&]() {
					return error(
						DiagnosticId::NonStaticMemberUseInStaticFunction,
						identifier_token,
						std::string("Invalid use of non-static data member '") +
							std::string(identifier_token.value()) + "' in static member function");
				};

				// Check if this identifier matches any data member in the struct (including inherited members)
				// First try AST node members (for regular structs), then fall back to TypeInfo (for template instantiations)
				bool found_in_ast = false;
				if (consider_implicit_members && struct_node && !struct_node->members().empty()) {
					// First check direct members
					for (const auto& member_decl : struct_node->members()) {
						const ASTNode& member_node = member_decl.declaration;
						if (member_node.is<DeclarationNode>()) {
							const DeclarationNode& decl = member_node.as<DeclarationNode>();
							if (decl.identifier_token().value() == identifier_token.value()) {
								if (implicit_this_must_be_rejected) {
									return rejectImplicitThisInStaticFunction();
								}
								// This is a member variable! Transform it into this->member
								// Create a "this" token with the correct value
								Token this_token(Token::Type::Keyword, "this"sv,
												 identifier_token.line(), identifier_token.column(),
												 identifier_token.file_index());
								auto this_ident = emplace_node<ExpressionNode>(IdentifierNode(this_token));

								// Create member access node: this->member
								result = emplace_node<ExpressionNode>(
									MemberAccessNode(this_ident, identifier_token, true));

								// Don't return - let it fall through to postfix operator parsing
								found_in_ast = true;
								goto found_member_variable;
							}
						}
					}

					// Also check base class members
					for (const auto& base : struct_node->base_classes()) {
						// Look up the base class type
						auto base_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(base.name));
						if (base_type_it != getTypesByNameMap().end()) {
							const TypeInfo* base_type_info = base_type_it->second;
							TypeIndex base_type_index = base_type_info->type_index_;

							// Check if the identifier is a member of the base class (recursively)
							auto member_result = FlashCpp::gLazyMemberResolver.resolve(base_type_index, identifier_token.handle());
							if (member_result) {
								if (implicit_this_must_be_rejected) {
									return rejectImplicitThisInStaticFunction();
								}
								// This is an inherited member variable! Transform it into this->member
								Token this_token(Token::Type::Keyword, "this"sv,
												 identifier_token.line(), identifier_token.column(),
												 identifier_token.file_index());
								auto this_ident = emplace_node<ExpressionNode>(IdentifierNode(this_token));

								// Create member access node: this->member
								result = emplace_node<ExpressionNode>(
									MemberAccessNode(this_ident, identifier_token, true));

								// Don't return - let it fall through to postfix operator parsing
								found_in_ast = true;
								goto found_member_variable;
							}
						}
					}
				}

				// If not found in AST, try TypeInfo (or local_struct_info for static member initializers)
				// This handles template class instantiations and static member initializers
				if (consider_implicit_members && !found_in_ast) {
					// First try local_struct_info (for static member initializers where TypeInfo::struct_info_ isn't populated yet)
					const StructTypeInfo* struct_info = member_func_ctx.local_struct_info;

					// Fall back to TypeInfo lookup if no local_struct_info
					if (!struct_info) {
						if (const TypeInfo* struct_type_info = tryGetTypeInfo(member_func_ctx.struct_type_index))
							struct_info = struct_type_info->getStructInfo();
					}

					if (struct_info) {
						// FIRST check static members (these don't use this->)
						// Use findStaticMemberRecursive to also search base classes

						// Trigger lazy static member instantiation if needed
						StringHandle member_name_handle = identifier_token.handle();
						instantiateLazyStaticMember(struct_info->name, member_name_handle);

						auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(member_name_handle);
						if (static_member) {
							// Found static member - create an identifier with StaticMember binding.
							// Static members are accessed directly, not via this->
							IdentifierNode bound_ident = createBoundIdentifier(identifier_token);
							bound_ident.set_binding(IdentifierBinding::StaticMember);
							{
								StringBuilder sb;
								sb.append(owner_struct->getName());
								sb.append("::"sv);
								sb.append(identifier_token.value());
								bound_ident.set_resolved_name(StringTable::getOrInternStringHandle(sb.commit()));
							}
							result = emplace_node<ExpressionNode>(bound_ident);
							// Set identifierType to prevent "Missing identifier" error
							identifierType = emplace_node<DeclarationNode>(
								emplace_node<TypeSpecifierNode>(
									static_member->type_index.withCategory(static_member->memberType()),
									static_cast<unsigned char>(static_member->size * 8),
									identifier_token,
									CVQualifier::None, ReferenceQualifier::None),
								identifier_token);
							goto found_member_variable;
						}

						// Check instance members (these use this->)
						for (const auto& member : struct_info->members) {
							if (member.getName() == identifier_token.handle()) {
								if (implicit_this_must_be_rejected) {
									return rejectImplicitThisInStaticFunction();
								}
								// This is a member variable! Transform it into this->member
								Token this_token(Token::Type::Keyword, "this"sv,
												 identifier_token.line(), identifier_token.column(),
												 identifier_token.file_index());
								auto this_ident = emplace_node<ExpressionNode>(IdentifierNode(this_token));

								// Create member access node: this->member
								result = emplace_node<ExpressionNode>(
									MemberAccessNode(this_ident, identifier_token, true));

								// Don't return - let it fall through to postfix operator parsing
								goto found_member_variable;
							}
						}

						// Also check base class members
						auto member_result = FlashCpp::gLazyMemberResolver.resolve(member_func_ctx.struct_type_index, identifier_token.handle());
						if (member_result) {
							if (implicit_this_must_be_rejected) {
								return rejectImplicitThisInStaticFunction();
							}
							// This is an inherited member variable! Transform it into this->member
							Token this_token(Token::Type::Keyword, "this"sv,
											 identifier_token.line(), identifier_token.column(),
											 identifier_token.file_index());
							auto this_ident = emplace_node<ExpressionNode>(IdentifierNode(this_token));

							// Create member access node: this->member
							result = emplace_node<ExpressionNode>(
								MemberAccessNode(this_ident, identifier_token, true));

							// Don't return - let it fall through to postfix operator parsing
							goto found_member_variable;
						}
					}
				}
			}

			// Check if this is a member function call (identifier not found but matches a member function)
			// This handles the complete-class context where member functions declared later can be called
			// We need to track if we found a member function so we can create a CallExprNode with implicit 'this'
			if (!member_function_context_stack_.empty() && peek() == "("_tok) {
				FLASH_LOG_FORMAT(Parser, Debug, "Checking member function context for '{}', stack size: {}",
								 identifier_token.value(), member_function_context_stack_.size());
				const auto& mf_ctx = member_function_context_stack_.back();
				const StructDeclarationNode* struct_node = mf_ctx.struct_node;
				if (struct_node) {
					FLASH_LOG_FORMAT(Parser, Debug, "Struct node available, member_functions count: {}",
									 struct_node->member_functions().size());
					// Helper lambda to search for member function in a struct and its base classes
					// Returns true if found and sets identifierType
					bool found = false;

					// First, check the current struct's member functions.
					// Register ALL matching overloads so overload resolution has the full
					// candidate set (fixes e.g. libstdc++ tuple's two _M_tail overloads).
					for (const auto& member_func : struct_node->member_functions()) {
						if (member_func.function_declaration.is<FunctionDeclarationNode>()) {
							const auto& func_decl = member_func.function_declaration.as<FunctionDeclarationNode>();
							FLASH_LOG_FORMAT(Parser, Debug, "Comparing '{}' with member function '{}'",
											 identifier_token.value(), func_decl.decl_node().identifier_token().value());
							if (func_decl.decl_node().identifier_token().value() == identifier_token.value()) {
								// Found matching member function - add it to symbol table and set identifierType
								FLASH_LOG_FORMAT(Parser, Debug, "FOUND member function '{}' in context!", identifier_token.value());
								gSymbolTable.insert(identifier_token.value(), member_func.function_declaration);
								identifierType = member_func.function_declaration;
								found = true;
								// 'this' is needed only if at least one matching overload is non-static.
								if (!func_decl.is_static()) {
									found_member_function_in_context = true;
								}
								resolved_member_function_from_context = true;
							}
						}
					}
					FLASH_LOG_FORMAT(Parser, Debug, "After search: found={}, found_member_function_in_context={}",
									 found, found_member_function_in_context);

					// If not found in current struct, search in base classes
					if (!found) {
						// Get the struct's base classes and search recursively
						TypeIndex struct_type_index = mf_ctx.struct_type_index;
						if (const TypeInfo* type_info = tryGetTypeInfo(struct_type_index)) {
							const StructTypeInfo* struct_info = type_info->getStructInfo();
							if (struct_info) {
								// Collect base classes to search (breadth-first to handle multiple inheritance)
								std::vector<TypeIndex> base_classes_to_search;
								for (const auto& base : struct_info->base_classes) {
									base_classes_to_search.push_back(base.type_index);
								}

								// Search through base classes
								for (size_t i = 0; i < base_classes_to_search.size() && !found; ++i) {
									TypeIndex base_idx = base_classes_to_search[i];
									const TypeInfo* base_type_info = tryGetTypeInfo(base_idx);
									if (!base_type_info)
										continue;

									const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
									if (!base_struct_info)
										continue;

									// Check member functions in this base class.
									// Register ALL matching overloads (not just the first) so overload
									// resolution sees the full candidate set.
									for (const auto& member_func : base_struct_info->member_functions) {
										if (member_func.getName() == identifier_token.handle()) {
									// Found matching member function in base class
											if (member_func.function_decl.is<FunctionDeclarationNode>()) {
												const auto& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
												gSymbolTable.insert(identifier_token.value(), member_func.function_decl);
												identifierType = member_func.function_decl;
												found = true;
												if (!func_decl.is_static()) {
													found_member_function_in_context = true;
												}
												resolved_member_function_from_context = true;
											}
										}
									}

									// Add this base's base classes to search list (for multi-level inheritance)
									for (const auto& nested_base : base_struct_info->base_classes) {
										// Avoid duplicates (relevant for diamond inheritance)
										bool already_in_list = false;
										for (TypeIndex existing : base_classes_to_search) {
											if (existing == nested_base.type_index) {
												already_in_list = true;
												break;
											}
										}
										if (!already_in_list) {
											base_classes_to_search.push_back(nested_base.type_index);
										}
									}
								}
							}
						}
					}
				}
			}

			// Check if the identifier is a lambda variable
			// Lambda variables should not be treated as function calls here,
			// but should fall through to postfix operator parsing which will handle operator() calls
			bool is_lambda_variable = false;
			if (identifierType.has_value()) {
				// Check if this is a variable declaration with a lambda type
				if (identifierType->is<VariableDeclarationNode>()) {
					const auto& var_decl = identifierType->as<VariableDeclarationNode>();
					const DeclarationNode& decl = var_decl.declaration();
					const ASTNode& type_node = decl.type_node();
					if (type_node.is<TypeSpecifierNode>()) {
						const auto& type_spec = type_node.as<TypeSpecifierNode>();
						// Check if it's a struct type (lambdas are represented as structs)
						if (type_spec.category() == TypeCategory::Struct) {
							// Get the type index to look up the type name
							TypeIndex type_idx = type_spec.type_index();
							FLASH_LOG_FORMAT(Parser, Debug, "Checking if '{}' is lambda variable: type_idx={}, getTypeInfoCount()={}",
											 identifier_token.value(), type_idx, getTypeInfoCount());
							if (const TypeInfo* type_info = tryGetTypeInfo(type_idx)) {
								if (type_info->getStructInfo()) {
									// Check if the struct name starts with "__lambda_"
									std::string_view type_name = StringTable::getStringView(type_info->getStructInfo()->name);
									FLASH_LOG_FORMAT(Parser, Debug, "Type name for '{}': '{}', starts_with __lambda_: {}",
													 identifier_token.value(), type_name, type_name.starts_with("__lambda_"));
									if (type_name.starts_with("__lambda_")) {
										is_lambda_variable = true;
									}
								}
							}
						}
					}
				}
			}

			FLASH_LOG_FORMAT(Parser, Debug, "is_lambda_variable for \'{}\': {}", identifier_token.value(), is_lambda_variable);

			// Unified resolution pipeline: ordinary lookup + ADL + overload resolution + template fallback.
			// Used by both the early path (foo(args)) and the late path (foo<T>(args)).
			auto reportNoViableFunctionCall = [&](const Token& token) -> ParseResult {
				const std::string message = std::string(StringBuilder()
					.append("No matching function for call to '")
					.append(token.value())
					.append("'")
					.commit());
				context_.diagnostics().report(
					DiagnosticId::NoViableFunctionCall,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(token),
					message,
					{});
				return ParseResult::error(message, token);
			};
			auto unified_resolve_function_call = [&](ChunkedVector<ASTNode>& args_ref) -> ParseResult {
				auto appendMissingDefaultArguments = [&](const FunctionDeclarationNode& func_decl) -> std::optional<ParseResult> {
					const auto& params = func_decl.parameter_nodes();
					if (args_ref.size() >= params.size()) {
						return std::nullopt;
					}
					for (size_t i = args_ref.size(); i < params.size(); ++i) {
						if (params[i].is<DeclarationNode>() && params[i].as<DeclarationNode>().has_default_value()) {
							ASTNode def_val = params[i].as<DeclarationNode>().default_value();
							if (def_val.is<InitializerListNode>()) {
								const auto& param_type_node = params[i].as<DeclarationNode>().type_specifier_node();
								if (is_struct_type(param_type_node.category())) {
									auto type_copy = emplace_node<TypeSpecifierNode>(param_type_node);
									const InitializerListNode& init_list = def_val.as<InitializerListNode>();
									ChunkedVector<ASTNode> ctor_args;
									for (const auto& init : init_list.initializers()) {
										ctor_args.push_back(init);
									}
									args_ref.push_back(emplace_node<ExpressionNode>(
										ConstructorCallNode(type_copy, std::move(ctor_args), identifier_token)));
									continue;
								}
								const InitializerListNode& il = def_val.as<InitializerListNode>();
								if (il.size() == 1 && il.initializers()[0].is<ExpressionNode>()) {
									args_ref.push_back(il.initializers()[0]);
									continue;
								}
								if (il.size() == 0) {
									Token zero_tok(Token::Type::Literal, "0"sv,
												   identifier_token.line(), identifier_token.column(), identifier_token.file_index());
									args_ref.push_back(emplace_node<ExpressionNode>(
										NumericLiteralNode(zero_tok, 0ULL, TypeCategory::Int, TypeQualifier::None, 32)));
									continue;
								}
								return ParseResult::error(
									"Cannot use multi-element braced-init-list as default argument for non-aggregate parameter '" + std::string(params[i].as<DeclarationNode>().identifier_token().value()) + "\'",
									identifier_token);
							}
							args_ref.push_back(def_val);
						} else {
							const std::string message = std::string(StringBuilder()
								.append("No matching function for call to '")
								.append(identifier_token.value())
								.append("'")
								.commit());
							context_.diagnostics().report(
								DiagnosticId::NoViableFunctionCall,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								message,
								{});
							return ParseResult::error(message, identifier_token);
						}
					}
					return std::nullopt;
				};

				auto all_overloads = gSymbolTable.lookup_all(identifier_token.value());
				filterPhase1OrdinaryFunctionOverloads(all_overloads);

				std::vector<TypeSpecifierNode> arg_types;
				bool all_arg_types_known = true;
				for (const auto& arg : args_ref) {
					auto arg_type = get_expression_type(arg);
					if (!arg_type.has_value() ||
						arg_type->category() == TypeCategory::Invalid) {
						all_arg_types_known = false;
						break;
					}
					TypeSpecifierNode arg_type_node = *arg_type;
					applyIdentifierArgumentArrayBounds(arg, arg_type_node);
					adjust_argument_type_for_overload_resolution(arg, arg_type_node);
					arg_types.push_back(arg_type_node);
				}

				const bool has_deferred_template_call_args =
					argsHaveDeferredTemplateDependency(args_ref, currentTemplateParamNames()) ||
					argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());
				const bool has_block_scope_function_lookup_hit =
					gSymbolTable.get_scope_type_of_symbol(identifier_token.value()) == ScopeType::Block;
				auto is_adl_blocking = [](const ASTNode& n) -> bool {
					return (n.is<VariableDeclarationNode>() || n.is<StructDeclarationNode>() ||
							n.is<EnumDeclarationNode>());
				};
				auto is_adl_blocking_with_block_scope_function =
					[has_block_scope_function_lookup_hit, &is_adl_blocking](const ASTNode& n) -> bool {
					if (is_adl_blocking(n)) {
						return true;
					}
					return has_block_scope_function_lookup_hit && n.is<FunctionDeclarationNode>();
				};
				const bool argumentDependentLookupIncluded =
					!std::any_of(
						all_overloads.begin(),
						all_overloads.end(),
						is_adl_blocking_with_block_scope_function);
				auto make_dependent_call_result = [&]() -> ParseResult {
					FLASH_LOG(Templates, Trace, "Creating dependent call expression for implicit call to '", identifier_token.value(), "'");
					auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, get_type_size_bits(TypeCategory::Auto), identifier_token, CVQualifier::None);
					auto placeholder_decl = emplace_node<DeclarationNode>(type_node, identifier_token);
					result = emplace_node<ExpressionNode>(
						makeDirectCallExpr(placeholder_decl.as<DeclarationNode>(), std::move(args_ref), identifier_token));
					if (std::optional<DependentUnqualifiedCallLookupRecord> record =
							makeDependentUnqualifiedCallLookupRecord(
								current_template_definition_lookup_context_,
								identifier_token,
								argumentDependentLookupIncluded,
								nullptr);
						record.has_value()) {
						setCallDependentUnqualifiedLookupRecord(
							result->as<ExpressionNode>(),
							*record);
					}
					return ParseResult::success(*result);
				};
				if (((current_template_definition_lookup_context_ != nullptr &&
					  current_template_definition_lookup_context_->is_valid()) ||
					 parsing_template_depth_ > 0 ||
					 hasActiveTemplateParameters()) &&
					all_overloads.size() > 1 &&
					(!all_arg_types_known || has_deferred_template_call_args)) {
					// Keep the complete ordinary lookup set until substitution makes
					// the argument types concrete. Binding identifierType here would
					// freeze a definition-time guess and prevent point-of-instantiation
					// overload resolution from considering its siblings.
					return make_dependent_call_result();
				}

				if (!all_arg_types_known) {
					if (!identifierType.has_value()) {
						return ParseResult::error("Invalid function declaration", identifier_token);
					}
					const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType);
					if (!decl_ptr) {
						return ParseResult::error("Invalid function declaration", identifier_token);
					}
					result = emplace_node<ExpressionNode>(
						makeDeferredOrdinaryDirectCallExpr(
							*identifierType,
							std::move(args_ref),
							identifier_token));
					if (identifierType->is<FunctionDeclarationNode>()) {
						const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
						attachDeferredOrdinaryDirectCallHints(
							result->as<ExpressionNode>(),
							func_decl,
							std::nullopt);
					}
					if (has_deferred_template_call_args) {
						std::optional<DependentUnqualifiedCallLookupRecord> record =
							makeDependentUnqualifiedCallLookupRecordFromResolvedDecl(
								current_template_definition_lookup_context_,
								identifier_token,
								argumentDependentLookupIncluded,
								*identifierType);
						if (record.has_value()) {
							setCallDependentUnqualifiedLookupRecord(result->as<ExpressionNode>(), *record);
						}
					} else if (std::optional<FunctionCallDefinitionLookupRecord> record =
								   tryBuildDeferredFunctionCallDefinitionLookupRecord(
									   current_template_definition_lookup_context_,
									   identifier_token,
									   true,
									   argumentDependentLookupIncluded);
							   record.has_value()) {
						setCallDefinitionLookupRecord(
							result->as<ExpressionNode>(),
							*record);
					}
					return ParseResult::success(*result);
				}

				// ADL per C++20 [basic.lookup.argdep]: suppressed only by blocking non-function decls
				// (variables, structs, enums). Plain DeclarationNode stubs do NOT block ADL.
				// argumentDependentLookupIncluded already captured the same check above on the same set.
				bool argumentDependentLookupIncludedRuntime = false;
				if (!arg_types.empty()) {
					if (argumentDependentLookupIncluded) {
						argumentDependentLookupIncludedRuntime = true;
						auto adl_candidates = gSymbolTable.lookup_adl(identifier_token.value(), arg_types);
						all_overloads.insert(all_overloads.end(), adl_candidates.begin(), adl_candidates.end());
					}
				}

				auto make_call_result = [&](const ASTNode& resolved_decl) -> ParseResult {
					std::optional<ASTNode> materialized_resolved_decl;
					const ASTNode* call_target = &resolved_decl;
					if (resolved_decl.is<TemplateFunctionDeclarationNode>()) {
						if (current_linkage_ != Linkage::C) {
							materialized_resolved_decl =
								try_instantiate_template(
									identifier_token.value(),
									arg_types);
							if (!materialized_resolved_decl.has_value()) {
								materialized_resolved_decl =
									tryInstantiateAdlTemplateCandidates(
										identifier_token.handle(),
										true,
										arg_types,
										all_overloads);
							}
						}
						if (!materialized_resolved_decl.has_value()) {
							return reportNoViableFunctionCall(identifier_token);
						}
						call_target = &*materialized_resolved_decl;
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(*call_target);
							func_decl != nullptr) {
							if (auto err = appendMissingDefaultArguments(*func_decl);
								err.has_value()) {
								return *err;
							}
						}
					}

					const DeclarationNode* decl_ptr = getDeclarationNode(*call_target);
					if (!decl_ptr) {
						return ParseResult::error("Invalid function declaration", identifier_token);
					}
					if (const FunctionDeclarationNode* function_decl =
							get_function_decl_node(*call_target);
						function_decl != nullptr &&
						!tryMaterializeSelectedFreeFunctionTemplateAddresses(
							*this,
							*function_decl,
							args_ref)) {
						const std::string message =
							"Failed to materialize selected function-template address";
						context_.diagnostics().report(
							DiagnosticId::NoViableFunctionCall,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(identifier_token),
							message,
							{});
						return ParseResult::error(message, identifier_token);
					}
					result = emplace_node<ExpressionNode>(makeCallExprFromNode(*call_target, std::move(args_ref), identifier_token));
					if (const FunctionDeclarationNode* func_decl =
							get_function_decl_node(*call_target);
						func_decl != nullptr) {
						attachResolvedOrdinaryDirectCallMetadata(
							result->as<ExpressionNode>(),
							current_template_definition_lookup_context_,
							identifier_token,
							arg_types,
							has_deferred_template_call_args,
							*func_decl,
							true,
							argumentDependentLookupIncludedRuntime);
					}
					maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
						result->as<ExpressionNode>(),
						identifier_token,
						has_deferred_template_call_args,
						current_template_definition_lookup_context_,
						argumentDependentLookupIncluded,
						*call_target);
					return ParseResult::success(*result);
				};

				if (all_overloads.empty()) {
					std::optional<ASTNode> instantiated_func;
					if (current_linkage_ != Linkage::C) {
						if (!has_deferred_template_call_args) {
							instantiated_func = try_instantiate_template(identifier_token.value(), arg_types);
						}
						if (!instantiated_func.has_value()) {
							instantiated_func = tryInstantiateAdlTemplateCandidates(
								identifier_token.handle(),
								true,
								arg_types,
								all_overloads);
						}
					}
					if (instantiated_func.has_value()) {
						const FunctionDeclarationNode* func_check = get_function_decl_node(*instantiated_func);
						if (func_check && func_check->is_deleted()) {
							if (has_deferred_template_call_args) {
								return make_dependent_call_result();
							}
							const std::string message = "Call to deleted function '" + std::string(identifier_token.value()) + "'";
							context_.diagnostics().report(
								DiagnosticId::DeletedFunctionCall,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								message,
								{});
							return ParseResult::error(message, identifier_token);
						}
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(*instantiated_func);
							func_decl != nullptr) {
							if (auto err = appendMissingDefaultArguments(*func_decl); err.has_value()) {
								return *err;
							}
						}
						return make_call_result(*instantiated_func);
					}
					if (gSymbolTable.is_adl_only_function_name(identifier_token.value())) {
						const std::string message = std::string(StringBuilder()
							.append("'")
							.append(identifier_token.value())
							.append("' is a hidden friend and is only accessible via argument-dependent lookup when an argument of the associated class type is provided")
							.commit());
						context_.diagnostics().report(
							DiagnosticId::HiddenFriendCallWithoutAssociatedArgument,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(identifier_token),
							message,
							{});
						return ParseResult::error(message, identifier_token);
					}
					if (!isHardUseLikeInstantiationMode()) {
						result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
						return ParseResult::success(*result);
					}
					if (has_deferred_template_call_args) {
						return make_dependent_call_result();
					}
					return reportNoViableFunctionCall(identifier_token);
				}

				FLASH_LOG(Parser, Debug, "Function call to '", identifier_token.value(), "': found ", all_overloads.size(), " overload(s), ", arg_types.size(), " argument(s)");

				// If all candidates are plain DeclarationNode stubs (forward decls), skip overload
				// resolution and use identifierType directly — the stub is the best we have and
				// resolve_overload cannot match against it.
				bool all_stubs = std::all_of(all_overloads.begin(), all_overloads.end(),
											 [](const ASTNode& n) {
												 return n.is<DeclarationNode>() && !n.is<FunctionDeclarationNode>() &&
														!n.is<VariableDeclarationNode>() && !n.is<TemplateFunctionDeclarationNode>();
											 });
				if (all_stubs && identifierType.has_value()) {
					// Before falling back to stub, check if this is a hidden friend with no
					// ADL-providing arguments — that should be a compile error.
					if (gSymbolTable.is_adl_only_function_name(identifier_token.value())) {
						const std::string message = std::string(StringBuilder()
							.append("'")
							.append(identifier_token.value())
							.append("' is a hidden friend and is only accessible via argument-dependent lookup when an argument of the associated class type is provided")
							.commit());
						context_.diagnostics().report(
							DiagnosticId::HiddenFriendCallWithoutAssociatedArgument,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(identifier_token),
							message,
							{});
						return ParseResult::error(message, identifier_token);
					}
					return make_call_result(*identifierType);
				}
				auto resolution = resolveParserOverloadWithArgumentNodes(
					*this,
					all_overloads,
					arg_types,
					args_ref);
				FLASH_LOG(Parser, Debug, "Overload resolution result: has_match=", resolution.has_match, ", is_ambiguous=", resolution.is_ambiguous);

				if (resolution.is_ambiguous) {
					const std::string message = std::string(StringBuilder()
						.append("Ambiguous call to overloaded function '")
						.append(identifier_token.value())
						.append("'")
						.commit());
					context_.diagnostics().report(
						DiagnosticId::AmbiguousFunctionCall,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(identifier_token),
						message,
						{});
					return ParseResult::error(message, identifier_token);
				}
				if (!resolution.has_match) {
					if (auto synthetic_builtin = try_synthesize_atomic_builtin_overload(identifier_token.value(), arg_types, identifier_token); synthetic_builtin.has_value()) {
						return make_call_result(*synthetic_builtin);
					}
					std::optional<ASTNode> instantiated_func;
					if (current_linkage_ != Linkage::C) {
						if (!has_deferred_template_call_args) {
							instantiated_func = try_instantiate_template(identifier_token.value(), arg_types);
						}
						if (!instantiated_func.has_value()) {
							instantiated_func = tryInstantiateAdlTemplateCandidates(
								identifier_token.handle(),
								true,
								arg_types,
								all_overloads);
						}
					}
					if (instantiated_func.has_value()) {
						const FunctionDeclarationNode* func_check = get_function_decl_node(*instantiated_func);
						if (func_check && func_check->is_deleted()) {
							if (has_deferred_template_call_args) {
								return make_dependent_call_result();
							}
							const std::string message = "Call to deleted function '" + std::string(identifier_token.value()) + "'";
							context_.diagnostics().report(
								DiagnosticId::DeletedFunctionCall,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								message,
								{});
							return ParseResult::error(message, identifier_token);
						}
						if (const FunctionDeclarationNode* func_decl =
								get_function_decl_node(*instantiated_func);
							func_decl != nullptr) {
							if (auto err = appendMissingDefaultArguments(*func_decl); err.has_value()) {
								return *err;
							}
						}
						return make_call_result(*instantiated_func);
					}
					if (gSymbolTable.is_adl_only_function_name(identifier_token.value())) {
						return ParseResult::error(
							"no matching function for call to '" + std::string(identifier_token.value()) + "\'",
							identifier_token);
					}
					if (!isHardUseLikeInstantiationMode()) {
						result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
						return ParseResult::success(*result);
					}
					if (has_deferred_template_call_args) {
						return make_dependent_call_result();
					}
					return reportNoViableFunctionCall(identifier_token);
				}

				if (resolution.selected_overload->is<FunctionDeclarationNode>()) {
					const auto& func_decl = resolution.selected_overload->as<FunctionDeclarationNode>();
					if (auto err = appendMissingDefaultArguments(func_decl); err.has_value()) {
						return *err;
					}
				}
				return make_call_result(*resolution.selected_overload);
			};

			// Check if this is a function call or constructor call (forward reference)
			// Identifier already consumed at line 1621
			// Skip this check for lambda variables - they should be handled by postfix operator parsing
			if (!is_lambda_variable && consume("("_tok)) {
				// First, check if this is a type name (constructor call)
				if (auto resolved_ctor_type = tryResolveConstructibleClassAlias(identifier_token)) {
					// This is a constructor call: TypeName(args)
					// Parse constructor arguments
					ChunkedVector<ASTNode> args;
					while (!current_token_.kind().is_eof() &&
						   (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")")) {
						ParseResult argResult = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
						if (argResult.is_error()) {
							return argResult;
						}
						if (auto node = argResult.node()) {
							args.push_back(*node);
						}

						if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == ",") {
							advance(); // Consume comma
						} else if (current_token_.type() != Token::Type::Punctuator || current_token_.value() != ")") {
							return ParseResult::error("Expected ',' or ')' after constructor argument", current_token_);
						}
					}

					if (!consume(")"_tok)) {
						FLASH_LOG(Parser, Error, "Failed to consume ')' after constructor arguments, current token: ",
								  current_token_.value());
						return ParseResult::error("Expected ')' after constructor arguments", current_token_);
					}

					// Create TypeSpecifierNode for the constructor call
					auto type_spec_node = emplace_node<TypeSpecifierNode>(
						resolved_ctor_type->first, resolved_ctor_type->second, identifier_token, CVQualifier::None, ReferenceQualifier::None);

					result = emplace_node<ExpressionNode>(
						ConstructorCallNode(type_spec_node, std::move(args), identifier_token));
					return ParseResult::success(*result);
				}

				// Not a constructor - check if this is a template function that needs instantiation
				// Skip template lookup if we already found this as a member function in the class context
				// to avoid namespace-scope template functions shadowing class member function overloads
				std::optional<ASTNode> template_func_inst;
				auto make_dependent_decltype_call = [&](ChunkedVector<ASTNode>&& call_args) -> ParseResult {
					FLASH_LOG(Templates, Trace, "Creating dependent call expression for decltype call to '", identifier_token.value(), "'");
					auto type_node = emplace_node<TypeSpecifierNode>(
						TypeCategory::Auto,
						TypeQualifier::None,
						get_type_size_bits(TypeCategory::Auto),
						identifier_token,
						CVQualifier::None);
					auto placeholder_decl = emplace_node<DeclarationNode>(type_node, identifier_token);
					result = emplace_node<ExpressionNode>(
						makeDirectCallExpr(placeholder_decl.as<DeclarationNode>(), std::move(call_args), identifier_token));
					maybeAttachDependentUnqualifiedLookupRecord(
						result->as<ExpressionNode>(),
						identifier_token,
						true,
						current_template_definition_lookup_context_,
						true,
						nullptr);
					return ParseResult::success(*result);
				};
				auto create_unresolved_call_decl_if_deferred = [&]() {
					const bool should_defer_unresolved_call =
						parsing_template_depth_ > 0 ||
						hasActiveTemplateParameters() ||
						!struct_parsing_context_stack_.empty() ||
						!isHardUseLikeInstantiationMode() ||
						context == ExpressionContext::TemplateTypeArg ||
						context == ExpressionContext::RequiresClause ||
						context == ExpressionContext::ConceptDefinition;
					if (!should_defer_unresolved_call) {
						return;
					}

					auto unresolved_type = emplace_node<TypeSpecifierNode>(
						TypeIndex{}.withCategory(TypeCategory::Auto),
						0,
						identifier_token,
						CVQualifier::None,
						ReferenceQualifier::None);
					auto unresolved_decl = emplace_node<DeclarationNode>(unresolved_type, identifier_token);
					(void)gSymbolTable.insert(identifier_token.value(), unresolved_decl);
					identifierType = unresolved_decl;
				};
				if (!found_member_function_in_context && gTemplateRegistry.lookupTemplate(identifier_token.value()).has_value()) {
					// Parse arguments to deduce template parameters
					if (peek().is_eof())
						return error(DiagnosticId::UnexpectedEndOfFile, identifier_token, "Unexpected end of file");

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
					std::vector<TypeSpecifierNode> arg_types =
						apply_lvalue_reference_deduction(args, args_result.arg_types);

					if (!consume(")"_tok)) {
						return ParseResult::error("Expected ')' after function call arguments", current_token_);
					}

					const bool has_dependent_call_args =
						argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
						argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());

					// Try to instantiate the template function (skip in extern "C" contexts - C has no templates)
					if (current_linkage_ != Linkage::C && !has_dependent_call_args) {
						template_func_inst = try_instantiate_template(identifier_token.value(), arg_types);
					}

					if (has_dependent_call_args) {
						if (context == ExpressionContext::Decltype) {
							return make_dependent_decltype_call(std::move(args));
						}
						create_unresolved_call_decl_if_deferred();
					}

					const FunctionDeclarationNode* template_func_decl =
						template_func_inst.has_value()
							? get_function_decl_node(*template_func_inst)
							: nullptr;
					if (template_func_decl != nullptr) {
						auto function_call_node = emplace_node<ExpressionNode>(
							makeResolvedCallExpr(*template_func_decl, std::move(args), identifier_token));
						attachResolvedOrdinaryDirectCallMetadata(
							function_call_node.as<ExpressionNode>(),
							current_template_definition_lookup_context_,
							identifier_token,
							arg_types,
							false,
							*template_func_decl,
							true,
							true);
						result = function_call_node;
						return ParseResult::success(*result);
					} else {
						FLASH_LOG(Parser, Error, "Template instantiation failed or didn't return FunctionDeclarationNode");

						if (!found_member_function_in_context && !identifierType.has_value() &&
							!lookupTypeInCurrentContext(identifier_token.handle())) {
							if (context == ExpressionContext::Decltype) {
								if (has_dependent_call_args) {
									return make_dependent_decltype_call(std::move(args));
								}
							} else {
								create_unresolved_call_decl_if_deferred();
							}
						}

						return unified_resolve_function_call(args);
					}
				}

				// Not a template function, or instantiation failed
				// Create a forward declaration for the function (only if we haven't already found it)
				// Skip if we already found this as a member function in the class context
				// Skip if the identifier is a known type name — `TypeName(expr)` is a functional
				// cast, not a function call, so we must not pollute the global scope with a
				// bogus forward declaration that would confuse Phase 1 two-phase lookup.
				if (!found_member_function_in_context && !identifierType.has_value() &&
					!lookupTypeInCurrentContext(identifier_token.handle())) {
				}

				if (peek().is_eof())
					return error(DiagnosticId::UnexpectedEndOfFile, identifier_token, "Unexpected end of file");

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
				std::vector<TypeSpecifierNode> arg_types =
					apply_lvalue_reference_deduction(args, args_result.arg_types);

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after function call arguments", current_token_);
				}

				if (!found_member_function_in_context && !identifierType.has_value() &&
					!lookupTypeInCurrentContext(identifier_token.handle())) {
					if (context == ExpressionContext::Decltype) {
						const bool has_dependent_call_args =
							argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
							argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());
						if (has_dependent_call_args) {
							return make_dependent_decltype_call(std::move(args));
						}
					} else {
						create_unresolved_call_decl_if_deferred();
					}
				}

				// Unified resolution: collect candidates, augment with ADL, resolve overload.
				// The member-function-in-context path is preserved separately.
				if (found_member_function_in_context && identifierType.has_value() && identifierType->is<FunctionDeclarationNode>()) {
					// Create implicit 'this' expression
					Token this_token(Token::Type::Keyword, "this"sv, identifier_token.line(), identifier_token.column(), identifier_token.file_index());
					auto this_node = emplace_node<ExpressionNode>(IdentifierNode(this_token));

					const FunctionDeclarationNode* resolved_func =
						tryResolveConcreteMemberFunction(this_node, identifier_token.value());
					const FunctionDeclarationNode& func_decl =
						resolved_func != nullptr
							? *resolved_func
							: identifierType->as<FunctionDeclarationNode>();

					// Create unified member call with implicit 'this'
					result = emplace_node<ExpressionNode>(
						makeResolvedMemberCallExpr(this_node, func_decl, std::move(args), identifier_token));
					attachResolvedReceiverDirectCallMetadata(
						result->as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						identifier_token,
						arg_types,
						argsHaveDeferredTemplateDependency(
							std::get<CallExprNode>(result->as<ExpressionNode>()).arguments(),
							currentTemplateParamNames()) ||
							argTypesAreDeferredTemplateDependent(
								arg_types,
								currentTemplateParamNames()),
						func_decl,
						StringTable::getStringView(member_function_context_stack_.back().struct_name));
				} else {
					return unified_resolve_function_call(args);
				}
			} else {
				// Lambda variables should create an identifier node and return immediately
				// so postfix operator parsing can handle the operator() call
				if (is_lambda_variable) {
					result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
					return ParseResult::success(*result);
				}

				// Not a function call - could be a template with `<` or just missing identifier
				// Check if this might be a template: identifier<...>
				// BUT: Don't attempt for regular variables (< could be comparison)
				bool should_try_template = true;	 // Default: try template parsing
				if (identifierType) {
					// Check if it's a regular variable
					bool is_regular_var = identifierType->is<VariableDeclarationNode>() ||
										  identifierType->is<DeclarationNode>();
					should_try_template = !is_regular_var;  // Don't try for variables
				}
				// If identifierType is null (not found), default to true (might be a template)

				if (should_try_template && peek() == "<"_tok) {
					// Try to parse as template instantiation with member access
					std::optional<TemplateArgumentVector> explicit_template_args;
					std::vector<ASTNode> explicit_template_arg_nodes;
					if (identifierType.has_value() && identifierType->is<TemplateFunctionDeclarationNode>()) {
						explicit_template_args = parse_explicit_template_arguments(
							identifierType->as<TemplateFunctionDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					} else if (auto template_opt = gTemplateRegistry.lookupTemplate(identifier_token.value());
							   template_opt.has_value() && template_opt->is<TemplateClassDeclarationNode>()) {
						explicit_template_args = parse_explicit_template_arguments(
							template_opt->as<TemplateClassDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					} else if (auto alias_template_opt = gTemplateRegistry.lookup_alias_template(identifier_token.value());
							   alias_template_opt.has_value() && alias_template_opt->is<TemplateAliasNode>()) {
						explicit_template_args = parse_explicit_template_arguments(
							alias_template_opt->as<TemplateAliasNode>().template_parameters(),
							&explicit_template_arg_nodes);
					} else if (auto variable_template_opt = gTemplateRegistry.lookupVariableTemplate(identifier_token.value());
							   variable_template_opt.has_value() &&
							   variable_template_opt->is<TemplateVariableDeclarationNode>()) {
						explicit_template_args = parse_explicit_template_arguments(
							variable_template_opt->as<TemplateVariableDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					} else if (auto concept_opt = gConceptRegistry.lookupConcept(identifier_token.value());
							   concept_opt.has_value() &&
							   concept_opt->is<ConceptDeclarationNode>()) {
						explicit_template_args = parse_explicit_template_arguments(
							concept_opt->as<ConceptDeclarationNode>().template_params(),
							&explicit_template_arg_nodes);
					} else {
						explicit_template_args = parse_explicit_template_arguments();
					}

					if (explicit_template_args.has_value()) {
						// Store parsed template args in member variable for cross-function access
						// ONLY if the next token is '(' (function call) or '::' (qualified name that might lead to function call)
						// For other cases (brace init, etc.), the args will be consumed locally
						if (!peek().is_eof() && (peek() == "("_tok || peek() == "::"_tok)) {
							pending_explicit_template_args_ = explicit_template_args;
						}

						// Successfully parsed template arguments
						// Now check for :: to handle Template<T>::member syntax
						if (peek() == "::"_tok) {
							std::string_view template_name = identifier_token.value();

							// Check if the template name itself is a template-template parameter.
							// If so, the entire expression W<int>::id is dependent and must be deferred.
							bool is_template_template_param = isTemplateTemplateParameter(identifier_token.handle());
							if (is_template_template_param) {
								FLASH_LOG_FORMAT(Parser, Debug,
									"Identified '{}' as a template-template parameter - deferring resolution",
									template_name);
							}

							// If the template name is a template-template parameter, create a dependent
							// qualified identifier that captures the full expression W<int>::id.
							// This allows proper substitution during template instantiation.
							if (is_template_template_param) {
								pending_explicit_template_args_.reset();

								// Build a placeholder name for the TTP instantiation (e.g., "W$0" for W<int>)
								StringHandle ttp_name_view = buildTTPPlaceholderName(template_name, *explicit_template_args);

								// Create the qualified identifier node and return it
								return buildTTPQualifiedIdentifier(ttp_name_view);
							}

							const bool materialized_owner_names_current_instantiation =
								tryResolveCurrentInstantiationTemplateOwner(
									template_name,
									*explicit_template_args).has_value();
							AliasTemplateMaterializationResult materialized_owner =
								materializePrimaryTemplateOwnerForLookup(
									template_name,
									{},
									*explicit_template_args);
							std::string_view instantiated_name = materialized_owner.instantiated_name;
							// Template parameter defaults also need the deferred qualified-member path
							// when the owner template-id is dependent.
							const bool any_dependent =
								explicitTemplateArgsRequireDeferredInstantiation(
									*explicit_template_args);
							if (instantiated_name.empty()) {
								// If materialization still failed, apply the original dependent args
								// skip and defer strategy for genuinely un-instantiable expressions.
								// In a template body, the template arguments may be dependent on
								// enclosing template parameters (e.g., __tuple_compare<_Tp, _Up, __i + 1, __size>::__eq(...)).
								// If any argument is dependent, skip the ::member(args) tail and treat
								// the whole expression as a dependent call that will be resolved during instantiation.
								if (any_dependent) {
									pending_explicit_template_args_.reset();
									QualifiedIdentifier dependent_owner_template =
										QualifiedIdentifier::fromQualifiedName(
											template_name,
											gSymbolTable.get_current_namespace_handle());
									std::string_view qualified_template_name =
										dependent_owner_template.hasNamespace()
										? StringBuilder()
											.append(gNamespaceRegistry.getQualifiedName(dependent_owner_template.namespace_handle))
											.append("::"sv)
											.append(dependent_owner_template.identifier_handle)
											.commit()
										: StringTable::getStringView(dependent_owner_template.identifier_handle);
									std::string_view dependent_owner_name =
										get_instantiated_class_name(qualified_template_name, *explicit_template_args);
									StringHandle dependent_owner_handle =
										StringTable::getOrInternStringHandle(dependent_owner_name);
									if (getTypesByNameMap().find(dependent_owner_handle) == getTypesByNameMap().end()) {
										TypeInfo& placeholder_type = add_empty_type_entry();
										placeholder_type.fallback_size_bits_ = 0;
										placeholder_type.name_ = dependent_owner_handle;
										placeholder_type.is_incomplete_instantiation_ = true;
										placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
										placeholder_type.setTemplateInstantiationInfo(
											QualifiedIdentifier::fromQualifiedName(
												qualified_template_name,
												NamespaceRegistry::GLOBAL_NAMESPACE),
											toTemplateArgInfoList(*explicit_template_args),
											publishedPrimaryId(findClassTemplatePatternBySpelling(qualified_template_name)));
										getTypesByNameMap()[dependent_owner_handle] = &placeholder_type;
									}

									NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
										NamespaceRegistry::GLOBAL_NAMESPACE,
										dependent_owner_handle);
									Token final_identifier{};
									std::vector<ExpressionDependentMemberSegmentInfo> dependent_member_segments;
									bool has_deferred_member_call = false;
									Token deferred_member_call_token{};
									ChunkedVector<ASTNode> deferred_member_call_args;
									std::vector<ASTNode> deferred_member_call_template_arg_nodes;
									std::vector<ASTNode> terminal_member_template_arg_nodes;
									while (peek() == "::"_tok) {
										advance(); // consume ::
										const bool has_template_keyword = peek() == "template"_tok;
										if (peek() == "template"_tok) {
											advance(); // consume 'template' keyword
										}
										if (!peek().is_identifier()) {
											return ParseResult::error("Expected identifier after '::'", peek_info());
										}
										final_identifier = peek_info();
										ExpressionDependentMemberSegmentInfo member_segment;
										member_segment.name = final_identifier.handle();
										member_segment.has_template_keyword = has_template_keyword;
										advance(); // consume member name
										std::vector<ASTNode> member_template_arg_nodes;
										if (!has_template_keyword &&
											looksLikeDependentMemberTemplateWithoutKeyword()) {
											const std::string message = "Missing 'template' before dependent qualified member template name";
											context_.diagnostics().report(
												DiagnosticId::MissingTemplateKeyword,
												DiagnosticSeverity::Error,
												lexer_.getSourceLocation(final_identifier),
												message,
												{});
											return ParseResult::error(message, final_identifier);
										}
										if ((has_template_keyword ||
											 materialized_owner_names_current_instantiation) &&
											peek() == "<"_tok) {
											auto member_template_args =
												parse_explicit_template_arguments(
													&member_template_arg_nodes);
											if (!member_template_args.has_value()) {
												return ParseResult::error(
													"Failed to parse dependent member template arguments",
													final_identifier);
											}
											member_segment.template_args =
												toTemplateArgInfoList(
													*member_template_args);
											terminal_member_template_arg_nodes =
												member_template_arg_nodes;
										}
										dependent_member_segments.push_back(
											std::move(member_segment));
										if (peek() == "("_tok) {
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
											if (!consume(")"_tok)) {
												return ParseResult::error(
													"Expected ')' after function call arguments",
													current_token_);
											}
											if (peek() != "::"_tok) {
												has_deferred_member_call = true;
												deferred_member_call_token = final_identifier;
												deferred_member_call_args = std::move(args_result.args);
												if (!member_template_arg_nodes.empty()) {
													deferred_member_call_template_arg_nodes =
														std::move(member_template_arg_nodes);
												}
											}
										}
										if (peek() == "::"_tok) {
											ns_handle = gNamespaceRegistry.getOrCreateNamespace(
												ns_handle,
												final_identifier.handle());
										}
									}
									FLASH_LOG_FORMAT(Parser, Debug,
										"Deferred dependent qualified call: {}< dependent args >::...",
										template_name);
									if (final_identifier.type() != Token::Type::Identifier) {
										return ParseResult::error("Expected dependent qualified member name", identifier_token);
									}
									QualifiedIdentifierNode dependent_qual_id(ns_handle, final_identifier);
									dependent_qual_id.setDependentQualifiedName(
										makeExpressionDependentQualifiedNameRecord(
											dependent_owner_handle,
											materialized_owner_names_current_instantiation
												? TypeIndex{}
												: lookupRecordedDependentOwnerType(dependent_owner_handle),
											materialized_owner_names_current_instantiation
												? TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation
												: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization,
											toTemplateArgInfoList(*explicit_template_args),
											dependent_member_segments));
									if (has_deferred_member_call) {
										std::string_view deferred_qualified_call_name =
											buildDependentQualifiedCallName(
												StringTable::getStringView(dependent_owner_handle),
												dependent_member_segments);
										const std::vector<ASTNode>* deferred_template_overloads =
											lookupDeferredQualifiedMemberTemplateOverloads(
												StringTable::getStringView(
													dependent_owner_handle),
												dependent_member_segments);
										const FunctionDeclarationNode* parser_return_hint_decl =
											(deferred_template_overloads != nullptr &&
											 !deferred_template_overloads->empty())
												? this->trySelectUnambiguousParserReturnTypeHint(
													std::span<const ASTNode>(
														deferred_template_overloads->data(),
														deferred_template_overloads->size()))
												: nullptr;
										result = emplace_node<ExpressionNode>(
											makeDeferredDependentQualifiedCallExpr(
												deferred_qualified_call_name,
												deferred_member_call_token,
												std::move(deferred_member_call_args),
												dependent_qual_id.dependentQualifiedName(),
												std::move(
													deferred_member_call_template_arg_nodes),
												parser_return_hint_decl != nullptr
													? &parser_return_hint_decl
														 ->decl_node()
														 .type_specifier_node()
													: nullptr));
									} else {
										if (!terminal_member_template_arg_nodes.empty()) {
											dependent_qual_id.set_template_arguments(
												std::move(terminal_member_template_arg_nodes));
										}
										result = emplace_node<ExpressionNode>(dependent_qual_id);
									}
									return ParseResult::success(*result);
								}
								pending_explicit_template_args_.reset();
								return ParseResult::error(
									"Failed to materialize template owner for qualified lookup",
									identifier_token);
							}

							// Parse qualified identifier after template, using the instantiated name
							// We need to collect the :: path ourselves since we have the instantiated name
							if (any_dependent && peek() == "::"_tok) {
								SaveHandle deferred_member_chain_start = save_token_position();
								NamespaceHandle deferred_ns_handle = gNamespaceRegistry.getOrCreateNamespace(
									NamespaceRegistry::GLOBAL_NAMESPACE,
									StringTable::getOrInternStringHandle(instantiated_name));
								Token deferred_final_identifier{};
								std::vector<ExpressionDependentMemberSegmentInfo> deferred_member_segments;
								bool has_deferred_member_template_segment = false;
								bool has_deferred_member_call = false;
								Token deferred_member_call_token{};
								ChunkedVector<ASTNode> deferred_member_call_args;
								std::vector<ASTNode> deferred_member_call_template_arg_nodes;
								std::vector<ASTNode> terminal_member_template_arg_nodes;
								bool deferred_member_chain_valid = true;
								while (peek() == "::"_tok) {
									advance(); // consume ::
									const bool has_template_keyword = peek() == "template"_tok;
									if (has_template_keyword) {
										advance(); // consume 'template'
									}
									if (!peek().is_identifier()) {
										deferred_member_chain_valid = false;
										break;
									}
									deferred_final_identifier = peek_info();
									ExpressionDependentMemberSegmentInfo member_segment;
									member_segment.name = deferred_final_identifier.handle();
									member_segment.has_template_keyword = has_template_keyword;
									advance(); // consume member name
									std::vector<ASTNode> member_template_arg_nodes;
									if (!has_template_keyword &&
										looksLikeDependentMemberTemplateWithoutKeyword()) {
										restore_token_position(
											deferred_member_chain_start);
										pending_explicit_template_args_.reset();
										const std::string message = "Missing 'template' before dependent qualified member template name";
										context_.diagnostics().report(
											DiagnosticId::MissingTemplateKeyword,
											DiagnosticSeverity::Error,
											lexer_.getSourceLocation(deferred_final_identifier),
											message,
											{});
										return ParseResult::error(message, deferred_final_identifier);
									}
									if ((has_template_keyword ||
										 materialized_owner_names_current_instantiation) &&
										peek() == "<"_tok) {
										last_failed_template_arg_parse_handle_ = SIZE_MAX;
										auto member_template_args =
											parse_explicit_template_arguments(&member_template_arg_nodes);
										if (!member_template_args.has_value()) {
											deferred_member_chain_valid = false;
											break;
										}
										member_segment.template_args =
											toTemplateArgInfoList(*member_template_args);
										terminal_member_template_arg_nodes =
											member_template_arg_nodes;
										has_deferred_member_template_segment =
											has_deferred_member_template_segment ||
											has_template_keyword ||
											explicitTemplateArgsRequireDeferredInstantiation(
												*member_template_args);
									}
									if (peek() == "("_tok) {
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
										if (!consume(")"_tok)) {
											return ParseResult::error(
												"Expected ')' after function call arguments",
												current_token_);
										}
										if (peek() != "::"_tok) {
											has_deferred_member_call = true;
											deferred_member_call_token = deferred_final_identifier;
											deferred_member_call_args = std::move(args_result.args);
											if (!member_template_arg_nodes.empty()) {
												deferred_member_call_template_arg_nodes =
													std::move(member_template_arg_nodes);
											}
										}
									}
									deferred_member_segments.push_back(std::move(member_segment));
									if (peek() == "::"_tok) {
										deferred_ns_handle = gNamespaceRegistry.getOrCreateNamespace(
											deferred_ns_handle,
											deferred_final_identifier.handle());
									}
								}
								if (deferred_member_chain_valid &&
									has_deferred_member_template_segment &&
									deferred_final_identifier.type() == Token::Type::Identifier) {
									QualifiedIdentifierNode dependent_qual_id(
										deferred_ns_handle,
										deferred_final_identifier);
									dependent_qual_id.setDependentQualifiedName(
										makeExpressionDependentQualifiedNameRecord(
											StringTable::getOrInternStringHandle(instantiated_name),
											materialized_owner_names_current_instantiation
												? TypeIndex{}
												: lookupRecordedDependentOwnerType(
													StringTable::getOrInternStringHandle(instantiated_name)),
											materialized_owner_names_current_instantiation
												? TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation
												: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization,
											toTemplateArgInfoList(*explicit_template_args),
											deferred_member_segments));
									if (has_deferred_member_call) {
										std::string_view deferred_qualified_call_name =
											buildDependentQualifiedCallName(
												instantiated_name,
												deferred_member_segments);
										const std::vector<ASTNode>* deferred_template_overloads =
											lookupDeferredQualifiedMemberTemplateOverloads(
												instantiated_name,
												deferred_member_segments);
										const FunctionDeclarationNode* parser_return_hint_decl =
											(deferred_template_overloads != nullptr &&
											 !deferred_template_overloads->empty())
												? this->trySelectUnambiguousParserReturnTypeHint(
													std::span<const ASTNode>(
														deferred_template_overloads->data(),
														deferred_template_overloads->size()))
												: nullptr;
										result = emplace_node<ExpressionNode>(
											makeDeferredDependentQualifiedCallExpr(
												deferred_qualified_call_name,
												deferred_member_call_token,
												std::move(deferred_member_call_args),
												dependent_qual_id.dependentQualifiedName(),
												std::move(
													deferred_member_call_template_arg_nodes),
												parser_return_hint_decl != nullptr
													? &parser_return_hint_decl
														 ->decl_node()
														 .type_specifier_node()
													: nullptr));
									} else {
										if (!terminal_member_template_arg_nodes.empty()) {
											dependent_qual_id.set_template_arguments(
												std::move(terminal_member_template_arg_nodes));
										}
										result = emplace_node<ExpressionNode>(dependent_qual_id);
									}
									pending_explicit_template_args_.reset();
									return ParseResult::success(*result);
								}
								restore_token_position(deferred_member_chain_start);
							}

							Token final_identifier = identifier_token;
							std::string resolved_namespace_name(instantiated_name);
							std::optional<TemplateArgumentVector> member_template_args;
							std::vector<ASTNode> member_template_arg_nodes;

							// Collect and materialize the qualified path after ::
							while (peek() == "::"_tok) {
								advance(); // consume ::

								// Handle ::template syntax for dependent names (e.g., __xref<T>::template __type)
								bool segment_had_template_keyword = false;
								if (peek() == "template"_tok) {
									advance(); // consume 'template' keyword
									segment_had_template_keyword = true;
								}

								// Get next identifier
								if (!peek().is_identifier()) {
									pending_explicit_template_args_.reset(); // Clear pending to avoid leaking to unrelated calls
									return ParseResult::error("Expected identifier after '::'", peek_info());
								}
								Token segment_identifier = peek_info();
								advance(); // consume the identifier

								std::optional<TemplateArgumentVector> segment_template_args;
								std::vector<ASTNode> segment_template_arg_nodes;
								if (peek() == "<"_tok) {
									SaveHandle segment_template_arg_start =
										save_token_position();
									segment_template_args =
										parse_explicit_template_arguments(
											&segment_template_arg_nodes);
									if (!segment_template_args.has_value()) {
										restore_token_position(
											segment_template_arg_start);
										segment_template_arg_nodes.clear();
									} else {
										const bool template_id_disambiguated =
											peek() == "::"_tok ||
											peek() == "("_tok;
										const bool known_template =
											qualifiedMemberTemplateIdIsKnown(
												*this,
												resolved_namespace_name,
												segment_identifier.handle());
										if (!template_id_disambiguated &&
											!segment_had_template_keyword &&
											!known_template) {
											restore_token_position(
												segment_template_arg_start);
											segment_template_args.reset();
											segment_template_arg_nodes.clear();
										}
									}
								}

								const bool segment_is_last = peek() != "::"_tok;
								if (segment_is_last) {
									final_identifier = segment_identifier;
									member_template_args = std::move(segment_template_args);
									member_template_arg_nodes = std::move(segment_template_arg_nodes);
									break;
								}

								QualifiedTypeMemberAccess segment_access{};
								segment_access.member_name = segment_identifier.handle();
								segment_access.has_template_arguments =
									segment_template_args.has_value();
								std::vector<TemplateTypeArg> segment_template_args_storage;
								if (segment_template_args.has_value()) {
									segment_template_args_storage.assign(
										segment_template_args->begin(),
										segment_template_args->end());
									segment_access.template_arguments =
										&segment_template_args_storage;
								}
								// The segment's owner is the concrete type named by
								// `resolved_namespace_name` (for example `Outer<char>`).
								// Pass it so a dependent member class template
								// (`Inner<U>`) materializes with its outer binding
								// (`T` = `char`) instead of losing the enclosing
								// template arguments.
								const TypeInfo* concrete_segment_owner = findTypeByName(StringTable::getOrInternStringHandle(resolved_namespace_name));
								// Only a concrete template instantiation supplies an outer
								// binding. A dependent placeholder must keep the ambient
								// binding so an enclosing instantiation can bind it.
								if (concrete_segment_owner != nullptr &&
									(!concrete_segment_owner->isTemplateInstantiation() || concrete_segment_owner->isDependentPlaceholder())) {
									concrete_segment_owner = nullptr;
								}
								if (const TypeInfo* resolved_segment_type = resolveBaseClassMemberTypeChain(resolved_namespace_name,
									std::vector<QualifiedTypeMemberAccess>{segment_access}, concrete_segment_owner);
									resolved_segment_type != nullptr && resolved_segment_type->name().isValid()) {
									resolved_namespace_name = std::string(StringTable::getStringView(resolved_segment_type->name()));
								} else {
									resolved_namespace_name.append("::");
									if (segment_template_args.has_value()) {
										std::string_view instantiated_segment_name = get_instantiated_class_name(segment_identifier.value(), *segment_template_args);
										if (!instantiated_segment_name.empty()) {
											resolved_namespace_name.append(
												instantiated_segment_name);
										} else {
											resolved_namespace_name.append(
												segment_identifier.value());
										}
									} else {
										resolved_namespace_name.append(
											segment_identifier.value());
									}
								}
							}

							if (peek() == "{"_tok || peek() == "("_tok) {
								std::string_view member_type_name = StringBuilder().append(resolved_namespace_name).append("::"sv).append(final_identifier.value()).commit();
								Token member_type_token(Token::Type::Identifier, member_type_name, final_identifier.line(),
									final_identifier.column(), final_identifier.file_index());
								if (auto resolved_member_type = tryResolveConstructibleClassAlias(member_type_token)) {
									return parseResolvedClassConstruction(member_type_token, resolved_member_type->first, resolved_member_type->second);
								}
							}

							// Try to parse member template function call: Template<T>::member<U>()
							std::optional<TemplateArgumentVector> member_args_for_variable =
								member_template_args;
							auto func_call_result = try_parse_member_template_function_call(
								resolved_namespace_name,
								final_identifier.value(),
								final_identifier,
								member_template_args,
								std::move(member_template_arg_nodes));
							if (func_call_result.has_value()) {
								if (func_call_result->is_error()) {
									return *func_call_result;
								}
								result = *func_call_result->node();
								pending_explicit_template_args_.reset();
								return ParseResult::success(*result);
							}
							if (auto member_var_result =
									try_parse_instantiated_owner_member_variable_template(
										resolved_namespace_name,
										final_identifier.value(),
										final_identifier,
										member_args_for_variable);
								member_var_result.has_value()) {
								pending_explicit_template_args_.reset();
								return *member_var_result;
							}

							// Anchor a published template-owned template-template argument to
							// the global-rooted spelling of the fully resolved owner chain, never
							// to the first identifier of a multi-segment owner path.
							std::string_view published_owner_name = resolved_namespace_name;
							if (explicit_template_args.has_value() && isAtTemplateArgumentTerminator()) {
								const TypeInfo* resolved_owner_info = findTypeByName(StringTable::getOrInternStringHandle(resolved_namespace_name));
								const std::optional<StringHandle> owner_handle = resolved_owner_info != nullptr
									? tryBuildPublishedInstantiatedOwnerHandle(*resolved_owner_info)
									: std::nullopt;
								const bool published = owner_handle.has_value() &&
									tryResolvePublishedTemplateOwnedArgumentIdentity(*resolved_owner_info, final_identifier.handle()).has_value();
								if (published) {
									published_owner_name = StringTable::getStringView(*owner_handle);
								} else if (resolved_namespace_name.find("::") != std::string_view::npos) {
									const SourceLocation location = lexer_.getSourceLocation(final_identifier);
									if (location.line != last_rejected_template_owned_location_.line ||
										location.column != last_rejected_template_owned_location_.column ||
										location.file_index != last_rejected_template_owned_location_.file_index) {
										last_rejected_template_owned_location_ = location;
										context_.diagnostics().report(DiagnosticId::UnexpectedToken, DiagnosticSeverity::Error, location,
											"Nested template-id owner chain cannot publish template-owned template argument", {});
									}
								}
							}
							// Create a QualifiedIdentifierNode with the instantiated type name (stack-local; copied into ExpressionNode)
							NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
								NamespaceRegistry::GLOBAL_NAMESPACE,
								StringTable::getOrInternStringHandle(published_owner_name));
							QualifiedIdentifierNode qual_id(ns_handle, final_identifier);
							attachQualifiedIdentifierTemplateArguments(
								qual_id,
								member_args_for_variable,
								member_template_arg_nodes);
							if (context == ExpressionContext::Normal) {
								const TypeInfo* designator_owner_type = findTypeByName(StringTable::getOrInternStringHandle(resolved_namespace_name));
								const StructDeclarationNode* designator_owner_struct = nullptr;
								if (materialized_owner.instantiated_struct_node.has_value()) {
									designator_owner_struct = &materialized_owner.instantiated_struct_node->as<StructDeclarationNode>();
								}
								const auto materialization_error = materializeQualifiedTemplateStaticFunctionDesignator(
									designator_owner_type, designator_owner_struct, final_identifier);
								if (materialization_error.has_value()) {
									return *materialization_error;
								}
							}
							result = emplace_node<ExpressionNode>(qual_id);
							// Clear pending template args since they were used for this qualified identifier
							pending_explicit_template_args_.reset();
							return ParseResult::success(*result);
						}

						// Template arguments parsed but NOT followed by ::
						// C++20 [expr.type.conv]: Template<Args>(...) / Template<Args>{...}
						if (!identifierType) {
							ParseResult type_ctor_result =
								tryParseExplicitTemplateTypeConstruction(
									identifier_token,
									*explicit_template_args);
							if (type_ctor_result.is_error()) {
								return type_ctor_result;
							}
							if (type_ctor_result.has_value()) {
								return type_ctor_result;
							}
						}

						// Check if this is a template alias - if so, treat as valid dependent expression
						// This handles patterns like: __enable_if_t<...> in template argument contexts
						if (!identifierType) {
							auto alias_opt = gTemplateRegistry.lookup_alias_template(identifier_token.value());

							// If not found directly, try looking up as a member alias template of the enclosing class
							if (!alias_opt.has_value() && !struct_parsing_context_stack_.empty()) {
								const auto& sp_ctx = struct_parsing_context_stack_.back();
								StringBuilder qualified_alias_name;
								qualified_alias_name.append(sp_ctx.struct_name).append("::"sv).append(identifier_token.value());
								std::string_view qualified_alias_name_sv = qualified_alias_name.commit();
								alias_opt = gTemplateRegistry.lookup_alias_template(qualified_alias_name_sv);
								if (alias_opt.has_value()) {
									FLASH_LOG_FORMAT(Parser, Debug, "Found member template alias '{}' as '{}'", identifier_token.value(), qualified_alias_name_sv);
								}
							}

							if (alias_opt.has_value()) {
								FLASH_LOG_FORMAT(Parser, Debug, "Found template alias '{}' with template arguments (no ::)", identifier_token.value());
								// For template aliases used in expression/template contexts, create a simple identifier
								// The template instantiation will be handled during type resolution
								result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
								return ParseResult::success(*result);
							}

							// Check if this is a variable template (e.g., is_reference_v<T>)
							auto var_template_opt = gTemplateRegistry.lookupVariableTemplate(identifier_token.value());

							// If not found directly, try namespace-qualified lookup
							if (!var_template_opt.has_value()) {
								NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
								if (!current_namespace.isGlobal()) {
									StringHandle name_handle = identifier_token.handle();
									StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, name_handle);
									std::string_view qualified_name = StringTable::getStringView(qualified_handle);
									var_template_opt = gTemplateRegistry.lookupVariableTemplate(qualified_name);
									if (var_template_opt.has_value()) {
										FLASH_LOG_FORMAT(Parser, Debug, "Found variable template '{}' as '{}'", identifier_token.value(), qualified_name);
										// Use the qualified name for instantiation
										auto instantiated_var = try_instantiate_variable_template(qualified_name, *explicit_template_args, nullptr);
										if (instantiated_var.has_value()) {
											std::string_view inst_name;
											if (instantiated_var->is<VariableDeclarationNode>()) {
												const auto& var_decl = instantiated_var->as<VariableDeclarationNode>();
												const auto& decl = var_decl.declaration();
												inst_name = decl.identifier_token().value();
											} else if (instantiated_var->is<DeclarationNode>()) {
												const auto& decl = instantiated_var->as<DeclarationNode>();
												inst_name = decl.identifier_token().value();
											} else {
												inst_name = identifier_token.value();
											}
											Token inst_token(Token::Type::Identifier, inst_name,
															 identifier_token.line(), identifier_token.column(), identifier_token.file_index());
											result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
											return ParseResult::success(*result);
										} else {
											// Variable template found but couldn't instantiate (likely dependent args).
											// Preserve template args in the call expression so the ExpressionSubstitutor
											// can instantiate it after substituting the template parameter (e.g. _Size→size_t).
											FLASH_LOG_FORMAT(Parser, Debug, "Variable template '{}' (qualified as '{}') found but not instantiated (dependent args)", identifier_token.value(), qualified_name);
											TypeSpecifierNode& stub_type_sv = gChunkedAnyStorage.emplace_back<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, 0, identifier_token, CVQualifier::None);
											DeclarationNode& stub_decl_sv = gChunkedAnyStorage.emplace_back<DeclarationNode>(ASTNode(&stub_type_sv), identifier_token);
											ChunkedVector<ASTNode> no_args_sv;
											CallExprNode var_call_sv = makeDirectCallExpr(stub_decl_sv, std::move(no_args_sv), identifier_token);
											std::vector<ASTNode> targ_nodes_sv;
											for (const auto& targ : *explicit_template_args) {
												if (targ.is_dependent && targ.dependent_name.isValid()) {
													Token dep_token(Token::Type::Identifier, targ.dependent_name.view(),
																	identifier_token.line(), identifier_token.column(), identifier_token.file_index());
													ExpressionNode& dep_expr = gChunkedAnyStorage.emplace_back<ExpressionNode>(
														TemplateParameterReferenceNode(targ.dependent_name, dep_token));
													targ_nodes_sv.push_back(ASTNode(&dep_expr));
												} else {
													TypeSpecifierNode& tts = gChunkedAnyStorage.emplace_back<TypeSpecifierNode>(targ.type_index.withCategory(targ.typeEnum()), get_type_size_bits(targ.category()), identifier_token, CVQualifier::None, ReferenceQualifier::None);
													targ_nodes_sv.push_back(ASTNode(&tts));
												}
											}
											if (!targ_nodes_sv.empty())
												var_call_sv.set_template_arguments(std::move(targ_nodes_sv));
											var_call_sv.set_qualified_name(qualified_name);
											result = emplace_node<ExpressionNode>(std::move(var_call_sv));
											return ParseResult::success(*result);
										}
									}
								}
							}

							if (var_template_opt.has_value()) {
								FLASH_LOG_FORMAT(Parser, Debug, "Found variable template '{}' with template arguments (no ::)", identifier_token.value());
								auto instantiated_var = try_instantiate_variable_template(identifier_token.value(), *explicit_template_args, nullptr);
								if (instantiated_var.has_value()) {
									std::string_view inst_name;
									if (instantiated_var->is<VariableDeclarationNode>()) {
										const auto& var_decl = instantiated_var->as<VariableDeclarationNode>();
										const auto& decl = var_decl.declaration();
										inst_name = decl.identifier_token().value();
									} else if (instantiated_var->is<DeclarationNode>()) {
										const auto& decl = instantiated_var->as<DeclarationNode>();
										inst_name = decl.identifier_token().value();
									} else {
										inst_name = identifier_token.value();
									}
									Token inst_token(Token::Type::Identifier, inst_name,
													 identifier_token.line(), identifier_token.column(), identifier_token.file_index());
									result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
									return ParseResult::success(*result);
								} else {
									// Variable template found but couldn't instantiate (likely dependent args).
									// Preserve template args in the call expression so the ExpressionSubstitutor
									// can instantiate it after substituting the template parameter (e.g. _Size→size_t).
									FLASH_LOG_FORMAT(Parser, Debug, "Variable template '{}' found but not instantiated (dependent args)", identifier_token.value());
									TypeSpecifierNode& stub_type_vt = gChunkedAnyStorage.emplace_back<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, 0, identifier_token, CVQualifier::None);
									DeclarationNode& stub_decl_vt = gChunkedAnyStorage.emplace_back<DeclarationNode>(ASTNode(&stub_type_vt), identifier_token);
									ChunkedVector<ASTNode> no_args_vt;
									CallExprNode var_call_vt = makeDirectCallExpr(stub_decl_vt, std::move(no_args_vt), identifier_token);
									std::vector<ASTNode> targ_nodes_vt;
									for (const auto& targ : *explicit_template_args) {
										if (targ.is_dependent && targ.dependent_name.isValid()) {
											Token dep_token(Token::Type::Identifier, targ.dependent_name.view(),
															identifier_token.line(), identifier_token.column(), identifier_token.file_index());
											ExpressionNode& dep_expr = gChunkedAnyStorage.emplace_back<ExpressionNode>(
												TemplateParameterReferenceNode(targ.dependent_name, dep_token));
											targ_nodes_vt.push_back(ASTNode(&dep_expr));
										} else {
											TypeSpecifierNode& tts = gChunkedAnyStorage.emplace_back<TypeSpecifierNode>(targ.type_index.withCategory(targ.typeEnum()), get_type_size_bits(targ.category()), identifier_token, CVQualifier::None, ReferenceQualifier::None);
											targ_nodes_vt.push_back(ASTNode(&tts));
										}
									}
									if (!targ_nodes_vt.empty())
										var_call_vt.set_template_arguments(std::move(targ_nodes_vt));
									result = emplace_node<ExpressionNode>(std::move(var_call_vt));
									return ParseResult::success(*result);
								}
							}

							// Check if this is a concept application (e.g., default_constructible<HasDefault>)
							// Concepts evaluate to boolean values at compile time
							auto concept_opt = gConceptRegistry.lookupConcept(identifier_token.value());
							if (concept_opt.has_value() && explicit_template_args.has_value()) {
								// Check if any template arguments are dependent (referencing template parameters)
								// If so, we can't evaluate the concept yet - defer to instantiation time
								bool has_dependent_args = false;
								for (const auto& arg : *explicit_template_args) {
									if (arg.is_dependent) {
										has_dependent_args = true;
										break;
									}
								}

								if (has_dependent_args) {
									// Defer evaluation - create a CallExprNode to preserve the concept application
									FLASH_LOG_FORMAT(Parser, Debug, "Found concept '{}' with DEPENDENT template arguments - deferring evaluation", identifier_token.value());

									// Create a CallExprNode that will be evaluated during instantiation
									// The concept name is stored in the token, template args are already parsed
									Token concept_token = identifier_token;

									// Create a dummy declaration for the concept call
									Token void_token(Token::Type::Keyword, "void"sv, concept_token.line(), concept_token.column(), concept_token.file_index());
									auto void_type = emplace_node<TypeSpecifierNode>(
										TypeIndex{}.withCategory(TypeCategory::Void), 0, void_token, CVQualifier::None, ReferenceQualifier::None);
									auto concept_decl = emplace_node<DeclarationNode>(void_type, concept_token);

									CallExprNode concept_call = makeDirectCallExpr(
										concept_decl.as<DeclarationNode>(),
										ChunkedVector<ASTNode>(),
										concept_token);

									// Store the template arguments for later evaluation
									concept_call.set_template_arguments(materializeNamedTemplateArgumentNodes(*explicit_template_args, concept_token));

									result = emplace_node<ExpressionNode>(std::move(concept_call));
									return ParseResult::success(*result);
								}

								FLASH_LOG_FORMAT(Parser, Debug, "Found concept '{}' with concrete template arguments", identifier_token.value());

								// Evaluate the concept constraint with the provided template arguments
								const auto& concept_node = concept_opt->as<ConceptDeclarationNode>();
								auto constraint_result = evaluateConstraint(concept_node, *explicit_template_args, *this);

								// Create a BoolLiteralNode with the result
								bool concept_satisfied = constraint_result.satisfied();
								Token bool_token(Token::Type::Keyword, concept_satisfied ? "true"sv : "false"sv,
												 identifier_token.line(), identifier_token.column(), identifier_token.file_index());
								result = emplace_node<ExpressionNode>(BoolLiteralNode(bool_token, concept_satisfied));
								return ParseResult::success(*result);
							}

							// Check for member template function (including current struct and inherited from base classes)
							// Example: __helper<_Tp>({}) where __helper is in the same struct or base class
							// Template args already parsed at this point
							if (!struct_parsing_context_stack_.empty() && peek() == "("_tok) {
								const auto& sp_ctx2 = struct_parsing_context_stack_.back();
								const StructDeclarationNode* struct_node = sp_ctx2.struct_node;
								if (struct_node) {
									StringHandle id_handle = identifier_token.handle();

									// First, check the current struct's member functions (including those parsed so far)
									for (const auto& member_func_decl : struct_node->member_functions()) {
										const ASTNode& func_node = member_func_decl.function_declaration;
										// Check if this is a template function
										if (func_node.is<TemplateFunctionDeclarationNode>()) {
											const TemplateFunctionDeclarationNode& template_func = func_node.as<TemplateFunctionDeclarationNode>();
											const FunctionDeclarationNode& func_decl = template_func.function_declaration().as<FunctionDeclarationNode>();
											StringHandle func_name = func_decl.decl_node().identifier_token().handle();
											if (func_name == id_handle) {
												FLASH_LOG(Parser, Debug, "Found member template function '", identifier_token.value(), "' in current struct");
												gSymbolTable.insert(identifier_token.value(), func_node);
												identifierType = func_node;
												goto inherited_template_found;
											}
										}
									}

									// If not found in current struct, check base classes
									for (const auto& base : struct_node->base_classes()) {
										auto base_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(base.name));
										if (base_type_it != getTypesByNameMap().end()) {
											const TypeInfo* base_type_info = base_type_it->second;
											const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
											if (base_struct_info) {
												for (const auto& member_func : base_struct_info->member_functions) {
													if (member_func.getName() == id_handle) {
														if (member_func.function_decl.is<TemplateFunctionDeclarationNode>()) {
															FLASH_LOG(Parser, Debug, "Found inherited member template function '", identifier_token.value(), "' in base class '", base.name, "'");
															gSymbolTable.insert(identifier_token.value(), member_func.function_decl);
															identifierType = member_func.function_decl;
															// Don't return - let normal function call parsing proceed
															// The template args are already parsed, and we need to parse the function call
															goto inherited_template_found;
														}
													}
												}
											}
										}
									}
								}
							}
						}
					inherited_template_found:;
					}
				}

				// If this identifier resolves to a declaration but is also an active template
				// value parameter, still apply value substitution (needed for auto NTTP callables).
				if (identifierType && isTemplateClassOrActiveParameters()) {
					for (const auto& param_name : currentTemplateParamNames()) {
						if (param_name == identifier_token.value() &&
							trySubstituteValueTemplateParameterExpression(param_name, identifier_token, result)) {
							return ParseResult::success(*result);
						}
					}
				}

				// Check if we're parsing a template and this identifier is a template parameter
				if (!identifierType && isTemplateClassOrActiveParameters()) {
					// Check if this identifier matches any template parameter name
					for (const auto& param_name : currentTemplateParamNames()) {
						if (param_name == identifier_token.value()) {
							// This is a template parameter reference
							// Check if we have a substitution value (for deferred template body parsing)
							bool substituted = trySubstituteValueTemplateParameterExpression(
								param_name,
								identifier_token,
								result);
							if (substituted) {
								return ParseResult::success(*result);
							}

							// No substitution - create TemplateParameterReferenceNode as before
							// Don't return yet - we need to check if this is a constructor call T(...)
							result = emplace_node<ExpressionNode>(TemplateParameterReferenceNode(param_name, identifier_token));
							// Set identifierType so the constructor call logic below can detect it
							identifierType = result;
							break;
						}
					}
				}

				// Check if this identifier is a concept name
				// Concepts are used in requires clauses: requires Concept<T>
				if (!identifierType && gConceptRegistry.hasConcept(identifier_token.value())) {
					// Try to parse template arguments: Concept<T>
					if (peek() == "<"_tok) {
						auto template_args = parse_explicit_template_arguments();
						if (template_args.has_value()) {
							// Create a concept check expression
							// We'll represent this as an identifier with the concept name and args attached
							// The constraint evaluator will handle the actual check
							// For now, just wrap it in an identifier node
							result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
							return ParseResult::success(*result);
						}
					}
					// Concept without template args - just an identifier reference
					result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
					return ParseResult::success(*result);
				}

				// Not a function call, template member access, or template parameter reference
				// But allow pack expansion (identifier...)
				if (!identifierType && is_pack_expansion) {
					// Create a simple identifier node - the pack expansion will be handled by the caller
					result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
					return ParseResult::success(*result);
				}

				// Before reporting error, check if this could be a template alias or class template usage
				// Example: remove_const_t<T> where remove_const_t is defined as "using remove_const_t = typename remove_const<T>::type;"
				// Or: type_identity<T>{} for template class brace initialization
				if (!identifierType && peek() == "<"_tok) {
					// Check if this is an alias template
					auto alias_opt = gTemplateRegistry.lookup_alias_template(identifier_token.value());

					// If not found directly, try looking up as a member alias template of the enclosing class
					// This handles patterns like: template<typename T, typename U> using cond_t = decltype(...);
					// used within the same struct as: decltype(cond_t<T, U>())
					if (!alias_opt.has_value() && !struct_parsing_context_stack_.empty()) {
						const auto& sp_ctx3 = struct_parsing_context_stack_.back();
						// Build qualified name: EnclosingClass::MemberAliasTemplate
						StringBuilder qualified_alias_name;
						qualified_alias_name.append(sp_ctx3.struct_name).append("::"sv).append(identifier_token.value());
						std::string_view qualified_alias_name_sv = qualified_alias_name.commit();
						alias_opt = gTemplateRegistry.lookup_alias_template(qualified_alias_name_sv);
						if (alias_opt.has_value()) {
							FLASH_LOG(Parser, Debug, "Found member alias template '", identifier_token.value(), "' as '", qualified_alias_name_sv, "'");
						}
					}

					if (alias_opt.has_value()) {
						// This is an alias template like "remove_const_t<T>"
						// We need to instantiate it, which will happen in the normal template arg parsing flow below
						// Set a marker that we found an alias template so we can handle it later
						// For now, create a placeholder node and let the template instantiation logic handle it
						FLASH_LOG(Parser, Debug, "Found alias template '", identifier_token.value(), "' in expression context");
						// Don't return yet - let it fall through to template argument parsing below
					} else {
						// Check if this is a class template (for expressions like type_identity<T>{}).
						// lookupTemplate() also finds function templates, so only treat names explicitly
						// registered as class templates as type-like in expression context.
						bool found_class_template = gTemplateRegistry.isClassTemplate(identifier_token.handle());
						FLASH_LOG(Parser, Debug, "Looking up class template '", identifier_token.value(), "', found=", found_class_template);

						// If not found directly, try looking up as a member struct template of the enclosing class
						// This handles patterns like: template<typename T> struct Select<Wrapper<T>> { };
						// where Wrapper is a member struct template of the same class
						if (!found_class_template && !struct_parsing_context_stack_.empty()) {
							const auto& sp_ctx4 = struct_parsing_context_stack_.back();
							// Build qualified name: EnclosingClass::MemberTemplate
							StringBuilder qualified_name;
							qualified_name.append(sp_ctx4.struct_name).append("::"sv).append(identifier_token.value());
							std::string_view qualified_name_sv = qualified_name.commit();
							found_class_template = gTemplateRegistry.isClassTemplate(
								StringTable::getOrInternStringHandle(qualified_name_sv));
							if (found_class_template) {
								FLASH_LOG(Parser, Debug, "Found member struct template '", identifier_token.value(), "' as '", qualified_name_sv, "'");
							}
						}

						if (found_class_template) {
							FLASH_LOG(Parser, Debug, "Found class template '", identifier_token.value(), "' in expression context");
							// Mark as found to prevent "Missing identifier" error
							found_as_type_alias = true;	// Reuse this flag - class template acts like a type name
							// Don't return - let it fall through to template argument parsing below
						} else {
							// Check if this is a variable template (e.g., is_reference_v<T>)
							auto var_template_opt = gTemplateRegistry.lookupVariableTemplate(identifier_token.value());

							// If not found directly, try namespace-qualified lookup
							if (!var_template_opt.has_value()) {
								NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
								if (!current_namespace.isGlobal()) {
									StringHandle name_handle = identifier_token.handle();
									StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, name_handle);
									std::string_view qualified_name = StringTable::getStringView(qualified_handle);
									var_template_opt = gTemplateRegistry.lookupVariableTemplate(qualified_name);
									if (var_template_opt.has_value()) {
										FLASH_LOG(Parser, Debug, "Found variable template '", identifier_token.value(), "' as '", qualified_name, "'");
									}
								}
							}

							if (var_template_opt.has_value()) {
								FLASH_LOG(Parser, Debug, "Found variable template '", identifier_token.value(), "' in expression context");
								// Don't return - let it fall through to template argument parsing below
							} else if (!found_as_type_alias) {
								// Check if this is an inherited member template function (e.g., __test<_Tp>(0) from <type_traits>)
								// This pattern is used for SFINAE detection where a derived class calls a base class template function
								bool found_inherited_template = false;

								// First try member_function_context_stack_ (for code inside member function bodies)
								if (!member_function_context_stack_.empty()) {
									const auto& mf_ctx2 = member_function_context_stack_.back();
									TypeIndex struct_type_index = mf_ctx2.struct_type_index;
									if (const TypeInfo* type_info = tryGetTypeInfo(struct_type_index)) {
										const StructTypeInfo* struct_info = type_info->getStructInfo();
										if (struct_info) {
											// Search through base classes for member template functions
											std::vector<TypeIndex> base_classes_to_search;
											for (const auto& base : struct_info->base_classes) {
												base_classes_to_search.push_back(base.type_index);
											}

											StringHandle id_handle = identifier_token.handle();
											for (size_t i = 0; i < base_classes_to_search.size() && !found_inherited_template; ++i) {
												TypeIndex base_idx = base_classes_to_search[i];
												const TypeInfo* base_type_info = tryGetTypeInfo(base_idx);
												if (!base_type_info)
													continue;

												const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
												if (!base_struct_info)
													continue;

												// Check member functions in this base class for template functions
												for (const auto& member_func : base_struct_info->member_functions) {
													if (member_func.getName() == id_handle) {
														// Found a match - check if it's a template function
														if (member_func.function_decl.is<TemplateFunctionDeclarationNode>()) {
															FLASH_LOG(Parser, Debug, "Found inherited member template function '", identifier_token.value(), "' in base class (member function context)");
															// Add to symbol table and set identifierType
															gSymbolTable.insert(identifier_token.value(), member_func.function_decl);
															identifierType = member_func.function_decl;
															found_inherited_template = true;
															break;
														}
													}
												}

												// Add this base's base classes to search list (for multi-level inheritance)
												for (const auto& nested_base : base_struct_info->base_classes) {
													bool already_in_list = false;
													for (TypeIndex existing : base_classes_to_search) {
														if (existing == nested_base.type_index) {
															already_in_list = true;
															break;
														}
													}
													if (!already_in_list) {
														base_classes_to_search.push_back(nested_base.type_index);
													}
												}
											}
										}
									}
								}

								// If not found in member function context, try struct_parsing_context_stack_
								// This handles expressions in type aliases like: using type = decltype(__test<_Tp>(0));
								if (!found_inherited_template && !struct_parsing_context_stack_.empty()) {
									const auto& sp_ctx5 = struct_parsing_context_stack_.back();
									const StructDeclarationNode* struct_node = sp_ctx5.struct_node;
									if (struct_node) {
										// Get base classes from the struct AST node
										StringHandle id_handle = identifier_token.handle();
										for (const auto& base : struct_node->base_classes()) {
											// Look up the base class type
											auto base_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(base.name));
											if (base_type_it != getTypesByNameMap().end()) {
												const TypeInfo* base_type_info = base_type_it->second;
												const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
												if (base_struct_info) {
													// Check member functions for template functions
													for (const auto& member_func : base_struct_info->member_functions) {
														if (member_func.getName() == id_handle) {
															// Found a match - check if it's a template function
															if (member_func.function_decl.is<TemplateFunctionDeclarationNode>()) {
																FLASH_LOG(Parser, Debug, "Found inherited member template function '", identifier_token.value(), "' in base class (struct parsing context)");
																// Add to symbol table and set identifierType
																gSymbolTable.insert(identifier_token.value(), member_func.function_decl);
																identifierType = member_func.function_decl;
																found_inherited_template = true;
																break;
															}
														}
													}
													if (found_inherited_template)
														break;
												}
											}
										}
									}
								}

				if (!found_inherited_template) {
					// Not an alias template, class template, variable template, inherited member template, or found anywhere
					FLASH_LOG(Parser, Error, "Missing identifier: ", identifier_token.value());
					const std::string message = "Missing identifier";
					if (!parsing_parameter_declaration_type_id_ &&
						!parsing_failed_function_fallback_) {
						context_.diagnostics().report(
							DiagnosticId::UndeclaredIdentifier,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(identifier_token),
							message,
							{});
					}
					return ParseResult::error(message, identifier_token);
								}
							}
						}
					}
				} else if (!identifierType && !found_as_type_alias) {
					// Not a function call, template member access, template parameter reference, pack expansion, or alias template
					// In template context, treat unknown identifiers as potentially member references that will resolve at instantiation time
					// Also check if the identifier is a pack parameter name - during template body re-parsing,
					// pack parameters (e.g., "args") are expanded to args_0, args_1, etc. but the original
					// name must still be accepted when used in pack expansion patterns like func(transform(args)...)
					bool is_pack_param = false;
					for (const auto& pack_info : pack_param_info_) {
						if (identifier_token.value() == pack_info.original_name) {
							is_pack_param = true;
							break;
						}
					}
					if (isTemplateParameterTrackingActive() || !struct_parsing_context_stack_.empty() || is_pack_param) {
						FLASH_LOG(Parser, Debug, "Treating unknown identifier '", identifier_token.value(), "' as dependent in template context");
						result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
						// Don't return error - let it continue as a dependent expression
					} else {
						FLASH_LOG(Parser, Error, "Missing identifier: ", identifier_token.value());
						const std::string message = "Missing identifier";
						if (!parsing_failed_function_fallback_) {
							context_.diagnostics().report(
								DiagnosticId::UndeclaredIdentifier,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								message,
								{});
						}
						return ParseResult::error(message, identifier_token);
					}
				}
			}
		}
		if (identifierType && (!identifierType->is<DeclarationNode>() &&
							   !identifierType->is<FunctionDeclarationNode>() &&
							   !identifierType->is<VariableDeclarationNode>() &&
							   !identifierType->is<TemplateFunctionDeclarationNode>() &&
							   !identifierType->is<TemplateVariableDeclarationNode>() &&
							   !identifierType->is<TemplateParameterReferenceNode>())) {
			FLASH_LOG(Parser, Error, "Identifier type check failed, type_name=", identifierType->type_name());
			return error(DiagnosticId::DuplicateDeclaration, current_token_, "Redefined symbol with different value");
		} else {
			// Identifier already consumed at line 1621

			// Check for explicit template arguments: identifier<type1, type2>(args)
			// BUT: Don't attempt template argument parsing for regular variables (could be < comparison)
			std::optional<TemplateArgumentVector> explicit_template_args;
			std::vector<ASTNode> explicit_template_arg_nodes;  // Store AST nodes for template arguments
			bool should_try_template_args = true;  // Default: try template parsing

			// Only skip template argument parsing if we KNOW it's a regular variable
			if (identifierType) {
				// Check if it's a regular variable
				bool is_regular_var = identifierType->is<VariableDeclarationNode>() ||
									  identifierType->is<DeclarationNode>();

				if (is_regular_var) {
					// It's definitely a variable, don't try template args
					should_try_template_args =
						gTemplateRegistry.lookupTemplate(identifier_token.value()).has_value() ||
						gTemplateRegistry.lookup_alias_template(identifier_token.value()).has_value() ||
						gTemplateRegistry.lookupVariableTemplate(identifier_token.value()).has_value() ||
						gConceptRegistry.hasConcept(identifier_token.value());
				}
				// For all other cases (templates, functions, unknown), try template args
			}
			// If identifierType is null (not found), default to true (might be a template)

			if (should_try_template_args && peek() == "<"_tok) {
				auto parse_contextual_template_args = [&]() -> std::optional<TemplateArgumentVector> {
					if (identifierType.has_value() && identifierType->is<TemplateFunctionDeclarationNode>()) {
						return parse_explicit_template_arguments(
							identifierType->as<TemplateFunctionDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					}
					if (identifierType.has_value() && identifierType->is<TemplateVariableDeclarationNode>()) {
						return parse_explicit_template_arguments(
							identifierType->as<TemplateVariableDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					}
					if (auto template_opt = gTemplateRegistry.lookupTemplate(identifier_token.value());
						template_opt.has_value()) {
						if (template_opt->is<TemplateFunctionDeclarationNode>()) {
							return parse_explicit_template_arguments(
								template_opt->as<TemplateFunctionDeclarationNode>().template_parameters(),
								&explicit_template_arg_nodes);
						}
						if (template_opt->is<TemplateClassDeclarationNode>()) {
							return parse_explicit_template_arguments(
								template_opt->as<TemplateClassDeclarationNode>().template_parameters(),
								&explicit_template_arg_nodes);
						}
					}
					if (auto alias_template_opt = gTemplateRegistry.lookup_alias_template(identifier_token.value());
						alias_template_opt.has_value() && alias_template_opt->is<TemplateAliasNode>()) {
						return parse_explicit_template_arguments(
							alias_template_opt->as<TemplateAliasNode>().template_parameters(),
							&explicit_template_arg_nodes);
					}
					if (auto variable_template_opt = gTemplateRegistry.lookupVariableTemplate(identifier_token.value());
						variable_template_opt.has_value() &&
						variable_template_opt->is<TemplateVariableDeclarationNode>()) {
						return parse_explicit_template_arguments(
							variable_template_opt->as<TemplateVariableDeclarationNode>().template_parameters(),
							&explicit_template_arg_nodes);
					}
					if (auto concept_opt = gConceptRegistry.lookupConcept(identifier_token.value());
						concept_opt.has_value() &&
						concept_opt->is<ConceptDeclarationNode>()) {
						return parse_explicit_template_arguments(
							concept_opt->as<ConceptDeclarationNode>().template_params(),
							&explicit_template_arg_nodes);
					}
					return parse_explicit_template_arguments(&explicit_template_arg_nodes);
				};
				explicit_template_args = parse_contextual_template_args();
				// If parsing failed, it might be a less-than operator, so continue normally

				if (explicit_template_args.has_value()) {
					ParseResult type_ctor_result =
						tryParseExplicitTemplateTypeConstruction(
							identifier_token,
							*explicit_template_args);
					if (type_ctor_result.is_error()) {
						return type_ctor_result;
					}
					if (type_ctor_result.has_value()) {
						return type_ctor_result;
					}
				}

				// After template arguments, check for :: to handle Template<T>::member syntax
				if (explicit_template_args.has_value() && peek() == "::"_tok) {
					// Check if the template name itself is a template-template parameter.
					// If so, the entire expression W<int>::id is dependent and must be deferred.
					bool is_template_template_param = isTemplateTemplateParameter(identifier_token.handle());
					if (is_template_template_param) {
						FLASH_LOG_FORMAT(Parser, Debug,
							"Identified '{}' as a template-template parameter - deferring resolution",
							identifier_token.value());
					}

					// If the template name is a template-template parameter, create a dependent
					// qualified identifier that captures the full expression W<int>::id.
					if (is_template_template_param) {
						// Build a placeholder name for the TTP instantiation (e.g., "W$0" for W<int>)
						StringHandle ttp_name_view = buildTTPPlaceholderName(identifier_token.value(), *explicit_template_args);

						// Create the qualified identifier node and return it
						return buildTTPQualifiedIdentifier(ttp_name_view);
					}

					const bool materialized_owner_names_current_instantiation =
						tryResolveCurrentInstantiationTemplateOwner(
							identifier_token.value(),
							*explicit_template_args).has_value();
					Parser::AliasTemplateMaterializationResult materialized_owner =
						materializePrimaryTemplateOwnerForLookup(
							identifier_token.value(),
							{},
							*explicit_template_args);
					std::string_view instantiated_class_name = materialized_owner.instantiated_name;
					const bool any_dependent =
						explicitTemplateArgsRequireDeferredInstantiation(
							*explicit_template_args);
					if (instantiated_class_name.empty()) {
						// In a template body, the template arguments may be dependent on
						// enclosing template parameters. Defer the entire qualified call.
						if (any_dependent) {
							QualifiedIdentifier dependent_owner_template =
								QualifiedIdentifier::fromQualifiedName(
									identifier_token.value(),
									gSymbolTable.get_current_namespace_handle());
							std::string_view qualified_template_name =
								dependent_owner_template.hasNamespace()
								? StringBuilder()
									.append(gNamespaceRegistry.getQualifiedName(dependent_owner_template.namespace_handle))
									.append("::"sv)
									.append(dependent_owner_template.identifier_handle)
									.commit()
								: StringTable::getStringView(dependent_owner_template.identifier_handle);
							std::string_view dependent_owner_name =
								get_instantiated_class_name(qualified_template_name, *explicit_template_args);
							StringHandle dependent_owner_handle =
								StringTable::getOrInternStringHandle(dependent_owner_name);
							if (getTypesByNameMap().find(dependent_owner_handle) == getTypesByNameMap().end()) {
								TypeInfo& placeholder_type = add_empty_type_entry();
								placeholder_type.fallback_size_bits_ = 0;
								placeholder_type.name_ = dependent_owner_handle;
								placeholder_type.is_incomplete_instantiation_ = true;
								placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
								placeholder_type.setTemplateInstantiationInfo(
									QualifiedIdentifier::fromQualifiedName(
										qualified_template_name,
										NamespaceRegistry::GLOBAL_NAMESPACE),
									toTemplateArgInfoList(*explicit_template_args),
									publishedPrimaryId(findClassTemplatePatternBySpelling(qualified_template_name)));
								getTypesByNameMap()[dependent_owner_handle] = &placeholder_type;
							}

							NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
								NamespaceRegistry::GLOBAL_NAMESPACE,
								dependent_owner_handle);
							Token final_identifier{};
							std::vector<ExpressionDependentMemberSegmentInfo> dependent_member_segments;
							bool has_deferred_member_call = false;
							Token deferred_member_call_token{};
							ChunkedVector<ASTNode> deferred_member_call_args;
							std::vector<ASTNode> deferred_member_call_template_arg_nodes;
							std::vector<ASTNode> terminal_member_template_arg_nodes;
							while (peek() == "::"_tok) {
								advance(); // consume ::
								const bool has_template_keyword = peek() == "template"_tok;
								if (peek() == "template"_tok) {
									advance(); // consume 'template' keyword
								}
								if (!peek().is_identifier()) {
									return ParseResult::error("Expected identifier after '::'", peek_info());
								}
								final_identifier = peek_info();
								ExpressionDependentMemberSegmentInfo member_segment;
								member_segment.name = final_identifier.handle();
								member_segment.has_template_keyword = has_template_keyword;
								advance(); // consume member name
								std::vector<ASTNode> member_template_arg_nodes;
								if (!has_template_keyword &&
									looksLikeDependentMemberTemplateWithoutKeyword()) {
									const std::string message = "Missing 'template' before dependent qualified member template name";
									context_.diagnostics().report(
										DiagnosticId::MissingTemplateKeyword,
										DiagnosticSeverity::Error,
										lexer_.getSourceLocation(final_identifier),
										message,
										{});
									return ParseResult::error(message, final_identifier);
								}
								if ((has_template_keyword ||
									 materialized_owner_names_current_instantiation) &&
									peek() == "<"_tok) {
									auto member_template_args =
										parse_explicit_template_arguments(
											&member_template_arg_nodes);
									if (!member_template_args.has_value()) {
										return ParseResult::error(
											"Failed to parse dependent member template arguments",
											final_identifier);
									}
									member_segment.template_args =
										toTemplateArgInfoList(
											*member_template_args);
									terminal_member_template_arg_nodes =
										member_template_arg_nodes;
								}
								dependent_member_segments.push_back(
									std::move(member_segment));
								if (peek() == "("_tok) {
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
									if (!consume(")"_tok)) {
										return ParseResult::error(
											"Expected ')' after function call arguments",
											current_token_);
									}
									if (peek() != "::"_tok) {
										has_deferred_member_call = true;
										deferred_member_call_token = final_identifier;
										deferred_member_call_args = std::move(args_result.args);
										if (!member_template_arg_nodes.empty()) {
											deferred_member_call_template_arg_nodes =
												std::move(member_template_arg_nodes);
										}
									}
								}
								if (peek() == "::"_tok) {
									ns_handle = gNamespaceRegistry.getOrCreateNamespace(
										ns_handle,
										final_identifier.handle());
								}
							}
							FLASH_LOG_FORMAT(Parser, Debug,
								"Deferred dependent qualified call: {}< dependent args >::...",
								identifier_token.value());
							if (final_identifier.type() != Token::Type::Identifier) {
								return ParseResult::error("Expected dependent qualified member name", identifier_token);
							}
							QualifiedIdentifierNode dependent_qual_id(ns_handle, final_identifier);
							dependent_qual_id.setDependentQualifiedName(
								makeExpressionDependentQualifiedNameRecord(
									dependent_owner_handle,
									materialized_owner_names_current_instantiation
										? TypeIndex{}
										: lookupRecordedDependentOwnerType(dependent_owner_handle),
									materialized_owner_names_current_instantiation
										? TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation
										: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization,
									toTemplateArgInfoList(*explicit_template_args),
									dependent_member_segments));
							if (has_deferred_member_call) {
								std::string_view deferred_qualified_call_name =
									buildDependentQualifiedCallName(
										StringTable::getStringView(dependent_owner_handle),
										dependent_member_segments);
								const std::vector<ASTNode>* deferred_template_overloads =
									lookupDeferredQualifiedMemberTemplateOverloads(
										StringTable::getStringView(
											dependent_owner_handle),
										dependent_member_segments);
								const FunctionDeclarationNode* parser_return_hint_decl =
									(deferred_template_overloads != nullptr &&
									 !deferred_template_overloads->empty())
										? this->trySelectUnambiguousParserReturnTypeHint(
											std::span<const ASTNode>(
												deferred_template_overloads->data(),
												deferred_template_overloads->size()))
										: nullptr;
								result = emplace_node<ExpressionNode>(
									makeDeferredDependentQualifiedCallExpr(
										deferred_qualified_call_name,
										deferred_member_call_token,
										std::move(deferred_member_call_args),
										dependent_qual_id.dependentQualifiedName(),
										std::move(
											deferred_member_call_template_arg_nodes),
										parser_return_hint_decl != nullptr
											? &parser_return_hint_decl
												 ->decl_node()
												 .type_specifier_node()
											: nullptr));
							} else {
								if (!terminal_member_template_arg_nodes.empty()) {
									dependent_qual_id.set_template_arguments(
										std::move(terminal_member_template_arg_nodes));
								}
								result = emplace_node<ExpressionNode>(dependent_qual_id);
							}
							return ParseResult::success(*result);
						}
						return ParseResult::error(
							"Failed to materialize template owner for qualified lookup",
							identifier_token);
					}

					// Create a token with the instantiated name to pass to parse_qualified_identifier_after_template
					if (any_dependent && peek() == "::"_tok) {
						SaveHandle deferred_member_chain_start = save_token_position();
						NamespaceHandle deferred_ns_handle = gNamespaceRegistry.getOrCreateNamespace(
							NamespaceRegistry::GLOBAL_NAMESPACE,
							StringTable::getOrInternStringHandle(instantiated_class_name));
						Token deferred_final_identifier{};
						std::vector<ExpressionDependentMemberSegmentInfo> deferred_member_segments;
						bool has_deferred_member_template_segment = false;
						bool has_deferred_member_call = false;
						Token deferred_member_call_token{};
						ChunkedVector<ASTNode> deferred_member_call_args;
						std::vector<ASTNode> deferred_member_call_template_arg_nodes;
						std::vector<ASTNode> terminal_member_template_arg_nodes;
						bool deferred_member_chain_valid = true;
						while (peek() == "::"_tok) {
							advance(); // consume ::
							const bool has_template_keyword = peek() == "template"_tok;
							if (has_template_keyword) {
								advance(); // consume 'template'
							}
							if (!peek().is_identifier()) {
								deferred_member_chain_valid = false;
								break;
							}
							deferred_final_identifier = peek_info();
							ExpressionDependentMemberSegmentInfo member_segment;
							member_segment.name = deferred_final_identifier.handle();
							member_segment.has_template_keyword = has_template_keyword;
							advance(); // consume member name
							std::vector<ASTNode> member_template_arg_nodes;
							if (!has_template_keyword &&
								looksLikeDependentMemberTemplateWithoutKeyword()) {
								restore_token_position(
									deferred_member_chain_start);
								pending_explicit_template_args_.reset();
								const std::string message = "Missing 'template' before dependent qualified member template name";
								context_.diagnostics().report(
									DiagnosticId::MissingTemplateKeyword,
									DiagnosticSeverity::Error,
									lexer_.getSourceLocation(deferred_final_identifier),
									message,
									{});
								return ParseResult::error(message, deferred_final_identifier);
							}
							if ((has_template_keyword ||
								 materialized_owner_names_current_instantiation) &&
								peek() == "<"_tok) {
								last_failed_template_arg_parse_handle_ = SIZE_MAX;
								auto member_template_args =
									parse_explicit_template_arguments(&member_template_arg_nodes);
								if (!member_template_args.has_value()) {
									deferred_member_chain_valid = false;
									break;
								}
							member_segment.template_args =
								toTemplateArgInfoList(*member_template_args);
							terminal_member_template_arg_nodes =
								member_template_arg_nodes;
							has_deferred_member_template_segment =
								has_deferred_member_template_segment ||
									has_template_keyword ||
									explicitTemplateArgsRequireDeferredInstantiation(
										*member_template_args);
							}
							if (peek() == "("_tok) {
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
								if (!consume(")"_tok)) {
									return ParseResult::error(
										"Expected ')' after function call arguments",
										current_token_);
								}
								if (peek() != "::"_tok) {
									has_deferred_member_call = true;
									deferred_member_call_token = deferred_final_identifier;
									deferred_member_call_args = std::move(args_result.args);
									if (!member_template_arg_nodes.empty()) {
										deferred_member_call_template_arg_nodes =
											std::move(member_template_arg_nodes);
									}
								}
							}
							deferred_member_segments.push_back(std::move(member_segment));
							if (peek() == "::"_tok) {
								deferred_ns_handle = gNamespaceRegistry.getOrCreateNamespace(
									deferred_ns_handle,
									deferred_final_identifier.handle());
							}
						}
						if (deferred_member_chain_valid &&
							has_deferred_member_template_segment &&
							deferred_final_identifier.type() == Token::Type::Identifier) {
							QualifiedIdentifierNode dependent_qual_id(
								deferred_ns_handle,
								deferred_final_identifier);
							dependent_qual_id.setDependentQualifiedName(
								makeExpressionDependentQualifiedNameRecord(
									StringTable::getOrInternStringHandle(instantiated_class_name),
									materialized_owner_names_current_instantiation
										? TypeIndex{}
										: lookupRecordedDependentOwnerType(
											StringTable::getOrInternStringHandle(instantiated_class_name)),
									materialized_owner_names_current_instantiation
										? TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation
										: TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization,
									toTemplateArgInfoList(*explicit_template_args),
									deferred_member_segments));
							if (has_deferred_member_call) {
								std::string_view deferred_qualified_call_name =
									buildDependentQualifiedCallName(
										instantiated_class_name,
										deferred_member_segments);
								const std::vector<ASTNode>* deferred_template_overloads =
									lookupDeferredQualifiedMemberTemplateOverloads(
										instantiated_class_name,
										deferred_member_segments);
								const FunctionDeclarationNode* parser_return_hint_decl =
									(deferred_template_overloads != nullptr &&
									 !deferred_template_overloads->empty())
										? this->trySelectUnambiguousParserReturnTypeHint(
											std::span<const ASTNode>(
												deferred_template_overloads->data(),
												deferred_template_overloads->size()))
										: nullptr;
								result = emplace_node<ExpressionNode>(
									makeDeferredDependentQualifiedCallExpr(
										deferred_qualified_call_name,
										deferred_member_call_token,
										std::move(deferred_member_call_args),
										dependent_qual_id.dependentQualifiedName(),
										std::move(
											deferred_member_call_template_arg_nodes),
										parser_return_hint_decl != nullptr
											? &parser_return_hint_decl
												 ->decl_node()
												 .type_specifier_node()
											: nullptr));
							} else {
								if (!terminal_member_template_arg_nodes.empty()) {
									dependent_qual_id.set_template_arguments(
										std::move(terminal_member_template_arg_nodes));
								}
								result = emplace_node<ExpressionNode>(dependent_qual_id);
							}
							return ParseResult::success(*result);
						}
						restore_token_position(deferred_member_chain_start);
					}

					Token instantiated_token(Token::Type::Identifier, instantiated_class_name,
											 identifier_token.line(), identifier_token.column(), identifier_token.file_index());

					// Parse qualified identifier after template
					auto qualified_result = parse_qualified_identifier_after_template(instantiated_token, nullptr);
					if (!qualified_result.is_error() && qualified_result.node().has_value()) {
						const auto& qualified_node = asQualifiedIdentifier(*qualified_result.node());

						// Try to parse member template function call: Template<T>::member<U>()
						auto func_call_result = try_parse_member_template_function_call(
							instantiated_class_name,
							qualified_node.name(),
							qualified_node.identifier_token(),
							std::nullopt,
							{});
						if (func_call_result.has_value()) {
							if (func_call_result->is_error()) {
								return *func_call_result;
							}
							result = *func_call_result->node();
							return ParseResult::success(*result);
						}
						if (auto member_var_result =
								try_parse_instantiated_owner_member_variable_template(
									instantiated_class_name,
									qualified_node.name(),
									qualified_node.identifier_token(),
									std::nullopt);
							member_var_result.has_value()) {
							return *member_var_result;
						}
						// Not a function call - return as already-wrapped qualified identifier
						return ParseResult::success(*qualified_result.node());
					}
				}

				// Check if this is a variable template usage (identifier<args> without following '(')
				if (explicit_template_args.has_value() &&
					(peek() != "("_tok)) {
					// Try to instantiate as variable template
					// First try unqualified name
					auto var_template_opt = gTemplateRegistry.lookupVariableTemplate(identifier_token.value());
					std::string_view template_name_to_use = identifier_token.value();

					// If not found, try namespace-qualified lookup
					if (!var_template_opt.has_value()) {
						NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
						if (!current_namespace.isGlobal()) {
							StringHandle name_handle = identifier_token.handle();
							StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, name_handle);
							std::string_view qualified_name = StringTable::getStringView(qualified_handle);
							var_template_opt = gTemplateRegistry.lookupVariableTemplate(qualified_name);
							if (var_template_opt.has_value()) {
								template_name_to_use = qualified_name;
								FLASH_LOG_FORMAT(Templates, Trace, "Found variable template with namespace-qualified name: {}", qualified_name);
							}
						}
					}

					if (var_template_opt.has_value()) {
						auto instantiated_var = try_instantiate_variable_template(template_name_to_use, *explicit_template_args, nullptr);
						if (instantiated_var.has_value()) {
							// Could be VariableDeclarationNode (first instantiation) or DeclarationNode (already instantiated)
							std::string_view inst_name;
							if (instantiated_var->is<VariableDeclarationNode>()) {
								const auto& var_decl = instantiated_var->as<VariableDeclarationNode>();
								const auto& decl = var_decl.declaration();
								inst_name = decl.identifier_token().value();
							} else if (instantiated_var->is<DeclarationNode>()) {
								const auto& decl = instantiated_var->as<DeclarationNode>();
								inst_name = decl.identifier_token().value();
							} else {
								inst_name = identifier_token.value();  // Fallback
							}

							// Return identifier reference to the instantiated variable
							Token inst_token(Token::Type::Identifier, inst_name,
											 identifier_token.line(), identifier_token.column(), identifier_token.file_index());
							result = emplace_node<ExpressionNode>(IdentifierNode(inst_token));
							return ParseResult::success(*result);
						} else {
							// Variable template found but couldn't instantiate (likely dependent args).
							// Preserve template args in the call expression for later substitution.
							FLASH_LOG_FORMAT(Parser, Debug, "Variable template '{}' found but not instantiated (dependent args, path 3)", template_name_to_use);
							TypeSpecifierNode& stub_type_vt3 = gChunkedAnyStorage.emplace_back<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, 0, identifier_token, CVQualifier::None);
							DeclarationNode& stub_decl_vt3 = gChunkedAnyStorage.emplace_back<DeclarationNode>(ASTNode(&stub_type_vt3), identifier_token);
							ChunkedVector<ASTNode> no_args_vt3;
							CallExprNode var_call_vt3 = makeDirectCallExpr(stub_decl_vt3, std::move(no_args_vt3), identifier_token);
							if (explicit_template_arg_nodes.empty() && explicit_template_args.has_value()) {
								explicit_template_arg_nodes = materializeTemplateArgumentNodes(*explicit_template_args, identifier_token);
							} else if (explicit_template_args.has_value()) {
								syncTemplateArgumentNodeMetadata(explicit_template_arg_nodes, *explicit_template_args);
							}
							if (!explicit_template_arg_nodes.empty())
								var_call_vt3.set_template_arguments(std::move(explicit_template_arg_nodes));
							if (!template_name_to_use.empty() && template_name_to_use != identifier_token.value())
								var_call_vt3.set_qualified_name(template_name_to_use);
							result = emplace_node<ExpressionNode>(std::move(var_call_vt3));
							return ParseResult::success(*result);
						}
					}
				}

				if (explicit_template_args.has_value() && peek() != "("_tok) {
					std::optional<ASTNode> instantiated_func =
						try_instantiate_template_explicit(identifier_token.value(), *explicit_template_args, SIZE_MAX);
					if (!instantiated_func.has_value()) {
						NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
						if (!current_namespace.isGlobal()) {
							StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(
								current_namespace,
								identifier_token.handle());
							std::string_view qualified_name = StringTable::getStringView(qualified_handle);
							instantiated_func = try_instantiate_template_explicit(qualified_name, *explicit_template_args, SIZE_MAX);
						}
					}
					if (instantiated_func.has_value()) {
						if (const DeclarationNode* decl_ptr = getDeclarationNode(*instantiated_func)) {
							result = emplace_node<ExpressionNode>(IdentifierNode(decl_ptr->identifier_token()));
							return ParseResult::success(*result);
						}
					} else if (identifierType.has_value() &&
						identifierType->is<TemplateFunctionDeclarationNode>() &&
						explicitTemplateArgsRequireDeferredInstantiation(
							*explicit_template_args)) {
						result = makeDeferredFunctionTemplateIdentifier(
							identifier_token,
							explicit_template_args,
							explicit_template_arg_nodes);
						return ParseResult::success(*result);
					}
				}
			}

			// Fallback: Template<Args>(...) type construction if earlier sites skipped it.
			if (explicit_template_args.has_value()) {
				ParseResult type_ctor_result =
					tryParseExplicitTemplateTypeConstruction(
						identifier_token,
						*explicit_template_args);
				if (type_ctor_result.is_error()) {
					return type_ctor_result;
				}
				if (type_ctor_result.has_value()) {
					return type_ctor_result;
				}
			}

			if (found_as_type_alias && !identifierType && (peek() == "("_tok || peek() == "{"_tok)) {
				if (auto resolved_ctor_type = tryResolveConstructibleClassAlias(identifier_token)) {
					return parseResolvedClassConstruction(identifier_token, resolved_ctor_type->first, resolved_ctor_type->second);
				}
			}

			// Initially set result to a simple identifier; upgrade it to a CallExprNode if it's a function call
			if (!result.has_value()) {
				result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
			}

			// Check if this looks like a function call
			// Only consume '(' if the identifier is actually a function OR a function pointer OR has operator()
			FLASH_LOG_FORMAT(Parser, Debug, "FUNCTION_CALL_CHECK for '{}', identifierType.has_value()={}",
							 identifier_token.value(), identifierType.has_value());
			bool is_function_decl = identifierType && (identifierType->is<FunctionDeclarationNode>() || identifierType->is<TemplateFunctionDeclarationNode>());
			bool is_function_pointer = false;
			bool has_operator_call = false;
			if (identifierType) {
				FLASH_LOG_FORMAT(Parser, Debug, "identifierType exists for '{}'", identifier_token.value());
				const DeclarationNode* decl = get_decl_from_symbol(*identifierType);
				if (decl) {
					FLASH_LOG_FORMAT(Parser, Debug, "decl exists for '{}'", identifier_token.value());
					const auto& type_node = decl->type_specifier_node();
					FLASH_LOG_FORMAT(Parser, Debug, "type_node.type()={} for '{}'", static_cast<int>(type_node.type()), identifier_token.value());
					// Check for function pointers or function references (both have function_signature)
					is_function_pointer = type_node.is_function_pointer() || type_node.has_function_signature();
					FLASH_LOG_FORMAT(Parser, Debug, "is_function_pointer={} (is_fp={}, has_sig={}) for '{}'",
									 is_function_pointer, type_node.is_function_pointer(), type_node.has_function_signature(), identifier_token.value());

					// Check if this is a struct with operator(). Placeholder-auto lambda
					// variables may still carry TypeCategory::Auto here while already pointing at
					// the synthesized closure type via type_index().
					if (is_struct_type(type_node.category()) ||
						isPlaceholderAutoType(type_node.type())) {
						TypeIndex type_index = type_node.type_index();
						FLASH_LOG_FORMAT(Parser, Debug, "Checking identifier '{}' for operator(): type_index={}", identifier_token.value(), type_index);
						if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
							if (type_info->getStructInfo()) {
								FLASH_LOG_FORMAT(Parser, Debug, "Struct '{}' has {} member functions",
												 StringTable::getStringView(type_info->getStructInfo()->name), type_info->getStructInfo()->member_functions.size());
								// Check if struct has operator()
								for (const auto& member_func : type_info->getStructInfo()->member_functions) {
									FLASH_LOG_FORMAT(Parser, Debug, "Member function: is_operator={}, symbol='{}'",
													 member_func.operator_kind != OverloadableOperator::None,
													 overloadableOperatorToString(member_func.operator_kind));
									if (member_func.operator_kind == OverloadableOperator::Call) {
										has_operator_call = true;
										break;
									}
								}
								FLASH_LOG_FORMAT(Parser, Debug, "has_operator_call for '{}': {}", identifier_token.value(), has_operator_call);
							}
						}
					}
					// Treat unresolved placeholder types as callable when parsing generic
					// lambda parameters such as [](auto&& func) { func(); }.
					if (!has_operator_call && isPlaceholderAutoType(type_node.type())) {
						is_function_pointer = true;
					}
				}
			}
			// Check if this is a template parameter (for constructor calls like T(...))
			bool is_template_parameter = identifierType && identifierType->is<TemplateParameterReferenceNode>();

			bool is_function_call = peek() == "("_tok &&
									(is_function_decl || is_function_pointer || has_operator_call || explicit_template_args.has_value() || is_template_parameter ||
									 !identifierType.has_value()); // allow ADL: try function call even when ordinary lookup found nothing

			if (is_function_call && consume("("_tok)) {
				if (peek().is_eof())
					return error(DiagnosticId::UnexpectedEndOfFile, identifier_token, "Unexpected end of file");

				// Use parse_function_arguments to handle all argument parsing including brace-init-list
				auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
					.handle_pack_expansion = true,
					.collect_types = false,
					.expand_simple_packs = true,
					.callee_name = identifier_token.value()});
				if (!args_result.success) {
					return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
				}
				ChunkedVector<ASTNode> args = std::move(args_result.args);

				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after function call arguments", current_token_);
				}

				auto appendMissingDefaultArguments = [&](const FunctionDeclarationNode& func_decl) -> std::optional<ParseResult> {
					const auto& params = func_decl.parameter_nodes();
					if (args.size() >= params.size()) {
						return std::nullopt;
					}

					for (size_t i = args.size(); i < params.size(); ++i) {
						if (params[i].is<DeclarationNode>() && params[i].as<DeclarationNode>().has_default_value()) {
							ASTNode def_val = params[i].as<DeclarationNode>().default_value();
							if (def_val.is<InitializerListNode>()) {
								const auto& param_type_node = params[i].as<DeclarationNode>().type_specifier_node();
									// For struct/aggregate parameters, convert InitializerListNode to ConstructorCallNode
								if (is_struct_type(param_type_node.category())) {
									auto type_copy = emplace_node<TypeSpecifierNode>(param_type_node);
									const InitializerListNode& init_list = def_val.as<InitializerListNode>();
									ChunkedVector<ASTNode> ctor_args;
									for (const auto& init : init_list.initializers()) {
										ctor_args.push_back(init);
									}
									args.push_back(emplace_node<ExpressionNode>(
										ConstructorCallNode(type_copy, std::move(ctor_args), identifier_token)));
									continue;
								}
								const InitializerListNode& il = def_val.as<InitializerListNode>();
								if (il.size() == 1 && il.initializers()[0].is<ExpressionNode>()) {
									args.push_back(il.initializers()[0]);
									continue;
								}
								if (il.size() == 0) {
									Token zero_tok(Token::Type::Literal, "0"sv,
												   identifier_token.line(), identifier_token.column(), identifier_token.file_index());
									args.push_back(emplace_node<ExpressionNode>(
										NumericLiteralNode(zero_tok, 0ULL, TypeCategory::Int, TypeQualifier::None, 32)));
									continue;
								}
								return ParseResult::error("Cannot use multi-element braced-init-list as default argument for non-aggregate parameter '" + std::string(params[i].as<DeclarationNode>().identifier_token().value()) + "'",
														  identifier_token);
							}
												args.push_back(def_val);
											} else {
												const std::string message = std::string(StringBuilder()
													.append("No matching function for call to '")
													.append(identifier_token.value())
													.append("'")
													.commit());
												context_.diagnostics().report(
													DiagnosticId::NoViableFunctionCall,
													DiagnosticSeverity::Error,
													lexer_.getSourceLocation(identifier_token),
													message,
													{});
												return ParseResult::error(message, identifier_token);
											}
					}

					return std::nullopt;
				};

				FLASH_LOG_FORMAT(Parser, Debug, "After parsing args: size={}, has_operator_call={}, is_template_parameter={}, is_function_pointer={}",
								 args.size(), has_operator_call, is_template_parameter, is_function_pointer);

				// For operator() calls, create a member function call
				if (has_operator_call) {
					// Create a member function call: object.operator()(args)
					auto object_expr = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
					std::vector<TypeSpecifierNode> op_arg_types;
					for (const auto& arg : args) {
						auto arg_type = get_expression_type(arg);
						if (arg_type.has_value()) {
							op_arg_types.push_back(*arg_type);
						}
					}
					const bool all_op_types_known = op_arg_types.size() == args.size();
					if (all_op_types_known) {
						// Preserve each argument's lvalue value category so the
						// selected `operator()` overload - and therefore the
						// parser-facing return type that `decltype` reads - matches
						// the runtime call. Without this an lvalue argument selects
						// the rvalue-reference overload.
						op_arg_types = apply_lvalue_reference_deduction(args, op_arg_types);
					}
					const ConcreteCallOperatorResolution call_operator_resolution =
						tryResolveConcreteCallOperator(
							object_expr,
							op_arg_types,
							args,
							args.size(),
							all_op_types_known);
					const FunctionDeclarationNode* operator_call_func =
						call_operator_resolution.function;
					if (const std::optional<std::string_view> hard_failure =
							consumeConcreteCallOperatorFailure(
								call_operator_resolution.state,
								operator_call_func);
						hard_failure.has_value()) {
						if (*hard_failure == "call to overloaded operator() is ambiguous"sv) {
							context_.diagnostics().report(
								DiagnosticId::AmbiguousCallOperator,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								*hard_failure,
								{});
						}
						return ParseResult::error(
							std::string(*hard_failure),
							identifier_token);
					}
					if (operator_call_func == nullptr) {
						auto temp_type = emplace_node<TypeSpecifierNode>(
							TypeCategory::Int,
							TypeQualifier::None,
							32,
							identifier_token,
							CVQualifier::None);
						auto temp_decl = emplace_node<DeclarationNode>(
							temp_type,
							identifier_token);
						operator_call_func =
							&emplace_node<FunctionDeclarationNode>(
								 temp_decl.as<DeclarationNode>())
								 .as<FunctionDeclarationNode>();
					}

					Token operator_token(Token::Type::Identifier, "operator()"sv, identifier_token.line(), identifier_token.column(), identifier_token.file_index());
					result = emplace_node<ExpressionNode>(makeResolvedMemberCallExpr(object_expr, *operator_call_func, std::move(args), operator_token));
					if (call_operator_resolution.state ==
							ConcreteCallOperatorResolution::State::Resolved &&
						all_op_types_known) {
						attachResolvedReceiverDirectCallMetadata(
							result->as<ExpressionNode>(),
							current_template_definition_lookup_context_,
							operator_token,
							op_arg_types,
							false,
							*operator_call_func,
							{});
					}
				}
				// For template parameter constructor calls, create ConstructorCallNode
				else if (is_template_parameter) {
					const auto& template_param = identifierType->as<TemplateParameterReferenceNode>();
					bool handled_value_callable = false;
					for (const auto& subst : template_param_substitutions_) {
						if (subst.param_name != template_param.param_name() ||
							!subst.is_value_param ||
							!subst.typed_value_identity.has_value()) {
							continue;
						}
						const auto& identity = *subst.typed_value_identity;
						if (identity.kind != FlashCpp::NonTypeValueIdentityKind::FunctionPointer ||
							!identity.entity_name.isValid()) {
							continue;
						}

						result = buildTemplateCallbackCall(identity, std::move(args), identifier_token);
						handled_value_callable = true;
						break;
					}

					if (!handled_value_callable) {
						// Preserve the parameter binding until substitution can distinguish T(args) from a callback.
						TypeSpecifierNode parameter(TypeCategory::UserDefined, TypeQualifier::None, 0, identifier_token, CVQualifier::None);
						parameter.set_template_parameter_identity(template_param.param_name());
						result = emplace_node<ExpressionNode>(ConstructorCallNode(parameter, std::move(args), identifier_token));
					}
				}
				// For function pointers, skip overload resolution and create the CallExprNode directly
				else if (is_function_pointer) {
					const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType);
					if (!decl_ptr) {
						return ParseResult::error("Invalid function pointer declaration", identifier_token);
					}
					result = emplace_node<ExpressionNode>(makeCallExprFromNode(*identifierType, std::move(args), identifier_token));

					// Mark this as an indirect call (function pointer/reference)
					setCallIndirect(result->as<ExpressionNode>());

					// Copy mangled name if available
					if (identifierType->is<FunctionDeclarationNode>()) {
						const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
						if (func_decl.has_mangled_name()) {
							setCallMangledName(result->as<ExpressionNode>(), func_decl.mangled_name());
						}
					}
				} else {
					if (resolved_member_function_from_context && identifierType && identifierType->is<FunctionDeclarationNode>()) {
						const FunctionDeclarationNode& func_decl = identifierType->as<FunctionDeclarationNode>();
						if (!found_member_function_in_context) {
							if (auto default_args_error = appendMissingDefaultArguments(func_decl); default_args_error.has_value()) {
								return *default_args_error;
							}
							result = emplace_node<ExpressionNode>(makeResolvedCallExpr(func_decl, std::move(args), identifier_token));
							CallExprNode& current_member_call =
								std::get<CallExprNode>(result->as<ExpressionNode>());
							std::string_view qualified_owner = func_decl.parent_struct_name();
							if (qualified_owner.empty() && !member_function_context_stack_.empty()) {
								qualified_owner = StringTable::getStringView(member_function_context_stack_.back().struct_name);
							}
							const std::optional<std::string_view> qualified_name_override =
								tryBuildQualifiedCallNameOverride(
									qualified_owner,
									func_decl.decl_node().identifier_token().value());
							std::vector<TypeSpecifierNode> fast_path_arg_types;
							const bool has_fast_path_arg_types =
								tryCollectOrdinaryDirectCallArgTypes(
									current_member_call.arguments(),
									&fast_path_arg_types);
							const bool has_deferred_fast_path_call_args =
								argsHaveDeferredTemplateDependency(
									current_member_call.arguments(),
									currentTemplateParamNames()) ||
								argTypesAreDeferredTemplateDependent(
									fast_path_arg_types,
									currentTemplateParamNames());
							if (has_fast_path_arg_types) {
								attachResolvedOrdinaryDirectCallMetadata(
									result->as<ExpressionNode>(),
									current_template_definition_lookup_context_,
									identifier_token,
									fast_path_arg_types,
									has_deferred_fast_path_call_args,
									func_decl,
									true,
									false,
									qualified_name_override);
							} else {
								result = emplace_node<ExpressionNode>(
									makeDeferredOrdinaryDirectCallExpr(
										ASTNode(&func_decl),
										copyCallArguments(current_member_call.arguments()),
										identifier_token));
								attachDeferredOrdinaryDirectCallHints(
									result->as<ExpressionNode>(),
									func_decl,
									qualified_name_override);
							}
							if (qualified_name_override.has_value() &&
								!std::get<CallExprNode>(result->as<ExpressionNode>()).has_qualified_name()) {
								setCallQualifiedName(result->as<ExpressionNode>(), *qualified_name_override);
							}
							return ParseResult::success(*result);
						}
					}

					// Check if this is a constructor call on a template parameter
					if (result.has_value() && result->is<ExpressionNode>()) {
						const ExpressionNode& expr = result->as<ExpressionNode>();
						FLASH_LOG_FORMAT(Parser, Debug, "Checking if result is TemplateParameterReferenceNode, expr_index={}", expr.index());
						if (std::holds_alternative<TemplateParameterReferenceNode>(expr)) {
							// This is a constructor call: T(args)
							FLASH_LOG(Parser, Debug, "result IS TemplateParameterReferenceNode, moving args");
							const auto& template_param = std::get<TemplateParameterReferenceNode>(expr);
							// Create a TypeSpecifierNode for the template parameter
							Token param_token(Token::Type::Identifier, template_param.param_name().view(), identifier_token.line(), identifier_token.column(), identifier_token.file_index());
							auto type_spec_node = emplace_node<TypeSpecifierNode>(TypeCategory::UserDefined, TypeQualifier::None, 0, param_token, CVQualifier::None);
							result = emplace_node<ExpressionNode>(ConstructorCallNode(type_spec_node, std::move(args), identifier_token));
						} else {
							FLASH_LOG_FORMAT(Parser, Debug, "result is NOT TemplateParameterReferenceNode, proceeding to overload resolution, args.size()={}", args.size());
							// Perform overload resolution for regular functions
							// First, get all overloads of this function
							auto all_overloads = gSymbolTable.lookup_all(identifier_token.value());
							filterPhase1OrdinaryFunctionOverloads(all_overloads);
							auto make_late_dependent_call_result = [&]() -> ParseResult {
								FLASH_LOG(Templates, Trace, "Creating dependent call expression for '", identifier_token.value(), "'");
								auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Auto, TypeQualifier::None, get_type_size_bits(TypeCategory::Auto), identifier_token, CVQualifier::None);
								auto placeholder_decl = emplace_node<DeclarationNode>(type_node, identifier_token);
								result = emplace_node<ExpressionNode>(
									makeDirectCallExpr(placeholder_decl.as<DeclarationNode>(), std::move(args), identifier_token));
								if (identifierType.has_value() && all_overloads.size() <= 1) {
									maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
										result->as<ExpressionNode>(),
										identifier_token,
										true,
										current_template_definition_lookup_context_,
										true,
										*identifierType);
								} else {
									maybeAttachDependentUnqualifiedLookupRecord(
										result->as<ExpressionNode>(),
										identifier_token,
										true,
										current_template_definition_lookup_context_,
										true,
										nullptr);
								}
								return ParseResult::success(*result);
							};

							// Extract argument types
							std::vector<TypeSpecifierNode> arg_types;
							if (!tryCollectOrdinaryDirectCallArgTypes(args, &arg_types)) {
								const bool has_deferred_ordinary_call_args =
									argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
									argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());
								bool has_qualified_member_function_address = false;
								args.visit([&](ASTNode argument) {
									if (tryGetQualifiedMemberFunctionAddress(&argument) != nullptr) {
										has_qualified_member_function_address = true;
									}
								});
								// These addresses need the callee parameter type before
								// overload resolution can determine their type.
								if ((all_overloads.size() > 1 ||
									 has_qualified_member_function_address) &&
									((current_template_definition_lookup_context_ != nullptr &&
									  current_template_definition_lookup_context_->is_valid()) ||
									 parsing_template_depth_ > 0 ||
									 hasActiveTemplateParameters())) {
									return make_late_dependent_call_result();
								}
								bool has_targeted_member_address_types = false;
								if (has_qualified_member_function_address) {
									auto all_overloads_accept_member_address_context =
										[&](size_t argument_index) {
											bool found_member_function_pointer = false;
											bool found_other_parameter = false;
											for (const ASTNode& overload : all_overloads) {
												const FunctionDeclarationNode* function =
													get_function_decl_node(overload);
												if (function == nullptr) {
													found_other_parameter = true;
													continue;
												}
												if (argument_index >= function->parameter_nodes().size()) {
													found_other_parameter |= !function->is_variadic();
													continue;
												}
												const ASTNode& parameter =
													function->parameter_nodes()[argument_index];
												if (!parameter.is<DeclarationNode>()) {
													found_other_parameter = true;
													continue;
												}
												const TypeSpecifierNode& parameter_type =
													parameter.as<DeclarationNode>().type_specifier_node();
												if (isMemberFunctionPointerType(parameter_type)) {
													found_member_function_pointer = true;
												} else {
													found_other_parameter = true;
												}
											}
											return found_member_function_pointer && !found_other_parameter;
										};
									std::vector<TypeSpecifierNode> address_argument_types;
									address_argument_types.reserve(args.size());
									has_targeted_member_address_types = true;
									for (size_t argument_index = 0;
										 argument_index < args.size();
										 ++argument_index) {
										const ASTNode& argument = args[argument_index];
										std::optional<TypeSpecifierNode> argument_type =
											get_expression_type(argument);
										if (!argument_type.has_value()) {
											std::vector<TypeSpecifierNode> appended_types;
											appendFunctionCallArgType(argument, &appended_types);
											if (appended_types.size() == 1) {
												argument_type = std::move(appended_types.front());
											}
										}
										if (!argument_type.has_value() ||
											argument_type->category() == TypeCategory::Invalid) {
											if (!isAddressOfQualifiedIdentifierExpression(argument) ||
												!all_overloads_accept_member_address_context(argument_index)) {
												has_targeted_member_address_types = false;
												break;
											}
											address_argument_types.emplace_back(
												TypeCategory::Invalid,
												TypeQualifier::None,
												0,
												Token{},
												CVQualifier::None);
											continue;
										}
										TypeSpecifierNode resolved_argument_type =
											std::move(*argument_type);
										applyIdentifierArgumentArrayBounds(
											argument,
											resolved_argument_type);
										applyOrdinaryCallLValueReference(
											argument,
											resolved_argument_type);
										address_argument_types.push_back(
											std::move(resolved_argument_type));
									}
									if (has_targeted_member_address_types) {
										arg_types = std::move(address_argument_types);
									}
								}
								if (!has_targeted_member_address_types) {
									const DeclarationNode* decl_ptr = getDeclarationNode(*identifierType);
									if (!decl_ptr) {
										return ParseResult::error("Invalid function declaration", identifier_token);
									}
									result = emplace_node<ExpressionNode>(
										makeDeferredOrdinaryDirectCallExpr(
											*identifierType,
											std::move(args),
											identifier_token));
									if (identifierType->is<FunctionDeclarationNode>()) {
										const FunctionDeclarationNode& func_decl =
											identifierType->as<FunctionDeclarationNode>();
										attachDeferredOrdinaryDirectCallHints(
											result->as<ExpressionNode>(),
											func_decl,
											std::nullopt);
									}
									if (has_deferred_ordinary_call_args) {
										maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
											result->as<ExpressionNode>(),
											identifier_token,
											true,
											current_template_definition_lookup_context_,
											true,
											*identifierType);
									} else if (std::optional<FunctionCallDefinitionLookupRecord> record =
												   tryBuildDeferredFunctionCallDefinitionLookupRecord(
													   current_template_definition_lookup_context_,
													   identifier_token,
													   true,
													   true);
										   record.has_value()) {
										setCallDefinitionLookupRecord(
											result->as<ExpressionNode>(),
											*record);
									}
									if (result.has_value()) {
										return ParseResult::success(*result);
									}
								}
							}

							// If we successfully extracted all argument types, perform overload resolution
							if (arg_types.size() == args.size()) {
								// Check for explicit template arguments: either from local variable or pending member variable
								std::optional<TemplateArgumentVector> effective_template_args;
								if (explicit_template_args.has_value()) {
									effective_template_args = explicit_template_args;
								} else if (pending_explicit_template_args_.has_value()) {
									effective_template_args = pending_explicit_template_args_;
									// Clear the pending args after using them
									pending_explicit_template_args_.reset();
								}

								auto deleted_call_has_dependent_arguments = [&]() -> bool {
									return argsHaveDeferredTemplateDependency(args, currentTemplateParamNames()) ||
										   argTypesAreDeferredTemplateDependent(arg_types, currentTemplateParamNames());
								};
								const bool has_deferred_call_args =
									deleted_call_has_dependent_arguments();

								// If explicit template arguments were provided, use them directly
								if (effective_template_args.has_value()) {
									// Check if any template arguments are dependent (contain template parameters)
									// In that case, we cannot instantiate the template now - it will be done at instantiation time
									bool has_dependent_template_args = false;
									for (const auto& targ : *effective_template_args) {
										if (targ.is_dependent) {
											has_dependent_template_args = true;
											break;
										}
									}

									struct CurrentStructMemberTemplateContext {
										std::string_view struct_name;
										TypeIndex struct_type_index;
										const FunctionDeclarationNode* member_template_decl;
									};

									auto findMatchingMemberTemplateDecl =
										[&](const StructDeclarationNode* struct_node,
											const StructTypeInfo* local_struct_info,
											StringHandle member_name) -> const FunctionDeclarationNode* {
											auto matches_template_member = [&](const ASTNode& member_func_node) -> const FunctionDeclarationNode* {
												if (!member_func_node.is<TemplateFunctionDeclarationNode>()) {
													return nullptr;
												}
												const FunctionDeclarationNode& member_func_decl =
													member_func_node
														.as<TemplateFunctionDeclarationNode>()
														.function_declaration()
														.as<FunctionDeclarationNode>();
												return member_func_decl.decl_node()
															   .identifier_token()
															   .handle() == member_name
													? &member_func_decl
													: nullptr;
											};

											if (struct_node != nullptr) {
												for (const auto& member_func_decl :
													 struct_node->member_functions()) {
													if (const FunctionDeclarationNode* matching_decl =
															matches_template_member(
																member_func_decl.function_declaration);
														matching_decl != nullptr) {
														return matching_decl;
													}
												}
											}
											if (local_struct_info != nullptr) {
												for (const auto& member_func :
													 local_struct_info->member_functions) {
													if (const FunctionDeclarationNode* matching_decl =
															matches_template_member(
																member_func.function_decl);
														matching_decl != nullptr) {
														return matching_decl;
													}
												}
											}
											return nullptr;
										};

									auto findCurrentStructMemberTemplateContext =
										[&]() -> std::optional<CurrentStructMemberTemplateContext> {
											if (!member_function_context_stack_.empty()) {
												const auto& member_ctx = member_function_context_stack_.back();
												const FunctionDeclarationNode* matching_decl =
													findMatchingMemberTemplateDecl(
														member_ctx.struct_node,
														member_ctx.local_struct_info,
														identifier_token.handle());
												if (matching_decl != nullptr) {
													const std::string_view struct_name =
														StringTable::getStringView(member_ctx.struct_name);
													if (!struct_name.empty()) {
														return CurrentStructMemberTemplateContext{
															struct_name,
															member_ctx.struct_type_index,
															matching_decl};
													}
												}
											}

											if (!struct_parsing_context_stack_.empty()) {
												const auto& struct_ctx = struct_parsing_context_stack_.back();
												const FunctionDeclarationNode* matching_decl =
													findMatchingMemberTemplateDecl(
														struct_ctx.struct_node,
														struct_ctx.local_struct_info,
														identifier_token.handle());
												if (matching_decl != nullptr &&
													!struct_ctx.struct_name.empty()) {
													TypeIndex struct_type_index{};
													if (auto scope_type_it = getTypesByNameMap().find(
															StringTable::getOrInternStringHandle(struct_ctx.struct_name));
														scope_type_it != getTypesByNameMap().end()) {
														struct_type_index = scope_type_it->second->type_index_;
													}
													return CurrentStructMemberTemplateContext{
														struct_ctx.struct_name,
														struct_type_index,
														matching_decl};
												}
											}

											return std::nullopt;
										};

									const std::optional<CurrentStructMemberTemplateContext>
										current_struct_member_template_context =
											findCurrentStructMemberTemplateContext();
									auto buildCurrentStructMemberTemplateDeferredRecord =
										[&]() -> std::optional<
											TypeInfo::DependentQualifiedNameRecord> {
											if (!current_struct_member_template_context.has_value()) {
												return std::nullopt;
											}
											ExpressionDependentMemberSegmentInfo member_segment;
											member_segment.name = identifier_token.handle();
											member_segment.template_args =
												toTemplateArgInfoList(
													*effective_template_args);
											const std::array<
												ExpressionDependentMemberSegmentInfo,
												1> member_segments{
												member_segment};
											return makeExpressionDependentQualifiedNameRecord(
												StringTable::getOrInternStringHandle(
													current_struct_member_template_context
														->struct_name),
												current_struct_member_template_context
													->struct_type_index,
												TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation,
												{},
												std::span<
													const ExpressionDependentMemberSegmentInfo>(
													member_segments.data(),
													member_segments.size()));
										};
									const std::optional<
										TypeInfo::DependentQualifiedNameRecord>
										current_struct_member_template_deferred_record =
											buildCurrentStructMemberTemplateDeferredRecord();

									// Skip template instantiation in extern "C" contexts - C has no templates
					std::optional<ASTNode> instantiated_func;
					const size_t diagnostics_before_instantiation =
						context_.diagnostics().diagnostics().size();
					bool resolved_as_struct_member = false;
									bool defer_struct_member_template_instantiation = false;
									if (current_linkage_ != Linkage::C && !has_dependent_template_args) {
										auto should_defer_current_struct_member_template_instantiation =
											[&](std::string_view struct_name, TypeIndex struct_type_index) -> bool {
											if (struct_name.empty()) {
												return false;
											}
											if (const TypeInfo* owner_type_info = tryGetTypeInfo(struct_type_index);
												owner_type_info != nullptr && owner_type_info->isTemplateInstantiation()) {
												return false;
											}
											if (current_function_ != nullptr && current_function_->has_outer_template_bindings()) {
												return false;
											}
											return isTemplateBodyWithActiveParameters();
										};

										if (current_struct_member_template_context.has_value()) {
											const CurrentStructMemberTemplateContext& member_template_context =
												*current_struct_member_template_context;
											if (should_defer_current_struct_member_template_instantiation(
													member_template_context.struct_name,
													member_template_context.struct_type_index)) {
												defer_struct_member_template_instantiation = true;
											} else {
												const std::span<const TypeSpecifierNode> explicit_arg_types_view(arg_types.data(), arg_types.size());
												FlashCpp::ScopedState guard_explicit_call_arg_types(current_explicit_call_arg_types_);
												if (!arg_types.empty()) {
													current_explicit_call_arg_types_ = &explicit_arg_types_view;
												}
												FlashCpp::ScopedState guard_explicit_member_token(current_explicit_member_token_);
												current_explicit_member_token_ = &identifier_token;
												instantiated_func =
													try_instantiate_member_function_template_explicit(member_template_context.struct_name, identifier_token.value(),
														*effective_template_args, std::nullopt);
											}
										}
										resolved_as_struct_member =
											instantiated_func.has_value();
										if (!resolved_as_struct_member && !defer_struct_member_template_instantiation) {
											instantiated_func = try_instantiate_template_explicit(identifier_token.value(), *effective_template_args, arg_types);
										}
									}
									if (instantiated_func.has_value()) {
										// Check if the function is deleted
										const FunctionDeclarationNode* func_check = get_function_decl_node(*instantiated_func);
										if (func_check && func_check->is_deleted()) {
											if (has_deferred_call_args) {
												return make_late_dependent_call_result();
											}
											const std::string message = "Call to deleted function '" + std::string(identifier_token.value()) + "'";
											context_.diagnostics().report(
												DiagnosticId::DeletedFunctionCall,
												DiagnosticSeverity::Error,
												lexer_.getSourceLocation(identifier_token),
												message,
												{});
											return ParseResult::error(message, identifier_token);
										}
										if (const FunctionDeclarationNode* func_decl =
												get_function_decl_node(*instantiated_func);
											func_decl != nullptr) {
											if (auto default_args_error = appendMissingDefaultArguments(*func_decl); default_args_error.has_value()) {
												return *default_args_error;
											}
										}
										// Successfully instantiated template
										const DeclarationNode* decl_ptr = getDeclarationNode(*instantiated_func);
										if (!decl_ptr) {
											return ParseResult::error("Invalid template instantiation", identifier_token);
										}
										result = emplace_node<ExpressionNode>(makeCallExprFromNode(*instantiated_func, std::move(args), identifier_token));
										if (explicit_template_arg_nodes.empty()) {
											explicit_template_arg_nodes = materializeTemplateArgumentNodes(*effective_template_args, identifier_token);
										} else {
											syncTemplateArgumentNodeMetadata(explicit_template_arg_nodes, *effective_template_args);
										}
										if (!explicit_template_arg_nodes.empty()) {
											setCallTemplateArguments(result->as<ExpressionNode>(), std::move(explicit_template_arg_nodes));
										}
										std::optional<std::string_view> qualified_name_override;
										if (resolved_as_struct_member) {
											std::string_view struct_name_for_qual;
											if (!member_function_context_stack_.empty()) {
												struct_name_for_qual =
													StringTable::getStringView(member_function_context_stack_.back().struct_name);
											} else if (!struct_parsing_context_stack_.empty()) {
												struct_name_for_qual =
													struct_parsing_context_stack_.back().struct_name;
											}
											qualified_name_override =
												tryBuildQualifiedCallNameOverride(
													struct_name_for_qual,
													identifier_token.value());
										}

										if (const FunctionDeclarationNode* func_decl =
												get_function_decl_node(*instantiated_func);
											func_decl != nullptr) {
											attachResolvedOrdinaryDirectCallMetadata(
												result->as<ExpressionNode>(),
												current_template_definition_lookup_context_,
												identifier_token,
												arg_types,
												false,
												*func_decl,
												true,
												true,
												qualified_name_override);
										}
										maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
											result->as<ExpressionNode>(),
											identifier_token,
											has_deferred_call_args,
											current_template_definition_lookup_context_,
											true,
											*instantiated_func);
									} else if (has_dependent_template_args || defer_struct_member_template_instantiation) {
										// Template arguments are dependent - this is a template-dependent expression
										// Create a CallExprNode with a placeholder declaration that will be resolved during template instantiation
										// IMPORTANT: We must create a call expression (not just IdentifierNode) to preserve the information
										// that this is a function call with template arguments. This is needed for non-type template arguments
										// like: bool_constant<test_func<T>()> where the function call result is used as a constant expression.
										FLASH_LOG(Templates, Trace, "Creating dependent call expression for call to '", identifier_token.value(), "'");

										// Create a placeholder declaration for the dependent function call
										TypeSpecifierNode placeholder_type(TypeCategory::Auto, TypeQualifier::None, get_type_size_bits(TypeCategory::Auto), identifier_token, CVQualifier::None);
										if (current_struct_member_template_context.has_value()) {
											placeholder_type =
												current_struct_member_template_context
													->member_template_decl
													->decl_node()
													.type_specifier_node();
										} else if (const std::vector<ASTNode>* template_overloads = gTemplateRegistry.lookupAllTemplates(identifier_token.value())) {
											for (const ASTNode& template_overload : *template_overloads) {
												const FunctionDeclarationNode* function_decl = get_function_decl_node(template_overload);
												if (!function_decl) {
													continue;
												}
												placeholder_type = function_decl->decl_node().type_specifier_node();
												break;
											}
										}
										auto type_node = emplace_node<TypeSpecifierNode>(placeholder_type);
										auto placeholder_decl = emplace_node<DeclarationNode>(type_node, identifier_token);
										const DeclarationNode& decl_ref = placeholder_decl.as<DeclarationNode>();

										// Create the call expression with the placeholder
										result = emplace_node<ExpressionNode>(makeDirectCallExpr(decl_ref, std::move(args), identifier_token));
										setCallParserReturnTypeHint(
											result->as<ExpressionNode>(),
											placeholder_type);

										// Store the template arguments in the call expression for later resolution
										if (explicit_template_arg_nodes.empty() && effective_template_args.has_value()) {
											explicit_template_arg_nodes = materializeTemplateArgumentNodes(*effective_template_args, identifier_token);
										} else if (effective_template_args.has_value()) {
											syncTemplateArgumentNodeMetadata(explicit_template_arg_nodes, *effective_template_args);
										}
										if (!explicit_template_arg_nodes.empty()) {
											setCallTemplateArguments(result->as<ExpressionNode>(), std::move(explicit_template_arg_nodes));
										}
										if (current_struct_member_template_context.has_value()) {
											setCallQualifiedName(
												result->as<ExpressionNode>(),
												StringBuilder()
													.append(
														current_struct_member_template_context
															->struct_name)
													.append("::")
													.append(identifier_token.value())
													.commit());
										}
										if (current_struct_member_template_deferred_record
												.has_value()) {
											setCallDependentQualifiedLookupRecord(
												result->as<ExpressionNode>(),
												*current_struct_member_template_deferred_record);
										}
					} else {
						const std::string message = "No matching template for call to '" + std::string(identifier_token.value()) + "'";
						if (context_.diagnostics().diagnostics().size() == diagnostics_before_instantiation) {
							context_.diagnostics().report(
								DiagnosticId::NoViableFunctionCall,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(identifier_token),
								message,
								{});
						}
						return ParseResult::error(message, identifier_token);
									}
								} else {
									// No explicit template arguments - try overload resolution first
									if (has_deferred_call_args && all_overloads.size() > 1) {
										// Retain the definition-time ordinary lookup set and rerank it
										// after substitution provides the concrete argument types.
										return make_late_dependent_call_result();
									}
									FLASH_LOG(Parser, Debug, "Function call to '", identifier_token.value(), "': found ", all_overloads.size(), " overload(s), ", arg_types.size(), " argument(s)");
									for (size_t i = 0; i < arg_types.size(); ++i) {
										const auto& arg = arg_types[i];
										FLASH_LOG(Parser, Debug, "  Arg[", i, "]: type=", (int)arg.type(), ", is_ref=", arg.is_reference(), ", is_rvalue_ref=", arg.is_rvalue_reference(), ", is_lvalue_ref=", arg.is_lvalue_reference(), ", is_ptr=", arg.is_pointer(), ", ptr_depth=", arg.runtime_pointer_depth());
									}
									// ADL per C++20 [basic.lookup.argdep]: augment candidate set with
									// functions from associated namespaces of the argument types.
									// Suppressed only when ordinary lookup found a blocking non-function decl
									// (variable, struct, or enum declaration) — same rule as the early path.
									// Use lookup_adl_only (not lookup_adl) since lookup_all already searched
									// namespace_symbols_; this avoids duplicate candidates and false ambiguity.
									if (!arg_types.empty()) {
										auto is_adl_blocking_late = [](const ASTNode& n) -> bool {
											return !n.is<FunctionDeclarationNode>() &&
												   (n.is<VariableDeclarationNode>() || n.is<StructDeclarationNode>() ||
													n.is<EnumDeclarationNode>());
										};
										if (!std::any_of(all_overloads.begin(), all_overloads.end(), is_adl_blocking_late)) {
											auto adl_candidates = gSymbolTable.lookup_adl_only(
												identifier_token.value(), arg_types);
											all_overloads.insert(all_overloads.end(),
																 adl_candidates.begin(), adl_candidates.end());
										}
									}
									if (all_overloads.empty()) {
										// No overloads found - try template instantiation (skip in extern "C" - C has no templates)
										std::optional<ASTNode> instantiated_func;
										if (current_linkage_ != Linkage::C) {
											instantiated_func = try_instantiate_template(identifier_token.value(), arg_types);
											if (!instantiated_func.has_value()) {
												instantiated_func = tryInstantiateAdlTemplateCandidates(
													identifier_token.handle(),
													true,
													arg_types,
													all_overloads);
											}
										}
										if (instantiated_func.has_value()) {
											// Check if the function is deleted
											const FunctionDeclarationNode* func_check = get_function_decl_node(*instantiated_func);
											if (func_check && func_check->is_deleted()) {
												if (has_deferred_call_args) {
													return make_late_dependent_call_result();
												}
												const std::string message = "Call to deleted function '" + std::string(identifier_token.value()) + "'";
												context_.diagnostics().report(
													DiagnosticId::DeletedFunctionCall,
													DiagnosticSeverity::Error,
													lexer_.getSourceLocation(identifier_token),
													message,
													{});
												return ParseResult::error(message, identifier_token);
											}
											if (const FunctionDeclarationNode* func_decl =
													get_function_decl_node(*instantiated_func);
												func_decl != nullptr) {
												if (auto default_args_error = appendMissingDefaultArguments(*func_decl); default_args_error.has_value()) {
													return *default_args_error;
												}
											}
											// Successfully instantiated template
											const DeclarationNode* decl_ptr = getDeclarationNode(*instantiated_func);
											if (!decl_ptr) {
												return ParseResult::error("Invalid template instantiation", identifier_token);
											}
											result = emplace_node<ExpressionNode>(makeCallExprFromNode(*instantiated_func, std::move(args), identifier_token));

											if (const FunctionDeclarationNode* func_decl =
													get_function_decl_node(*instantiated_func);
												func_decl != nullptr) {
												attachResolvedOrdinaryDirectCallMetadata(
													result->as<ExpressionNode>(),
													current_template_definition_lookup_context_,
													identifier_token,
													arg_types,
													false,
													*func_decl,
													true,
													true);
											}
											maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
												result->as<ExpressionNode>(),
												identifier_token,
												has_deferred_call_args,
												current_template_definition_lookup_context_,
												true,
												*instantiated_func);
									} else {
										if (has_deferred_call_args) {
											return make_late_dependent_call_result();
										}
										// In SFINAE context (e.g., requires expression), function lookup failure
										// means the constraint is not satisfied - not an error
										if (!isHardUseLikeInstantiationMode()) {
											// Create a placeholder node to indicate failed lookup
												// The requires expression will treat this as "constraint not satisfied"
												result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
											} else {
											const std::string message = std::string(StringBuilder()
												.append("No matching function for call to '")
												.append(identifier_token.value())
												.append("'")
												.commit());
											context_.diagnostics().report(
												DiagnosticId::NoViableFunctionCall,
												DiagnosticSeverity::Error,
												lexer_.getSourceLocation(identifier_token),
												message,
												{});
											return ParseResult::error(message, identifier_token);
											}
										}
									} else {
										// Have overloads - do overload resolution
										const auto build_argument_conversion = [this](
											const TypeSpecifierNode& argument_type,
											const TypeSpecifierNode& parameter_type,
											const ASTNode* argument_node) {
											if (isMemberFunctionPointerType(parameter_type) &&
												argument_node != nullptr &&
												isAddressOfQualifiedIdentifierExpression(*argument_node)) {
												return buildQualifiedMemberFunctionAddressArgumentConversion(
													*this,
													parameter_type,
													argument_node);
											}
											if (argument_type.category() == TypeCategory::Invalid) {
												const TemplateFunctionDeclarationNode* selected_template = nullptr;
												if (std::optional<ArgumentConversionInfo> function_address =
														tryBuildFreeFunctionTemplateAddressArgumentConversion(
															parameter_type,
															argument_node,
															selected_template);
													function_address.has_value()) {
													return *function_address;
												}
											}
											return semanticAnalysis().buildCallArgumentConversion(argument_type, parameter_type, argument_node);
										};
										auto resolution_result =
											resolve_overload_with_argument_nodes_using_conversion(
												all_overloads,
												arg_types,
												args,
												build_argument_conversion);

										FLASH_LOG(Parser, Debug, "Overload resolution result: has_match=", resolution_result.has_match, ", is_ambiguous=", resolution_result.is_ambiguous);

										if (resolution_result.is_ambiguous) {
											const std::string message = std::string(StringBuilder()
												.append("Ambiguous call to overloaded function '")
												.append(identifier_token.value())
												.append("'")
												.commit());
											context_.diagnostics().report(
												DiagnosticId::AmbiguousFunctionCall,
												DiagnosticSeverity::Error,
												lexer_.getSourceLocation(identifier_token),
												message,
												{});
											return ParseResult::error(message, identifier_token);
										} else if (!resolution_result.has_match) {
											if (auto synthetic_builtin = try_synthesize_atomic_builtin_overload(identifier_token.value(), arg_types, identifier_token); synthetic_builtin.has_value()) {
												const DeclarationNode* decl_ptr = getDeclarationNode(*synthetic_builtin);
												if (!decl_ptr) {
													return ParseResult::error("Invalid atomic builtin declaration", identifier_token);
												}
												result = emplace_node<ExpressionNode>(makeDirectCallExpr(*decl_ptr, std::move(args), identifier_token));
												return ParseResult::success(*result);
											}
											// No matching regular function found - try template instantiation with deduction (skip in extern "C" - C has no templates)
											std::optional<ASTNode> instantiated_func;
											if (current_linkage_ != Linkage::C) {
												instantiated_func = try_instantiate_template(identifier_token.value(), arg_types);
												if (!instantiated_func.has_value()) {
													instantiated_func = tryInstantiateAdlTemplateCandidates(
														identifier_token.handle(),
														true,
														arg_types,
														all_overloads);
												}
											}
											if (instantiated_func.has_value()) {
												// Check if the function is deleted
												const FunctionDeclarationNode* func_check = get_function_decl_node(*instantiated_func);
												if (func_check && func_check->is_deleted()) {
													if (has_deferred_call_args) {
														return make_late_dependent_call_result();
													}
													const std::string message = "Call to deleted function '" + std::string(identifier_token.value()) + "'";
													context_.diagnostics().report(
														DiagnosticId::DeletedFunctionCall,
														DiagnosticSeverity::Error,
														lexer_.getSourceLocation(identifier_token),
														message,
														{});
													return ParseResult::error(message, identifier_token);
												}
												// Successfully instantiated template
												const DeclarationNode* decl_ptr = getDeclarationNode(*instantiated_func);
												if (!decl_ptr) {
													return ParseResult::error("Invalid template instantiation", identifier_token);
												}
												result = emplace_node<ExpressionNode>(makeCallExprFromNode(*instantiated_func, std::move(args), identifier_token));

												if (const FunctionDeclarationNode* func_decl =
														get_function_decl_node(*instantiated_func);
													func_decl != nullptr) {
													attachResolvedOrdinaryDirectCallMetadata(
														result->as<ExpressionNode>(),
														current_template_definition_lookup_context_,
														identifier_token,
														arg_types,
														false,
														*func_decl,
														true,
														true);
												}
												maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
													result->as<ExpressionNode>(),
													identifier_token,
													has_deferred_call_args,
													current_template_definition_lookup_context_,
													true,
													*instantiated_func);
										} else {
											if (has_deferred_call_args) {
												return make_late_dependent_call_result();
											}
											// In SFINAE context (e.g., requires expression), function lookup failure
											// means the constraint is not satisfied - not an error
											if (!isHardUseLikeInstantiationMode()) {
												// Create a placeholder node to indicate failed lookup
													result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
												} else {
											const std::string message = std::string(StringBuilder()
												.append("No matching function for call to '")
												.append(identifier_token.value())
												.append("'")
												.commit());
											context_.diagnostics().report(
												DiagnosticId::NoViableFunctionCall,
												DiagnosticSeverity::Error,
												lexer_.getSourceLocation(identifier_token),
												message,
												{});
											return ParseResult::error(message, identifier_token);
												}
											}
										} else {
											// Get the selected overload
											std::optional<ASTNode> materialized_selected_overload;
											const ASTNode* selected_overload =
												resolution_result.selected_overload;
											if (selected_overload->is<TemplateFunctionDeclarationNode>()) {
												if (current_linkage_ != Linkage::C) {
													materialized_selected_overload =
														try_instantiate_template(
															identifier_token.value(),
															arg_types);
													if (!materialized_selected_overload.has_value()) {
														materialized_selected_overload =
															tryInstantiateAdlTemplateCandidates(
																identifier_token.handle(),
																true,
																arg_types,
																all_overloads);
													}
												}
												if (!materialized_selected_overload.has_value()) {
									const std::string message = std::string(StringBuilder()
										.append("No matching function for call to '")
										.append(identifier_token.value())
										.append("'")
										.commit());
									context_.diagnostics().report(
										DiagnosticId::NoViableFunctionCall,
										DiagnosticSeverity::Error,
										lexer_.getSourceLocation(identifier_token),
										message,
										{});
									return ParseResult::error(message, identifier_token);
												}
												selected_overload =
													&*materialized_selected_overload;
											}
											const DeclarationNode* decl_ptr =
												getDeclarationNode(*selected_overload);
											if (!decl_ptr) {
												return ParseResult::error("Invalid function declaration", identifier_token);
											}

											// Fill in default arguments for missing parameters
											if (const FunctionDeclarationNode* func_decl =
													get_function_decl_node(*selected_overload);
												func_decl != nullptr) {
												if (auto err = appendMissingDefaultArguments(*func_decl); err.has_value()) {
													return *err;
												}
												if (!tryMaterializeSelectedFreeFunctionTemplateAddresses(
														*this,
														*func_decl,
														args)) {
													const std::string message =
														"Failed to materialize selected function-template address";
													context_.diagnostics().report(
														DiagnosticId::NoViableFunctionCall,
														DiagnosticSeverity::Error,
														lexer_.getSourceLocation(identifier_token),
														message,
														{});
													return ParseResult::error(message, identifier_token);
												}
											}

											result = emplace_node<ExpressionNode>(
												makeCallExprFromNode(
													*selected_overload,
													std::move(args),
													identifier_token));

											// If the function has a pre-computed mangled name, set it on the call expression
											// This is important for functions in namespaces accessed via using directives
											if (const FunctionDeclarationNode* func_decl =
													get_function_decl_node(*selected_overload);
												func_decl != nullptr) {
												attachResolvedOrdinaryDirectCallMetadata(
													result->as<ExpressionNode>(),
													current_template_definition_lookup_context_,
													identifier_token,
													arg_types,
													has_deferred_call_args,
													*func_decl,
													true,
													true);
											}
											maybeAttachDependentUnqualifiedLookupRecordFromResolvedDecl(
												result->as<ExpressionNode>(),
												identifier_token,
												has_deferred_call_args,
												current_template_definition_lookup_context_,
												true,
												*selected_overload);
										}
									}
								}
							}
						}
					}
				}

			} else {
				// Regular identifier
				// Additional type checking and verification logic can be performed here using identifierType

				// During deferred template body replay, identifierType may be set to
				// TemplateParameterReferenceNode(N) while template_param_substitutions_ has the actual
				// concrete value/identity payload. Reuse the normal substitution path so
				// pointer/reference/function-pointer NTTPs materialize consistently.
				bool applied_nttp_subst = false;
				if (identifierType && identifierType->is<TemplateParameterReferenceNode>() &&
					!template_param_substitutions_.empty()) {
					const TemplateParameterReferenceNode& tpref = identifierType->as<TemplateParameterReferenceNode>();
					const StringHandle target_param_name = tpref.param_name();
					applied_nttp_subst = trySubstituteValueTemplateParameterExpression(
						target_param_name,
						identifier_token,
						result);
				}

				if (!applied_nttp_subst) {
					result = emplace_node<ExpressionNode>(createBoundIdentifier(identifier_token));
				}
			}
		}
	} else if (current_token_.type() == Token::Type::ErrorLiteral) {
		reportNumericLiteralAnomaly(
			context_.diagnostics(),
			current_token_,
			lexer_.getSourceLocation(current_token_));
		return ParseResult::error("Expected numeric literal", current_token_);
	} else if (current_token_.type() == Token::Type::Literal) {
		auto literal_type = get_numeric_literal_type(current_token_.value());
		if (!literal_type) {
			return ParseResult::error("Expected numeric literal", current_token_);
		}
		result = emplace_node<ExpressionNode>(NumericLiteralNode(current_token_, literal_type->value, literal_type->type, literal_type->typeQualifier, literal_type->sizeInBits));
		advance();
	} else if (current_token_.type() == Token::Type::StringLiteral) {
		// Handle adjacent string literal concatenation
		// C++ allows "Hello " "World" to be concatenated into "Hello World"
		Token first_string = current_token_;
		std::string concatenated_value(first_string.value());
		advance();

		// Check for adjacent string literals
		while (peek().is_string_literal()) {
			Token next_string = peek_info();
			// Remove quotes from both strings and concatenate
			// First string: remove trailing quote
			// Next string: remove leading quote
			std::string_view first_content = concatenated_value;
			if (first_content.size() >= 2 && first_content.back() == '"') {
				first_content.remove_suffix(1);
			}
			std::string_view next_content = next_string.value();
			if (next_content.size() >= 2 && next_content.front() == '"') {
				next_content.remove_prefix(1);
			}

			// Concatenate: first_content (without trailing ") + next_content (without leading ")
			concatenated_value = std::string(first_content) + std::string(next_content);
			advance();
		}

		// Store the concatenated string in CompileContext so it persists
		std::string_view persistent_string = context_.storeFunctionNameLiteral(concatenated_value);
		Token concatenated_token(Token::Type::StringLiteral,
								 persistent_string,
								 first_string.line(),
								 first_string.column(),
								 first_string.file_index());

		result = emplace_node<ExpressionNode>(StringLiteralNode(concatenated_token));

		// Check for user-defined literal suffix: "hello"_suffix or "hello"sv
		if (peek_info().type() == Token::Type::Identifier) {
			std::string_view suffix = peek_info().value();
			// UDL suffixes start with _ (user-defined) or are standard (sv, s, etc.)
			if (suffix.size() > 0 && (suffix[0] == '_' || suffix == "sv" || suffix == "s")) {
				// Save position before consuming suffix in case the operator is not found
				SaveHandle pre_suffix_pos = save_token_position();
				Token suffix_token = peek_info();
				advance(); // consume suffix

				// Build the operator name: operator""_suffix
				std::string_view operator_name = StringBuilder().append("operator\"\""sv).append(suffix).commit();

				// Look up the UDL operator in the symbol table
				auto udl_lookup = gSymbolTable.lookup(operator_name);
				if (udl_lookup.has_value() && udl_lookup->is<FunctionDeclarationNode>()) {
					FunctionDeclarationNode& func_decl = udl_lookup->as<FunctionDeclarationNode>();

					// Build arguments: the string literal and its length
					ChunkedVector<ASTNode> args;
					args.push_back(*result);	 // string literal

					// Calculate string length (excluding quotes)
					std::string_view str_val = persistent_string;
					size_t str_len = 0;
					if (str_val.size() >= 2) {
						str_len = str_val.size() - 2;  // Remove opening and closing quotes
					}

					// Create a NumericLiteralNode for the length
					std::string_view len_placeholder_sv = "0";
					Token len_token(Token::Type::Literal, len_placeholder_sv, suffix_token.line(), suffix_token.column(), suffix_token.file_index());
					auto len_node = emplace_node<ExpressionNode>(
						NumericLiteralNode(len_token, static_cast<unsigned long long>(str_len), TypeCategory::UnsignedLong, TypeQualifier::None, 64));
					args.push_back(len_node);

					result = emplace_node<ExpressionNode>(
						makeResolvedCallExpr(func_decl, std::move(args), suffix_token));

					std::vector<TypeSpecifierNode> udl_arg_types;
					udl_arg_types.reserve(2);
					for (const ASTNode& arg :
						 std::get<CallExprNode>(result->as<ExpressionNode>()).arguments()) {
						appendFunctionCallArgType(arg, &udl_arg_types);
					}
					Token operator_name_token(
						Token::Type::Identifier,
						operator_name,
						suffix_token.line(),
						suffix_token.column(),
						suffix_token.file_index());
					attachResolvedOrdinaryDirectCallMetadata(
						result->as<ExpressionNode>(),
						current_template_definition_lookup_context_,
						operator_name_token,
						udl_arg_types,
						false,
						func_decl,
						true,
						false);
				} else {
					// Operator not found - restore position so suffix token is not lost
					restore_token_position(pre_suffix_pos);
				}
			}
		}
	} else if (current_token_.type() == Token::Type::CharacterLiteral) {
		// Parse character literal and convert to numeric value
		std::string_view value = current_token_.value();

		const size_t char_offset = FlashCpp::getLiteralEncodingPrefixLength(value) + 1;
		const TypeCategory char_type = FlashCpp::getLiteralElementType(value);
		const int char_size_bits = static_cast<int>(get_type_size_bits(char_type));

		// Minimum size check: prefix + quote + char + quote
		if (value.size() < char_offset + 2) {
			return ParseResult::error("Invalid character literal", current_token_);
		}

		uint32_t char_value = 0;	 // Use uint32_t for wide chars
		if (value[char_offset] == '\\') {
			// Escape sequence
			if (value.size() < char_offset + 3) {
				return ParseResult::error("Invalid escape sequence in character literal", current_token_);
			}
			char escape_char = value[char_offset + 1];
			switch (escape_char) {
			case 'n':
				char_value = '\n';
				break;
			case 't':
				char_value = '\t';
				break;
			case 'r':
				char_value = '\r';
				break;
			case '0':
				char_value = '\0';
				break;
			case '\\':
				char_value = '\\';
				break;
			case '\'':
				char_value = '\'';
				break;
			case '"':
				char_value = '"';
				break;
			default:
				return ParseResult::error("Unknown escape sequence in character literal", current_token_);
			}
		} else {
			// Single character
			char_value = static_cast<unsigned char>(value[char_offset]);
		}

		// Create a numeric literal node with the character's value
		result = emplace_node<ExpressionNode>(NumericLiteralNode(current_token_,
																 static_cast<unsigned long long>(char_value),
																 char_type, TypeQualifier::None, char_size_bits));
		advance();
	} else if (current_token_.type() == Token::Type::Keyword &&
			   (current_token_.value() == "true"sv || current_token_.value() == "false"sv)) {
		// Handle bool literals
		bool value = (current_token_.value() == "true");
		result = emplace_node<ExpressionNode>(BoolLiteralNode(current_token_, value));
		advance();
	} else if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "nullptr"sv) {
		// Handle nullptr literal as std::nullptr_t. The value still lowers as zero,
		// but overload resolution must not see it as an int literal.
		result = emplace_node<ExpressionNode>(NumericLiteralNode(current_token_,
																 0ULL, TypeCategory::Nullptr, TypeQualifier::None, 64));
		advance();
	} else if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "this"sv) {
		// Handle 'this' keyword - represents a pointer to the current object
		// Only valid inside member functions. During member declaration parsing the
		// member-function context stack is not pushed yet, but the struct context is.
		if (member_function_context_stack_.empty() && struct_parsing_context_stack_.empty()) {
			return ParseResult::error("'this' can only be used inside a member function", current_token_);
		}

		Token this_token = current_token_;
		advance();

		// Create an identifier node for 'this'
		result = emplace_node<ExpressionNode>(IdentifierNode(this_token));
	} else if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == "{") {
		// Handle braced initializer in expression context
		// Examples:
		//   return { .a = 5 };  // Aggregate initialization with return type
		//   func({})            // Braced initializer as function argument (type inferred from parameter)

		// Check if we're parsing a function argument by looking at the expression context
		// In a function call argument, braced initializers are valid and their type is inferred
		// from the function parameter type. Since we're doing a single-pass parser and we might
		// not have resolved the function yet, we just accept it as a placeholder.

		// For now, if we don't have a current_function_ context (which means we're not in a
		// return statement), just parse it as an empty braced initializer placeholder.
		// This handles cases like: decltype(func({})) in template default parameters
		if (!current_function_) {
			Token brace_token = current_token_;
			advance(); // consume '{'

			// Skip the contents of the braced initializer
			// We need to match braces to find the closing '}'
			int brace_depth = 1;
			while (brace_depth > 0 && !current_token_.kind().is_eof()) {
				if (current_token_.value() == "{") {
					brace_depth++;
				} else if (current_token_.value() == "}") {
					brace_depth--;
				}
				if (brace_depth > 0) {
					advance();
				}
			}

			if (current_token_.value() != "}") {
				return ParseResult::error("Expected '}' to close braced initializer", current_token_);
			}
			advance(); // consume '}'

			// Create a placeholder literal node - the type will be inferred from context
			// (e.g., function parameter type, variable declaration type, etc.)
			// The actual value doesn't matter, only that it represents a braced initializer
			NumericLiteralValue val = static_cast<unsigned long long>(0);
			result = emplace_node<ExpressionNode>(NumericLiteralNode(brace_token, val, TypeCategory::Int, TypeQualifier::None, 32));
			return ParseResult::success(*result);
		}

		// We're in a function body (current_function_ is set)
		// Get the return type from the current function
		const DeclarationNode& func_decl = current_function_->decl_node();
		const ASTNode& return_type_node = func_decl.type_node();

		if (!return_type_node.is<TypeSpecifierNode>()) {
			return ParseResult::error("Cannot determine return type for braced initializer", current_token_);
		}

		const TypeSpecifierNode& return_type = return_type_node.as<TypeSpecifierNode>();

		// Parse the braced initializer with the return type
		ParseResult init_result = parse_brace_initializer(return_type);
		if (init_result.is_error()) {
			return init_result;
		}

		if (!init_result.node().has_value()) {
			return ParseResult::error("Expected initializer expression", current_token_);
		}

		// For scalar types, parse_brace_initializer already returns an expression
		// Just return it directly
		return init_result;
	} else if (consume("("_tok)) {
		// Could be either:
		// 1. C-style cast: (Type)expression
		// 2. Parenthesized expression: (expression)
		// 3. C++17 Fold expression: (...op pack), (pack op...), (init op...op pack), (pack op...op init)

		// Check for fold expression patterns
		SaveHandle fold_check_pos = save_token_position();
		bool is_fold = false;
		auto is_fold_operator = [this]() {
			if (peek() == ","_tok) {
				return true;
			}
			if (!peek().is_operator()) {
				return false;
			}
			return isFoldOperatorToken(peek_info().value());
		};

		// Pattern 1: Unary left fold: (... op pack) or (... op complex_expr)
		if (peek() == "..."_tok) {
			advance(); // consume ...

			// Next should be an operator
			if (is_fold_operator()) {
				std::string_view fold_op = peek_info().value();
				Token op_token = peek_info();
				advance(); // consume operator

				// Next is either a simple pack identifier or a complex cast-expression.
				// Try bare-identifier first as a fast path; if the identifier is followed by
				// anything other than ')' (e.g. template args: is_same_v<T,Ts>), fall through
				// to the complex expression path.
				SaveHandle after_op_pos = save_token_position();
				if (peek().is_identifier()) {
					std::string_view pack_name = peek_info().value();
					advance(); // consume pack name

					if (consume(")"_tok)) {
						// Valid unary left fold: (... op bare_pack)
						discard_saved_token(fold_check_pos);
						discard_saved_token(after_op_pos);
						result = emplace_node<ExpressionNode>(
							FoldExpressionNode(pack_name, fold_op,
											   FoldExpressionNode::Direction::Left, op_token));
						is_fold = true;
					}
				}
				// Complex pack expression: (... op expr) where expr is a template call or other
				// non-bare-identifier expression. e.g. (... || is_same_v<T, Ts>) or (... && (x > 0))
				// [expr.prim.fold]: valid unary left fold per C++17/20 standard.
				if (!is_fold) {
					restore_token_position(after_op_pos);
					ParseResult complex_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (!complex_result.is_error() && complex_result.node().has_value() && consume(")"_tok)) {
						discard_saved_token(fold_check_pos);
						result = emplace_node<ExpressionNode>(
							FoldExpressionNode(*complex_result.node(), fold_op,
											   FoldExpressionNode::Direction::Left, op_token));
						is_fold = true;
					}
				}
			}
		}

		if (!is_fold) {
			restore_token_position(fold_check_pos);

			// Pattern 2 & 4: Check if starts with identifier (could be pack or init)
			if (peek().is_identifier()) {
				std::string_view first_id = peek_info().value();
				advance(); // consume identifier

				// Check what follows
				if (is_fold_operator()) {
					std::string_view fold_op = peek_info().value();
					Token op_token = peek_info();
					advance(); // consume operator

					// Check for ... (fold expression)
					if (peek() == "..."_tok) {
						advance(); // consume ...

						// Check if binary fold or unary right fold
						if (is_fold_operator() &&
							peek_info().value() == fold_op) {
							// Binary fold: (X op ... op Y)
							// Need to determine direction: if first_id is a pack parameter, it's
							// a binary right fold (pack op ... op init). If first_id is NOT a pack
							// but Y is, it's a binary left fold (init op ... op pack).
							SaveHandle binary_pos = save_token_position();
							advance(); // consume second operator

							// Check if second operand is a simple identifier (potential pack name)
							if (peek().is_identifier()) {
								std::string_view second_id = peek_info().value();
								SaveHandle after_second = save_token_position();
								advance(); // consume second identifier

								if (peek() == ")"_tok) {
									advance(); // consume )

									// Determine direction by checking which identifier is a pack
									bool first_is_pack = get_pack_size(first_id).has_value();
									bool second_is_pack = get_pack_size(second_id).has_value();

									if (second_is_pack && !first_is_pack) {
										// Binary left fold: (init op ... op pack)
										Token init_token(Token::Type::Identifier, first_id, 0, 0, 0);
										ASTNode init_expr = emplace_node<ExpressionNode>(createBoundIdentifier(init_token));
										discard_saved_token(fold_check_pos);
										discard_saved_token(binary_pos);
										discard_saved_token(after_second);
										result = emplace_node<ExpressionNode>(
											FoldExpressionNode(second_id, fold_op,
															   FoldExpressionNode::Direction::Left, init_expr, op_token));
										is_fold = true;
									} else if (first_is_pack && !second_is_pack) {
										// Binary right fold: (pack op ... op init)
										Token init_token(Token::Type::Identifier, second_id, 0, 0, 0);
										ASTNode init_expr = emplace_node<ExpressionNode>(createBoundIdentifier(init_token));
										discard_saved_token(fold_check_pos);
										discard_saved_token(binary_pos);
										discard_saved_token(after_second);
										result = emplace_node<ExpressionNode>(
											FoldExpressionNode(first_id, fold_op,
															   FoldExpressionNode::Direction::Right, init_expr, op_token));
										is_fold = true;
									} else {
										// Neither or both identifiers recognized as packs in pack_param_info_.
										// This can happen for template parameter packs (e.g., Ns...) which are
										// tracked differently. Don't guess direction here — restore position and
										// let Pattern 3 (complex-expression binary left fold) or the complex-
										// expression fallback below handle it correctly.
										restore_token_position(after_second);
									}
								} else {
									restore_token_position(after_second);
								}
							}

							if (!is_fold) {
								// Second operand is a complex expression - parse it
								restore_token_position(binary_pos);
								advance(); // consume second operator again

								ParseResult init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
								if (!init_result.is_error() && init_result.node().has_value() &&
									consume(")"_tok)) {
									discard_saved_token(fold_check_pos);
									result = emplace_node<ExpressionNode>(
										FoldExpressionNode(first_id, fold_op,
														   FoldExpressionNode::Direction::Right, *init_result.node(), op_token));
									is_fold = true;
								}
							}
						} else if (consume(")"_tok)) {
							// Unary right fold: (pack op ...)
							discard_saved_token(fold_check_pos);
							result = emplace_node<ExpressionNode>(
								FoldExpressionNode(first_id, fold_op,
												   FoldExpressionNode::Direction::Right, op_token));
							is_fold = true;
						}
					}
				}
			}
		}

		// Pattern 3: folds with a complex init expression, e.g. (expr op ...) or
		// (expr op ... op pack). Use full expression parsing so member calls like
		// (__m.unlock(), ...) are handled before the comma/ellipsis fold marker.
		if (!is_fold) {
			restore_token_position(fold_check_pos);

			// Try to parse the full init expression up to the fold operator.
			SaveHandle init_pos = save_token_position();
			ParseResult init_result = parse_expression(MIN_PRECEDENCE, ExpressionContext::Normal);

			if (!init_result.is_error() && init_result.node().has_value()) {
				if (is_fold_operator()) {
					std::string_view fold_op = peek_info().value();
					Token op_token = peek_info();
					advance(); // consume operator

					if (peek() == "..."_tok) {
						advance(); // consume ...

						if (is_fold_operator() &&
							peek_info().value() == fold_op) {
							advance(); // consume second operator

							if (peek().is_identifier()) {
								SaveHandle pack_name_pos = save_token_position();
								std::string_view pack_name = peek_info().value();
								advance(); // consume pack name

								if (consume(")"_tok)) {
									// Valid binary left fold: (init op ... op pack)
									discard_saved_token(fold_check_pos);
									discard_saved_token(init_pos);
									discard_saved_token(pack_name_pos);
									result = emplace_node<ExpressionNode>(
										FoldExpressionNode(pack_name, fold_op,
														   FoldExpressionNode::Direction::Left, *init_result.node(), op_token));
									is_fold = true;
								} else {
									// Identifier was just a prefix of a complex expression (e.g. args.x).
									// Restore so the complex-expression path below can re-parse it.
									restore_token_position(pack_name_pos);
									discard_saved_token(pack_name_pos);
								}
							}

							if (!is_fold) {
								// Complex pack expression: (init op ... op expr)
								// e.g. (0 + ... + (args * 2)) â valid binary left fold.
								// If parsing or closing ) fails, is_fold stays false and init_pos restores.
								ParseResult pack_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
								if (!pack_result.is_error() && pack_result.node().has_value() && consume(")"_tok)) {
									discard_saved_token(fold_check_pos);
									discard_saved_token(init_pos);
									result = emplace_node<ExpressionNode>(
										FoldExpressionNode(*pack_result.node(), fold_op,
														   FoldExpressionNode::Direction::Left, *init_result.node(), op_token));
									is_fold = true;
								}
							}
						} else if (consume(")"_tok)) {
							// Unary right fold with complex expression: (expr op ...)
							// The expression is a pack expansion that will be folded
							discard_saved_token(fold_check_pos);
							discard_saved_token(init_pos);
							// For unary right fold, we need to extract the pack name from the expression
							// If the expression contains a pack expansion, use that
							// For now, we'll create a fold expression with the expression as the pack
							result = emplace_node<ExpressionNode>(
								FoldExpressionNode(*init_result.node(), fold_op,
												   FoldExpressionNode::Direction::Right, op_token));
							is_fold = true;
						}
					}
				}
			}

			if (!is_fold) {
				restore_token_position(init_pos);
			}
		}

		// If not a fold expression, parse as parenthesized expression
		if (!is_fold) {
			restore_token_position(fold_check_pos);

			// Parse as parenthesized expression
			// Note: C-style casts are now handled in parse_unary_expression()
			// Allow comma operator in parenthesized expressions
			// Inside parentheses, '>' is always greater-than, not template closer.
			// Use Normal context so '>' is not treated as a template argument delimiter.
			ExpressionContext inner_context = (context == ExpressionContext::TemplateTypeArg)
												  ? ExpressionContext::Normal
												  : context;
			ParseResult paren_result = parse_expression(MIN_PRECEDENCE, inner_context);
			if (paren_result.is_error()) {
				return paren_result;
			}

			// In TemplateTypeArg or Decltype context, allow pack expansion (...) before closing paren
			// Pattern: (expr...) where ... is pack expansion operator
			// This is needed for patterns like decltype((expr...)) in template contexts
			if ((context == ExpressionContext::TemplateTypeArg || context == ExpressionContext::Decltype) &&
				peek() == "..."_tok) {
				// Consume the ... and create a PackExpansionExprNode
				Token ellipsis_token = peek_info();
				advance(); // consume '...'

				// Wrap the expression in a PackExpansionExprNode
				if (paren_result.node().has_value()) {
					result = emplace_node<ExpressionNode>(
						PackExpansionExprNode(*paren_result.node(), ellipsis_token));
				} else {
					return ParseResult::error("Expected expression before '...'", current_token_);
				}

				FLASH_LOG(Parser, Debug, "Created PackExpansionExprNode for parenthesized pack expansion");
			} else {
				result = paren_result.node();
			}

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after parenthesized expression",
										  current_token_);
			}
		}  // End of fold expression check
	} else {
		return ParseResult::error("Expected primary expression", current_token_);
	}

found_member_variable:  // Label for member variable detection - jump here to skip error checking
	// Phase 3: Postfix operators are now handled in parse_postfix_expression()
	// Return the primary expression result
	if (result.has_value())
		return ParseResult::success(*result);

	// No result was produced - this should not happen in a well-formed expression
	return ParseResult();  // Return monostate instead of empty success
}
