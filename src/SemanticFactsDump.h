#pragma once

#include "TemplateConstraintSubsumption.h"

// Opt-in diagnostic view of the facts semantic analysis actually published.
// The winner, ICS, flags, and use site come from the ExprId-keyed fact arena.
// Candidate ranks are recomputed from the current AST; they are not stored in
// the fact. The recomputed view only covers own-type reference constructors
// present in member_functions and deleted_constructors; it does not reconstruct
// inherited/base candidates or template provenance. A missing winner line is
// itself useful evidence.
namespace SemanticFactsDump {

constexpr const char* valueCategoryName(ValueCategory category) {
	switch (category) {
		case ValueCategory::LValue:
			return "lvalue";
		case ValueCategory::XValue:
			return "xvalue";
		case ValueCategory::PRValue:
			return "prvalue";
	}
	return "unknown";
}

constexpr const char* conversionRankName(ConversionRank rank) {
	switch (rank) {
		case ConversionRank::ExactMatch:
			return "exact";
		case ConversionRank::QualificationAdjustment:
			return "qualification";
		case ConversionRank::Promotion:
			return "promotion";
		case ConversionRank::Conversion:
			return "conversion";
		case ConversionRank::PointerToBoolean:
			return "pointer-to-bool";
		case ConversionRank::UserDefined:
			return "user-defined";
		case ConversionRank::Ellipsis:
			return "ellipsis";
		case ConversionRank::NoMatch:
			return "no-match";
	}
	return "unknown";
}

// Recomputes ranks from the current AST for the fact's owner and source
// category. The fact itself stores only the winner and its conversion data;
// this limited view covers own-type reference constructors currently present
// in member_functions and deleted_constructors, not inherited/base candidates
// or template provenance.
void printCandidates(const SemanticAnalysis& sema, const SemanticConstructorSelectionFact& fact) {
	const StructTypeInfo* owner = nullptr;
	for (const StructTypeInfo* candidate : sema.codegenReadyTypes()) {
		for (const StructMemberFunction& member : candidate->member_functions) {
			if (member.function_decl.raw_pointer() == static_cast<const void*>(fact.winner)) {
				owner = candidate;
				break;
			}
		}
		if (owner == nullptr) {
			for (const StructTypeInfo::DeletedConstructor& deleted : candidate->deleted_constructors) {
				if (deleted.declaration == fact.winner) {
					owner = candidate;
					break;
				}
			}
		}
		if (owner != nullptr) {
			break;
		}
	}
	if (owner == nullptr) {
		FLASH_LOG(General, Info, "  ctor candidates: owner not published for codegen");
		return;
	}
	FLASH_LOG(General, Info, "  ctor candidates (recomputed, not fact-backed) for '", StringTable::getStringView(owner->getName()), "'");
	if (!fact.source_type_id) {
		return;
	}
	TypeSpecifierNode argument = materializeCanonicalTypeSpecifier(sema.typeContext().get(fact.source_type_id));
	argument.set_reference_qualifier(fact.source_value_category == ValueCategory::LValue ? ReferenceQualifier::LValueReference
		: fact.source_value_category == ValueCategory::XValue ? ReferenceQualifier::RValueReference : ReferenceQualifier::None);
	auto printCandidate = [&](const ConstructorDeclarationNode& ctor, bool is_deleted) {
		if (ctor.parameter_nodes().empty() || !ctor.parameter_nodes()[0].is<DeclarationNode>()) {
			return;
		}
		const TypeSpecifierNode& parameter = ctor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		if ((!parameter.is_reference() && !parameter.is_rvalue_reference()) || !owner->isOwnTypeIndex(parameter.type_index())) {
			return;
		}
		const TypeConversionResult conversion = can_convert_type(argument, parameter);
		FLASH_LOG(General, Info, "    ctor=", StringTable::getStringView(ctor.name()), " selected=", &ctor == fact.winner,
			" ref=", parameter.is_rvalue_reference() ? "&&" : "&", " cv=", static_cast<int>(parameter.cv_qualifier()),
			" rank=", conversionRankName(conversion.rank), " viable=", conversion.is_valid, " implicit=", ctor.is_implicit(),
			" template=", ctor.has_template_parameters(), " deleted=", is_deleted);
	};
	for (const StructMemberFunction& member : owner->member_functions) {
		if (member.is_constructor && member.function_decl.is<ConstructorDeclarationNode>()) {
			printCandidate(member.function_decl.as<ConstructorDeclarationNode>(), false);
		}
	}
	for (const StructTypeInfo::DeletedConstructor& deleted : owner->deleted_constructors) {
		if (deleted.declaration != nullptr) {
			printCandidate(*deleted.declaration, true);
		}
	}
}

const char* constructorSelectionBindingName(ConstructorSelectionBinding binding) {
	switch (binding) {
		case ConstructorSelectionBinding::None:
			return "none";
		case ConstructorSelectionBinding::LValueReference:
			return "lvalue-ref";
		case ConstructorSelectionBinding::ConstLValueReference:
			return "const-lvalue-ref";
		case ConstructorSelectionBinding::RValueReference:
			return "rvalue-ref";
		case ConstructorSelectionBinding::ByValue:
			return "by-value";
		case ConstructorSelectionBinding::DerivedToBaseReference:
			return "derived-to-base-ref";
	}
	return "unknown";
}

// Prints the published winner fact first; any candidate lines beneath it are
// recomputed from the current AST by printCandidates.
void printConstructorSelectionFact(const SemanticAnalysis& sema, const SemanticConstructorSelectionFact& fact) {
	const std::string_view winner_name = fact.winner != nullptr ? StringTable::getStringView(fact.winner->name()) : std::string_view{};
	FLASH_LOG_FORMAT(General, Info, "  ctor-selection expr={} winner='{}' owner_type={} source_cat={}", fact.expression.value,
		winner_name, fact.owner_type_id.value, valueCategoryName(fact.source_value_category));
	FLASH_LOG_FORMAT(General, Info, "    types source={} target={} binding={} rank={} rvalue_ref={} direct={}", fact.source_type_id.value,
		fact.target_type_id.value, constructorSelectionBindingName(fact.ics.binding), conversionRankName(static_cast<ConversionRank>(fact.ics.rank)),
		fact.ics.binds_rvalue_to_rvalue_ref, fact.ics.direct_binding);
	FLASH_LOG_FORMAT(General, Info, "    ics cv={} udc={} implicit={} defaulted={} non_public={} template={} deleted={} inherited={} conv_route={} use={}:{}",
		static_cast<int>(fact.ics.referent_cv), static_cast<int>(fact.ics.user_defined_conversion_count),
		hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsImplicit), hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsDefaulted),
		hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsNonPublic), hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsTemplate),
		hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsDeleted), hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsInherited),
		hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsConversionRoute), fact.use_location.line, fact.use_location.column);
	if (fact.winner != nullptr) {
		printCandidates(sema, fact);
	}
}

void printCast(const SemanticAnalysis& sema, CastInfoIndex index, const char* label) {
	const auto casts = sema.castInfoTable();
	if (!index || static_cast<size_t>(index.value - 1) >= casts.size()) {
		return;
	}
	const ImplicitCastInfo& cast = casts[index.value - 1];
	FLASH_LOG(General, Info, "  ", label, " source_type=", cast.source_type_id.value,
		" target_type=", cast.target_type_id.value, " kind=", static_cast<int>(cast.cast_kind),
		" after=", valueCategoryName(cast.value_category_after));
	if (cast.selected_constructor != nullptr) {
		FLASH_LOG(General, Info, "  selected ctor='", StringTable::getStringView(cast.selected_constructor->name()),
			"' implicit=", cast.selected_constructor->is_implicit(),
			" defaulted=", cast.selected_constructor->is_explicitly_defaulted());
	}
}

void dumpPublishedFacts(const FrontendContext& context, const SemanticAnalysis& sema) {
	const auto& results = context.semanticExpressionResults();
	FLASH_LOG(General, Info, "=== Semantic facts: published expressions ===");
	for (uint32_t raw = 1; raw <= results.size(); ++raw) {
		const SemanticExprInfo& info = results.get(ExprId{raw});
		FLASH_LOG(General, Info, "sema-facts expr=", raw, " type=", info.type_id.value,
			" value_cat=", valueCategoryName(info.value_category),
			" source_cat=", valueCategoryName(info.source_value_category),
			" result_published=", hasFlag(info.flags, SemanticExprFlags::IsResultPublished),
			" operator_published=", hasFlag(info.flags, SemanticExprFlags::IsOperatorResultPublished),
			" ctor_published=", hasFlag(info.flags, SemanticExprFlags::IsInitializerConstructorPublished),
			" throw_published=", hasFlag(info.flags, SemanticExprFlags::IsThrowOperandPublished),
			" rewrite_published=", hasFlag(info.flags, SemanticExprFlags::IsComparisonRewritePublished),
			" throw_cv=", static_cast<int>(info.throw_operand_cv));
		if (info.cast_info_index && info.cast_info_index != info.initializer_constructor_cast_info_index) {
			printCast(sema, info.cast_info_index, "cast");
		}
		if (const SemanticComparisonRewriteFact* fact = context.comparisonRewriteFacts().find(ExprId{raw})) {
			FLASH_LOG_FORMAT(General, Info, "  comparison-rewrite op={} spaceship={} zero_cmp={} result_type={} category_type={}",
				static_cast<int>(fact->comparison_op), fact->spaceship_target.value, fact->comparison_target.value,
				fact->result_type.value, fact->category_type.value);
			FLASH_LOG_FORMAT(General, Info, "  comparison-rewrite flags reversed={} synthesized={} builtin_category={}",
				fact->has(SemanticComparisonRewriteFact::Reversed), fact->has(SemanticComparisonRewriteFact::Synthesized),
				fact->has(SemanticComparisonRewriteFact::CategoryBuiltin));
		}
		if (const SemanticConstructorSelectionFact* fact = context.constructorSelectionFacts().find(ExprId{raw})) {
			printConstructorSelectionFact(sema, *fact);
		}
		if (const SemanticLambdaConversionFact* fact = context.lambdaConversionFacts().find(ExprId{raw})) {
			FLASH_LOG_FORMAT(General, Info, "  lambda-conversion closure_type={} function_pointer_type={} source_cat={} captureless={} invoke='{}' mangled='{}'",
				fact->closure_type_id.value, fact->function_pointer_type_id.value, valueCategoryName(fact->source_value_category),
				hasFlag(fact->flags, LambdaConversionFlags::IsCaptureless), StringTable::getStringView(fact->invoke_name),
				StringTable::getStringView(fact->invoke_mangled_name));
		}
		if (const SemanticNewExpressionFact* fact = context.newExpressionFacts().find(ExprId{raw})) {
			FLASH_LOG_FORMAT(General, Info, "  new-expr leaf_type={} leaf_bits={} extents={} leaves={} array={} constant={}",
				fact->leaf_type_id.value, fact->leaf_size_bits, fact->alias_extent_count, fact->total_leaf_count,
				fact->isArray(), fact->hasConstantLeafCount());
		}
		if (const SemanticNewExpressionInitializerFact* plan = context.newExpressionInitializerFacts().find(ExprId{raw})) {
			FLASH_LOG_FORMAT(General, Info, "  new-expr-init expr={} records={} total={} value_init_from={} array={} trailing={}",
				plan->expression.value, plan->leaf_count, plan->total_leaf_count, plan->value_initialized_from,
				hasFlag(plan->flags, SemanticNewExpressionInitializerPlanFlags::IsArray),
				hasFlag(plan->flags, SemanticNewExpressionInitializerPlanFlags::HasTrailingValueInit));
			const auto& leaves = context.newExpressionInitializerLeaves();
			const auto& arguments = context.newExpressionInitializerArguments();
			for (uint32_t i = 0; i < plan->leaf_count; ++i) {
				const SemanticNewExpressionInitializerLeaf& leaf = leaves[plan->leaf_start + i];
				const std::string_view ctor_name = leaf.constructor != nullptr ? StringTable::getStringView(leaf.constructor->name()) : std::string_view{};
				FLASH_LOG_FORMAT(General, Info, "    init-leaf idx={} value={} explicit={} ctor_selected={} ctor='{}' args={} line={}:{}",
					leaf.leaf_index, hasFlag(leaf.flags, SemanticNewExpressionInitializerFlags::ValueInitialized),
					hasFlag(leaf.flags, SemanticNewExpressionInitializerFlags::HasExplicitArguments),
					hasFlag(leaf.flags, SemanticNewExpressionInitializerFlags::UsesConstructor), ctor_name, leaf.argument_count,
					leaf.source_location.line, leaf.source_location.column);
				for (uint32_t arg = 0; arg < leaf.argument_count; ++arg) {
					const ASTNode* handle = arguments[leaf.argument_start + arg];
					const std::optional<Token> token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(*handle);
					const SourceLocation location = token.has_value() ? SourceLocation::fromToken(*token) : SourceLocation{};
					FLASH_LOG_FORMAT(General, Info, "      init-arg idx={} token_line={} token_col={}", arg, location.line, location.column);
				}
			}
		}
	}
	FLASH_LOG(General, Info, "=== End semantic facts ===");
}

} // namespace SemanticFactsDump
