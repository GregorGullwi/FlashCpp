#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "InlineVector.h"
#include "Log.h"
#include "MigrationTelemetryConfig.h"

// Migration choke-point counters for front-end rearchitecture boundary 0/4.
// Disabled when FLASHCPP_TRACK_MIGRATION_COUNTERS=0. Each counter has a fixed
// corpus baseline in tests/migration_counters/.

inline uint64_t gTokenReplayCount = 0;
inline uint64_t gPostParseParserTypingQueryCount = 0;
inline uint64_t gAstToIrSemanticQueryCount = 0;
inline uint64_t gCodegenToParserCallbackCount = 0;
inline uint64_t gTemplateEngineOldEngineRouteCount = 0;
inline uint64_t gDollarIdentityRecoveryCount = 0;
inline uint64_t gDeclarationBuilderPublishCount = 0;
inline uint64_t gUnscopedEnumTypeIndexFallbackCount = 0;
inline uint64_t gCanonicalStructuralTraitFallbackCount = 0;
inline uint64_t gLazyConstraintTraitFallbackCount = 0;
inline uint64_t gCanonicalTypeEntityImportRecoveryCount = 0;
inline uint64_t gPartialPatternNameFallbackCount = 0;
inline uint64_t gCanonicalShapeImportGapCount = 0;
inline uint64_t gCanonicalConversionCompatibilityFallbackCount = 0;

// Boundary 3B. Count successful reconstructions by the argument list
// that supplied the unbound value. Remove with the integral compatibility path.
enum class ClassArgumentSource : uint8_t { Declaration, TypeInfo, MemberOwner, Count };
inline std::array<uint64_t, static_cast<size_t>(ClassArgumentSource::Count)> gClassIntegralReconstructions{};

inline void recordClassIntegralReconstruction([[maybe_unused]] ClassArgumentSource source) {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gClassIntegralReconstructions[static_cast<size_t>(source)]);
}

inline void recordTokenReplay() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gTokenReplayCount);
}

inline void recordPostParseParserTypingQuery() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gPostParseParserTypingQueryCount);
}

inline void recordAstToIrSemanticQuery() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gAstToIrSemanticQueryCount);
}

inline void recordCodegenToParserCallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gCodegenToParserCallbackCount);
}

inline void recordTemplateEngineOldEngineRoute() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gTemplateEngineOldEngineRouteCount);
}

inline void recordDollarIdentityRecovery() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gDollarIdentityRecoveryCount);
}

inline void recordDeclarationBuilderPublish() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gDeclarationBuilderPublishCount);
}

inline void recordUnscopedEnumTypeIndexFallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gUnscopedEnumTypeIndexFallbackCount);
}

// Boundary 3A: a lazy-constraint unary type trait answered without the shared
// canonical classification, either from the compatibility classifier or not at
// all (an explicit unknown result). Direction down to zero as the trait families
// and the concept evaluator migrate; removal boundary is 3A exit.
inline void recordLazyConstraintTraitFallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gLazyConstraintTraitFallbackCount);
}

// Boundary 3A: a unary [meta.unary.prop] trait answered from compatibility
// TypeInfo/TypeIndex fields because canonical type structure or published
// record-property facts were unavailable. Direction down to zero as trait
// consumers migrate; removal boundary is 3A exit.
inline void recordCanonicalStructuralTraitFallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gCanonicalStructuralTraitFallbackCount);
}

// Boundary 3A probe: counts canonical trait imports that recover a published
// class EntityId through TypeIndex instead of using the syntax identity stamp.
inline void recordCanonicalTypeEntityImportRecovery() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gCanonicalTypeEntityImportRecoveryCount);
}

// Boundary 3A: a partial-pattern instantiation resolved its StructTypeInfo
// through the synthesized name because no canonical pattern environment was
// published. Direction down to zero as pattern environment coverage grows;
// removal boundary is 3A exit.
inline void recordPartialPatternNameFallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gPartialPatternNameFallbackCount);
}

inline void recordCanonicalShapeImportGap() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gCanonicalShapeImportGapCount);
}

// Boundary 3A: overload resolution stopped planning a conversion from canonical
// types and used the syntax compatibility planner instead. Direction down to
// zero as conversion shapes gain canonical plans; removal boundary is 3A exit.
inline void recordCanonicalConversionCompatibilityFallback() {
	FLASHCPP_MIGRATION_COUNTER_BODY(++gCanonicalConversionCompatibilityFallbackCount);
}

inline uint64_t tokenReplayCount() {
	return gTokenReplayCount;
}

inline uint64_t postParseParserTypingQueryCount() {
	return gPostParseParserTypingQueryCount;
}

inline uint64_t astToIrSemanticQueryCount() {
	return gAstToIrSemanticQueryCount;
}

inline uint64_t codegenToParserCallbackCount() {
	return gCodegenToParserCallbackCount;
}

inline uint64_t templateEngineOldEngineRouteCount() {
	return gTemplateEngineOldEngineRouteCount;
}

inline uint64_t dollarIdentityRecoveryCount() {
	return gDollarIdentityRecoveryCount;
}

inline uint64_t declarationBuilderPublishCount() {
	return gDeclarationBuilderPublishCount;
}

inline uint64_t canonicalStructuralTraitFallbackCount() {
	return gCanonicalStructuralTraitFallbackCount;
}

inline uint64_t lazyConstraintTraitFallbackCount() {
	return gLazyConstraintTraitFallbackCount;
}

inline uint64_t partialPatternNameFallbackCount() {
	return gPartialPatternNameFallbackCount;
}

inline uint64_t canonicalShapeImportGapCount() {
	return gCanonicalShapeImportGapCount;
}

inline uint64_t canonicalConversionCompatibilityFallbackCount() {
	return gCanonicalConversionCompatibilityFallbackCount;
}

inline void printMigrationTelemetry() {
	FLASH_LOG(General, Info, "\nToken replays: ", gTokenReplayCount);
	FLASH_LOG(General, Info, "Post-parse parser typing queries: ", gPostParseParserTypingQueryCount);
	FLASH_LOG(General, Info, "AST-to-IR semantic queries: ", gAstToIrSemanticQueryCount);
	FLASH_LOG(General, Info, "Codegen-to-parser callbacks: ", gCodegenToParserCallbackCount);
	FLASH_LOG(General, Info, "TemplateEngine old-engine routes: ", gTemplateEngineOldEngineRouteCount);
	FLASH_LOG(General, Info, "Dollar identity recoveries: ", gDollarIdentityRecoveryCount);
	FLASH_LOG(General, Info, "DeclarationBuilder publishes: ", gDeclarationBuilderPublishCount);
	FLASH_LOG(General, Info, "Unscoped-enum TypeIndex fallbacks: ", gUnscopedEnumTypeIndexFallbackCount);
	FLASH_LOG(General, Info, "Canonical structural trait fallbacks: ", gCanonicalStructuralTraitFallbackCount);
	FLASH_LOG(General, Info, "Lazy-constraint trait fallbacks: ", gLazyConstraintTraitFallbackCount);
	FLASH_LOG(General, Info, "Canonical TypeIndex EntityId import recoveries: ", gCanonicalTypeEntityImportRecoveryCount);
	FLASH_LOG(General, Info, "Partial-pattern name-lookup fallbacks: ", gPartialPatternNameFallbackCount);
	FLASH_LOG(General, Info, "Canonical shape import gaps: ", gCanonicalShapeImportGapCount);
	FLASH_LOG(General, Info, "Canonical conversion compatibility fallbacks: ", gCanonicalConversionCompatibilityFallbackCount);
	const auto& counts = gClassIntegralReconstructions;
	FLASH_LOG(General, Info, "Class integral reconstructions declaration: ", counts[static_cast<size_t>(ClassArgumentSource::Declaration)]);
	FLASH_LOG(General, Info, "Class integral reconstructions type_info: ", counts[static_cast<size_t>(ClassArgumentSource::TypeInfo)]);
	FLASH_LOG(General, Info, "Class integral reconstructions member_owner: ", counts[static_cast<size_t>(ClassArgumentSource::MemberOwner)]);
	FLASH_LOG(General, Info, "InlineVector spill events: ", FlashCpp::inlineVectorSpillCount());
	for (std::size_t index = 0; index < static_cast<std::size_t>(FlashCpp::InlineVectorSpillFamily::Count); ++index) {
		const uint64_t count =
			FlashCpp::inlineVectorSpillCount(static_cast<FlashCpp::InlineVectorSpillFamily>(index));
		if (count == 0) {
			continue;
		}
		FLASH_LOG(General, Info,
				  "InlineVector spill family ",
				  FlashCpp::inlineVectorSpillFamilyLabel(
					  static_cast<FlashCpp::InlineVectorSpillFamily>(index)),
				  " events: ",
				  count);
	}
}
