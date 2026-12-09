#pragma once

// Opt-in diagnostic view of the facts semantic analysis actually published.
// It reads the ExprId result arena and cast side table directly and never
// infers a fact from syntax, so a missing line is itself useful evidence.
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

void printCandidates(const SemanticAnalysis& sema, const ConstructorDeclarationNode& selected, const ImplicitCastInfo& cast,
	ValueCategory source_category) {
	const StructTypeInfo* owner = nullptr;
	for (const StructTypeInfo* candidate : sema.codegenReadyTypes()) {
		for (const StructMemberFunction& member : candidate->member_functions) {
			if (member.function_decl.raw_pointer() == static_cast<const void*>(&selected)) {
				owner = candidate;
				break;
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
	FLASH_LOG(General, Info, "  ctor candidates for '", StringTable::getStringView(owner->getName()), "'");
	if (!cast.source_type_id) {
		return;
	}
	TypeSpecifierNode argument = materializeCanonicalTypeSpecifier(sema.typeContext().get(cast.source_type_id));
	argument.set_reference_qualifier(source_category == ValueCategory::LValue ? ReferenceQualifier::LValueReference
		: source_category == ValueCategory::XValue ? ReferenceQualifier::RValueReference : ReferenceQualifier::None);
	for (const StructMemberFunction& member : owner->member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& ctor = member.function_decl.as<ConstructorDeclarationNode>();
		if (ctor.parameter_nodes().empty() || !ctor.parameter_nodes()[0].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& parameter = ctor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		if ((!parameter.is_reference() && !parameter.is_rvalue_reference()) || !owner->isOwnTypeIndex(parameter.type_index())) {
			continue;
		}
		const TypeConversionResult conversion = can_convert_type(argument, parameter);
		FLASH_LOG(General, Info, "    ctor=", StringTable::getStringView(ctor.name()), " selected=", &ctor == &selected,
			" ref=", parameter.is_rvalue_reference() ? "&&" : "&", " cv=", static_cast<int>(parameter.cv_qualifier()),
			" rank=", conversionRankName(conversion.rank), " viable=", conversion.is_valid, " implicit=", ctor.is_implicit(),
			" template=", ctor.has_template_parameters());
	}
}

void printCast(const SemanticAnalysis& sema, CastInfoIndex index, ValueCategory source_category, const char* label) {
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
		printCandidates(sema, *cast.selected_constructor, cast, source_category);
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
			" ctor_published=", hasFlag(info.flags, SemanticExprFlags::IsInitializerConstructorPublished));
		if (info.cast_info_index && info.cast_info_index != info.initializer_constructor_cast_info_index) {
			printCast(sema, info.cast_info_index, info.source_value_category, "cast");
		}
		printCast(sema, info.initializer_constructor_cast_info_index, info.source_value_category, "initializer-ctor");
	}
	FLASH_LOG(General, Info, "=== End semantic facts ===");
}

} // namespace SemanticFactsDump
