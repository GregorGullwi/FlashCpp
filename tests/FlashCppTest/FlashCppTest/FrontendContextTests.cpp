#include <array>
#include <deque>
#include <map>
#include <vector>

#if defined(_WIN32) && defined(_DEBUG)
#include <crtdbg.h>
#include <new>
#endif

#include "CompilerIncludes.h"
#include "CanonicalTypeAdapter.h"
#include "FlatHashTable.h"
#include "ParserTemplateHelpers.h"
#include "ScratchTransactionParserFixture.h"
#include "doctest.h"

namespace {
// The planner takes an explicit value category. These tests plan a legacy type
// rather than a published expression, so they convert its marker locally.
std::optional<ConversionPlan> tryBuildCanonicalProjectableConversionPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	const ValueCategory source_category = from.is_lvalue_reference() ? ValueCategory::LValue
		: from.is_rvalue_reference() ? ValueCategory::XValue : ValueCategory::PRValue;
	TypeSpecifierNode value_source = from;
	if (source_category == ValueCategory::LValue) {
		value_source.set_reference_qualifier(ReferenceQualifier::None);
	}
	return ::tryBuildCanonicalProjectableConversionPlan(value_source, to, source_category);
}

std::optional<ConversionPlan> tryBuildCanonicalConversionFunctionTailPlan(const TypeSpecifierNode& return_type, const TypeSpecifierNode& target_type) {
	const ValueCategory source_category = return_type.is_lvalue_reference() ? ValueCategory::LValue
		: return_type.is_rvalue_reference() ? ValueCategory::XValue : ValueCategory::PRValue;
	return ::tryBuildCanonicalConversionFunctionTailPlan(return_type, target_type, source_category);
}
}

#if defined(_WIN32) && defined(_DEBUG)
namespace {

thread_local size_t gFailAllocationCountdown = 0;

// Debug iterator metadata can allocate inside noexcept STL constructors.
// Sweep recoverable journal payload allocations, excluding those tiny blocks.
int failNthDebugAllocation(int allocation_type, void*, size_t allocation_size, int, long, const unsigned char*, int) {
	if ((allocation_type == _HOOK_ALLOC || allocation_type == _HOOK_REALLOC) && allocation_size >= 32 && gFailAllocationCountdown != 0) {
		--gFailAllocationCountdown;
		if (gFailAllocationCountdown == 0) {
			return FALSE;
		}
	}
	return TRUE;
}

class ScopedDebugAllocationFailure {
public:
	explicit ScopedDebugAllocationFailure(size_t allocation_index)
		: previous_hook_(_CrtSetAllocHook(failNthDebugAllocation)) {
		gFailAllocationCountdown = allocation_index;
	}
	~ScopedDebugAllocationFailure() {
		gFailAllocationCountdown = 0;
		_CrtSetAllocHook(previous_hook_);
	}
	ScopedDebugAllocationFailure(const ScopedDebugAllocationFailure&) = delete;
	ScopedDebugAllocationFailure& operator=(const ScopedDebugAllocationFailure&) = delete;
private:
	_CRT_ALLOC_HOOK previous_hook_;
};

}
#endif

using FlashCpp::Tests::ScratchTransactionParserFixture;

TEST_SUITE("FrontendContext") {
	TEST_CASE("Speculative decltype reparse journals alias-driven pending-root drains") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct Box { using type = long; static const int present = 3; }; "
			"template<class T> using Pick = typename T::type; "
			"template<class T, class U = decltype(Pick<T>::missing)> int ambiguous(T) { return 1; } "
			"int ambiguous(Box) { return 7; } "
			"int main() { Box box{}; return ambiguous(box) == 7 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 8);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 8);
	}

	TEST_CASE("Speculative decltype reparse commits a successful alias materialization") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct Box { using type = long; static const int present = 3; }; "
			"template<class T> using Pick = typename T::type; "
			"template<class T, class U = decltype(Pick<T>{})> int ambiguous(T) { return 1; } "
			"int ambiguous(Box) { return 7; } "
			"int main() { Box box{}; return ambiguous(box) == 7 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 9);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 9);
	}

	TEST_CASE("Speculative constexpr probes in conversion deduction journal slot rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "template<class T, int N> using ArrayRef = T (&)[N]; "
			"template<class T, int Bound> struct ArraySource { T data[Bound]; "
			"template<int N> operator ArrayRef<T, N>() const { return data; } }; "
			"template<class T, int N> int write_through(T (&values)[N], T value) { "
			"values[N - 1] = value; return static_cast<int>(sizeof(values) / sizeof(values[0])); } "
			"int main() { ArraySource<int, 3> small; int (&small_ref)[3] = small; "
			"ArraySource<long long, 5> wide; long long (&wide_ref)[5] = wide; "
			"ArraySource<short, 2> narrow; short (&narrow_ref)[2] = narrow; "
			"return write_through(small_ref, 19) == 3 && write_through(wide_ref, 23) == 5 && "
			"write_through(narrow_ref, 7) == 2 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 68);
		CHECK(context.binaryOperationFacts().size() == 9);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 22);
	}

	TEST_CASE("Speculative constexpr probe rollback is independent of parse order") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "template<class T, int N> using ArrayRef = T (&)[N]; "
			"template<class T, int Bound> struct ArraySource { T data[Bound]; "
			"template<int N> operator ArrayRef<T, N>() const { return data; } }; "
			"template<class T, int N> int write_through(T (&values)[N], T value) { "
			"values[N - 1] = value; return static_cast<int>(sizeof(values) / sizeof(values[0])); } "
			"int main() { ArraySource<short, 2> narrow; short (&narrow_ref)[2] = narrow; "
			"ArraySource<long long, 5> wide; long long (&wide_ref)[5] = wide; "
			"ArraySource<int, 3> small; int (&small_ref)[3] = small; "
			"return write_through(narrow_ref, 7) == 2 && write_through(wide_ref, 23) == 5 && "
			"write_through(small_ref, 19) == 3 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 68);
		CHECK(context.binaryOperationFacts().size() == 9);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 22);
	}

	TEST_CASE("Failed lazy member template signature queries roll back partial probe state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"template<class T> struct S { template<class U> int f(U) requires (requires(U u) { u.missing(); }) { return 0; } }; "
			"void* p = &S<int>::template f<long long>; int main() { return 0; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const ASTNode* initializer = nullptr;
		for (const ASTNode& root : fixture.parser.get_nodes()) {
			if (!root.is<VariableDeclarationNode>()) {
				continue;
			}
			const auto& declaration = root.as<VariableDeclarationNode>();
			if (declaration.declaration().identifier_token().value() == "p" && declaration.initializer().has_value()) {
				initializer = &*declaration.initializer();
				break;
			}
		}
		REQUIRE(initializer != nullptr);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			const std::optional<TypeSpecifierNode> address_type = fixture.parser.get_expression_type(*initializer);
			CHECK_FALSE(address_type.has_value());
			const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
			CHECK(after.syntax_objects == before.syntax_objects);
			CHECK(after.declaration_records == before.declaration_records);
			CHECK(after.entity_records == before.entity_records);
			CHECK(after.canonical_type_records == before.canonical_type_records);
			CHECK(after.dependent_expression_records == before.dependent_expression_records);
			CHECK(after.template_declaration_records == before.template_declaration_records);
			CHECK(after.semantic_expression_result_records == before.semantic_expression_result_records);
			CHECK(context.semanticExpressionResults().size() == result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}
	}

	TEST_CASE("Repeated successful lazy member signature probes reuse the committed signature") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"template<class T> struct S { int f(T v) { return sizeof(v); } }; "
			"void* p = &S<int>::f; int main() { return 0; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const ASTNode* initializer = nullptr;
		for (const ASTNode& root : fixture.parser.get_nodes()) {
			if (!root.is<VariableDeclarationNode>()) {
				continue;
			}
			const auto& declaration = root.as<VariableDeclarationNode>();
			if (declaration.declaration().identifier_token().value() == "p" && declaration.initializer().has_value()) {
				initializer = &*declaration.initializer();
				break;
			}
		}
		REQUIRE(initializer != nullptr);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const std::optional<TypeSpecifierNode> first_type = fixture.parser.get_expression_type(*initializer);
		REQUIRE(first_type.has_value());
		const FrontendTelemetrySnapshot after_first = context.telemetrySnapshot();
		CHECK(after_first.syntax_objects > before.syntax_objects);
		CHECK(after_first.declaration_records >= before.declaration_records);
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		FrontendTelemetrySnapshot previous = after_first;
		for (int probe = 0; probe < 2; ++probe) {
			const std::optional<TypeSpecifierNode> repeated_type = fixture.parser.get_expression_type(*initializer);
			CHECK(repeated_type.has_value());
			const FrontendTelemetrySnapshot after_repeat = context.telemetrySnapshot();
			// The cached signature prevents another declaration/shell probe. Each
			// fresh result TypeSpecifierNode still records its two immutable
			// FunctionCallableTypes tuples for the returned callable signature.
			CHECK(after_repeat.syntax_objects == previous.syntax_objects + 2);
			CHECK(after_repeat.declaration_records == after_first.declaration_records);
			CHECK(after_repeat.entity_records == after_first.entity_records);
			CHECK(after_repeat.canonical_type_records == after_first.canonical_type_records);
			CHECK(after_repeat.dependent_expression_records == after_first.dependent_expression_records);
			CHECK(after_repeat.template_declaration_records == after_first.template_declaration_records);
			CHECK(after_repeat.semantic_expression_result_records == after_first.semantic_expression_result_records);
			CHECK(after_repeat.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::Declaration)] ==
				previous.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::Declaration)]);
			CHECK(after_repeat.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::TypeSpecifier)] ==
				previous.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::TypeSpecifier)]);
			CHECK(after_repeat.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::Other)] ==
				previous.syntax_family_counts[static_cast<size_t>(SyntaxAstFamily::Other)] + 2);
			CHECK(context.semanticExpressionResults().size() == result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
			previous = after_repeat;
		}
	}

	TEST_CASE("Failed constructor-template probes roll back repeated candidate state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct Box { int value; template<class T> Box(T*, typename T::type) : value(1) {} };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle("Box"));
		REQUIRE(type_info != nullptr);
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		REQUIRE(struct_info != nullptr);
		TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		TypeSpecifierNode pointer_type = int_type;
		pointer_type.add_pointer_level(CVQualifier::None);
		TypeSpecifierNode argument_types[2] = {pointer_type, int_type};
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		for (int probe = 0; probe < 3; ++probe) {
			bool ambiguous = true;
			const ConstructorDeclarationNode* result = fixture.parser.materializeMatchingConstructorTemplate(
				struct_info->name, *struct_info, std::span<const TypeSpecifierNode>(argument_types, 2), nullptr, ambiguous);
			CHECK(result == nullptr);
			CHECK_FALSE(ambiguous);
			const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
			CHECK(after.syntax_objects == before.syntax_objects);
			CHECK(after.declaration_records == before.declaration_records);
			CHECK(after.entity_records == before.entity_records);
			CHECK(after.canonical_type_records == before.canonical_type_records);
			CHECK(after.dependent_expression_records == before.dependent_expression_records);
			CHECK(after.template_declaration_records == before.template_declaration_records);
			CHECK(context.semanticExpressionResults().size() == before.semantic_expression_result_records);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}
	}

	TEST_CASE("Successful constructor-template probes commit provisionally and reuse specializations") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct Box { int value; template<class T> Box(T v) : value(42) {} };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle("Box"));
		REQUIRE(type_info != nullptr);
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		REQUIRE(struct_info != nullptr);
		REQUIRE(!struct_info->member_functions.empty());
		const size_t initial_member_count = struct_info->member_functions.size();
		const StructMemberFunction* surviving_member = &struct_info->member_functions.front();
		const void* surviving_declaration = surviving_member->function_decl.raw_pointer();
		TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		FrontendTelemetrySnapshot after_first;
		fixture.inRolledBackScratchTransaction(context, [&] {
			bool ambiguous = false;
			const ConstructorDeclarationNode* materialized = fixture.parser.materializeMatchingConstructorTemplate(
				struct_info->name, *struct_info, std::span<const TypeSpecifierNode>(&int_type, 1), nullptr, ambiguous);
			REQUIRE(materialized != nullptr);
			CHECK_FALSE(ambiguous);
			CHECK(materialized->is_materialized());
			after_first = context.telemetrySnapshot();
			CHECK(after_first.syntax_objects > before.syntax_objects);
			CHECK(after_first.declaration_records >= before.declaration_records);
			const ConstructorDeclarationNode* reused = fixture.parser.materializeMatchingConstructorTemplate(
				struct_info->name, *struct_info, std::span<const TypeSpecifierNode>(&int_type, 1), nullptr, ambiguous);
			CHECK(reused == materialized);
			const FrontendTelemetrySnapshot after_second = context.telemetrySnapshot();
			CHECK(after_second.syntax_objects == after_first.syntax_objects);
			CHECK(after_second.declaration_records == after_first.declaration_records);
			CHECK(after_second.canonical_type_records == after_first.canonical_type_records);
		});
		const FrontendTelemetrySnapshot after_rollback = context.telemetrySnapshot();
		CHECK(after_rollback.syntax_objects == before.syntax_objects);
		CHECK(after_rollback.declaration_records == before.declaration_records);
		CHECK(after_rollback.entity_records == before.entity_records);
		CHECK(after_rollback.canonical_type_records == before.canonical_type_records);
		CHECK(struct_info->member_functions.size() == initial_member_count);
		CHECK(&struct_info->member_functions.front() == surviving_member);
		CHECK(surviving_member->function_decl.raw_pointer() == surviving_declaration);
		CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
		CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
	}

	TEST_CASE("Repeated member-template overload shape probes do not accumulate state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct S { template<class T> int f(T v) { return 1; } template<class T> int f(T* p) { return 2; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		TypeSpecifierNode pointer_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		pointer_type.add_pointer_level(CVQualifier::None);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const std::optional<ASTNode> first = template_engine.tryInstantiateMemberFunctionTemplate(
			"S", "f", std::span<const TypeSpecifierNode>(&pointer_type, 1));
		REQUIRE(first.has_value());
		const FrontendTelemetrySnapshot after_first = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t results_after_first = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			const std::optional<ASTNode> repeated = template_engine.tryInstantiateMemberFunctionTemplate(
				"S", "f", std::span<const TypeSpecifierNode>(&pointer_type, 1));
			CHECK(repeated.has_value());
			const FrontendTelemetrySnapshot after_repeat = context.telemetrySnapshot();
			CHECK(after_repeat.syntax_objects == after_first.syntax_objects);
			CHECK(after_repeat.declaration_records == after_first.declaration_records);
			CHECK(after_repeat.entity_records == after_first.entity_records);
			CHECK(after_repeat.canonical_type_records == after_first.canonical_type_records);
			CHECK(after_repeat.dependent_expression_records == after_first.dependent_expression_records);
			CHECK(after_repeat.template_declaration_records == after_first.template_declaration_records);
			CHECK(context.semanticExpressionResults().size() == results_after_first);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}
	}

	TEST_CASE("Rejected deduced member-template candidates roll back default-argument probe state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct DeducedProbeOwner { "
			"template<class T, class U = decltype(sizeof(T))> requires (sizeof(T) == 0) int pick(T value) { return 1; } "
			"template<class T> requires (sizeof(T) == 0) int pick(T value) { return 2; } "
			"};";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		TypeSpecifierNode short_type(TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			const std::optional<ASTNode> result = template_engine.tryInstantiateMemberFunctionTemplate(
				"DeducedProbeOwner", "pick", std::span<const TypeSpecifierNode>(&short_type, 1));
			CHECK_FALSE(result.has_value());
			const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
			CHECK(after.syntax_objects == before.syntax_objects);
			CHECK(after.declaration_records == before.declaration_records);
			CHECK(after.entity_records == before.entity_records);
			CHECK(after.canonical_type_records == before.canonical_type_records);
			CHECK(after.dependent_expression_records == before.dependent_expression_records);
			CHECK(after.template_declaration_records == before.template_declaration_records);
			CHECK(after.semantic_expression_result_records == before.semantic_expression_result_records);
			CHECK(context.semanticExpressionResults().size() == result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(fixture.parser.get_nodes().size() == root_count_before);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}
	}

	TEST_CASE("Rejected explicit member-template candidates roll back trailing-return probes") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct ExplicitProbeArg { long long value; }; "
			"struct ExplicitProbeOwner { "
			"template<class T, class U = decltype(sizeof(T))> auto pick(T value) -> decltype(T::missing) { return 1; } "
			"template<class T> requires (sizeof(T) == 0) int pick(T value) { return 2; } "
			"};";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* argument_info = findTypeByName(StringTable::getOrInternStringHandle("ExplicitProbeArg"));
		REQUIRE(argument_info != nullptr);
		TypeSpecifierNode argument_type(TypeCategory::Struct, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		argument_type.set_type_index(argument_info->registeredTypeIndex());
		tryBindPublishedTypeEntity(argument_type);
		REQUIRE(argument_type.has_type_entity());
		TemplateArgumentVector explicit_args;
		explicit_args.push_back(TemplateTypeArg(argument_type));
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			const std::optional<ASTNode> result = template_engine.tryInstantiateMemberFunctionTemplateExplicit(
				"ExplicitProbeOwner", "pick", explicit_args);
			CHECK_FALSE(result.has_value());
			const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
			CHECK(after.syntax_objects == before.syntax_objects);
			CHECK(after.declaration_records == before.declaration_records);
			CHECK(after.entity_records == before.entity_records);
			CHECK(after.canonical_type_records == before.canonical_type_records);
			CHECK(after.dependent_expression_records == before.dependent_expression_records);
			CHECK(after.template_declaration_records == before.template_declaration_records);
			CHECK(after.semantic_expression_result_records == before.semantic_expression_result_records);
			CHECK(context.semanticExpressionResults().size() == result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(fixture.parser.get_nodes().size() == root_count_before);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}
	}

	TEST_CASE("Failed non-type and typename default-argument reparses roll back probe state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct DefaultProbeArg { char byte; }; "
			"template<class T, int N = MissingProbeType::value> long long rejected_nontype_default(T value) { "
			"return static_cast<long long>(sizeof(T)) + N; } "
			"template<class T, class U = typename MissingProbeAlias<T>::type> long long rejected_typename_default(T value) { "
			"return static_cast<long long>(sizeof(T)); }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* argument_info = findTypeByName(StringTable::getOrInternStringHandle("DefaultProbeArg"));
		REQUIRE(argument_info != nullptr);
		TypeSpecifierNode argument_type(TypeCategory::Struct, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		argument_type.set_type_index(argument_info->registeredTypeIndex());
		tryBindPublishedTypeEntity(argument_type);
		REQUIRE(argument_type.has_type_entity());
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		const char* template_names[] = {"rejected_nontype_default", "rejected_typename_default"};
		for (const char* template_name : template_names) {
			for (int probe = 0; probe < 2; ++probe) {
				const std::optional<ASTNode> result = template_engine.tryInstantiateTemplate(
					template_name, std::span<const TypeSpecifierNode>(&argument_type, 1));
				CHECK_FALSE(result.has_value());
				const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
				CHECK(after.syntax_objects == before.syntax_objects);
				CHECK(after.declaration_records == before.declaration_records);
				CHECK(after.entity_records == before.entity_records);
				CHECK(after.canonical_type_records == before.canonical_type_records);
				CHECK(after.dependent_expression_records == before.dependent_expression_records);
				CHECK(after.template_declaration_records == before.template_declaration_records);
				CHECK(after.semantic_expression_result_records == before.semantic_expression_result_records);
				CHECK(context.semanticExpressionResults().size() == result_count);
				CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
				CHECK(fixture.parser.get_nodes().size() == root_count_before);
				CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
				CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
			}
		}
	}

	TEST_CASE("Required hard-use default probes preserve only required publications") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct HardUseProbeHelper { using type = int; }; "
			"struct HardUseRejectedOwner { "
			"template<class T, class U = typename HardUseProbeHelper::type> requires (sizeof(T) == 0) "
			"int pick(T value) { return 1; } }; "
			"struct HardUseSelectedOwner { "
			"template<class T, class U = typename HardUseProbeHelper::type> "
			"int pick(T value) { return static_cast<int>(sizeof(T)); } }; "
			"struct DecltypeSelectedOwner { "
			"template<class T, class U = decltype(sizeof(T))> "
			"int pick(T value) { return static_cast<int>(sizeof(T)); } }; "
			"struct HardUseAmbiguousOwner { "
			"template<class T, class U = typename HardUseProbeHelper::type> requires (sizeof(T) == 2) "
			"int pick(T value) { return 1; } "
			"template<class T, class U = typename HardUseProbeHelper::type> requires (sizeof(T) != 4) "
			"int pick(T value) { return 2; } }; "
			"template<int N> struct RequiredHardUseRecord { using type = int; }; "
			"struct RequiredHardUseRejectedOwner { "
			"template<class T, class U = typename RequiredHardUseRecord<sizeof(T)>::type> requires (sizeof(T) == 0) "
			"int pick(T value) { return 1; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeSpecifierNode short_type(TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None);
		TemplateArgumentVector explicit_args;
		explicit_args.push_back(TemplateTypeArg(short_type));
		const auto call_explicit = [&](std::string_view owner) {
			return template_engine.tryInstantiateMemberFunctionTemplateExplicit(owner, "pick", explicit_args);
		};
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const FrontendTelemetrySnapshot before_rejected = context.telemetrySnapshot();
		for (int probe = 0; probe < 2; ++probe) {
			CHECK_FALSE(call_explicit("HardUseRejectedOwner").has_value());
			const FrontendTelemetrySnapshot after = context.telemetrySnapshot();
			CHECK(after.syntax_objects == before_rejected.syntax_objects);
			CHECK(after.declaration_records == before_rejected.declaration_records);
			CHECK(after.entity_records == before_rejected.entity_records);
			CHECK(after.canonical_type_records == before_rejected.canonical_type_records);
			CHECK(after.dependent_expression_records == before_rejected.dependent_expression_records);
			CHECK(after.template_declaration_records == before_rejected.template_declaration_records);
			CHECK(after.semantic_expression_result_records == before_rejected.semantic_expression_result_records);
			CHECK(fixture.parser.get_nodes().size() == root_count_before);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
			CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
			CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		}

		const FrontendTelemetrySnapshot before_ambiguous = context.telemetrySnapshot();
		const size_t ambiguous_roots_before = fixture.parser.get_nodes().size();
		try {
			const std::optional<ASTNode> ambiguous = call_explicit("HardUseAmbiguousOwner");
			CHECK_FALSE(ambiguous.has_value());
		} catch (const CompileError&) {
		}
		const FrontendTelemetrySnapshot after_ambiguous = context.telemetrySnapshot();
		CHECK(after_ambiguous.syntax_objects == before_ambiguous.syntax_objects);
		CHECK(after_ambiguous.declaration_records == before_ambiguous.declaration_records);
		CHECK(after_ambiguous.entity_records == before_ambiguous.entity_records);
		CHECK(after_ambiguous.canonical_type_records == before_ambiguous.canonical_type_records);
		CHECK(after_ambiguous.dependent_expression_records == before_ambiguous.dependent_expression_records);
		CHECK(after_ambiguous.template_declaration_records == before_ambiguous.template_declaration_records);
		CHECK(after_ambiguous.semantic_expression_result_records == before_ambiguous.semantic_expression_result_records);
		CHECK(fixture.parser.get_nodes().size() == ambiguous_roots_before);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);

		const FrontendTelemetrySnapshot before_decltype_selected = context.telemetrySnapshot();
		const size_t decltype_roots_before = fixture.parser.get_nodes().size();
		const std::optional<ASTNode> decltype_selected = call_explicit("DecltypeSelectedOwner");
		REQUIRE(decltype_selected.has_value());
		const FrontendTelemetrySnapshot after_decltype_selected = context.telemetrySnapshot();
		const size_t decltype_roots_after = fixture.parser.get_nodes().size();
		REQUIRE(decltype_roots_after == decltype_roots_before + 1);

		const FrontendTelemetrySnapshot before_hard_use_selected = context.telemetrySnapshot();
		const size_t hard_use_roots_before = fixture.parser.get_nodes().size();
		const std::optional<ASTNode> hard_use_selected = call_explicit("HardUseSelectedOwner");
		REQUIRE(hard_use_selected.has_value());
		const FrontendTelemetrySnapshot after_hard_use_selected = context.telemetrySnapshot();
		const size_t hard_use_roots_after = fixture.parser.get_nodes().size();
		CHECK(hard_use_roots_after == hard_use_roots_before + 1);
		const uint64_t hard_use_syntax_delta = after_hard_use_selected.syntax_objects - before_hard_use_selected.syntax_objects;
		const uint64_t decltype_syntax_delta = after_decltype_selected.syntax_objects - before_decltype_selected.syntax_objects;
		CHECK(hard_use_syntax_delta == 22);
		CHECK(decltype_syntax_delta == 24);
		CHECK(after_hard_use_selected.declaration_records - before_hard_use_selected.declaration_records ==
			after_decltype_selected.declaration_records - before_decltype_selected.declaration_records);
		CHECK(after_hard_use_selected.canonical_type_records - before_hard_use_selected.canonical_type_records ==
			after_decltype_selected.canonical_type_records - before_decltype_selected.canonical_type_records);
		const std::optional<ASTNode> hard_use_repeat = call_explicit("HardUseSelectedOwner");
		REQUIRE(hard_use_repeat.has_value());
		CHECK(hard_use_repeat->raw_pointer() == hard_use_selected->raw_pointer());
		const FrontendTelemetrySnapshot after_hard_use_repeat = context.telemetrySnapshot();
		CHECK(after_hard_use_repeat.syntax_objects == after_hard_use_selected.syntax_objects);
		CHECK(after_hard_use_repeat.declaration_records == after_hard_use_selected.declaration_records);
		CHECK(after_hard_use_repeat.canonical_type_records == after_hard_use_selected.canonical_type_records);
		CHECK(fixture.parser.get_nodes().size() == hard_use_roots_after);

		std::vector<const void*> roots_before_required_rejected;
		for (const ASTNode& root : fixture.parser.get_nodes()) {
			roots_before_required_rejected.push_back(root.raw_pointer());
		}
		const size_t required_rejected_roots_before = fixture.parser.get_nodes().size();
		const FrontendTelemetrySnapshot before_required_rejected = context.telemetrySnapshot();
		CHECK_FALSE(call_explicit("RequiredHardUseRejectedOwner").has_value());
		const FrontendTelemetrySnapshot after_required_rejected = context.telemetrySnapshot();
		const size_t required_rejected_roots_after = fixture.parser.get_nodes().size();
		REQUIRE(required_rejected_roots_after == required_rejected_roots_before + 1);
		const auto required_root_it = std::find_if(fixture.parser.get_nodes().begin(), fixture.parser.get_nodes().end(),
			[&](const ASTNode& root) {
				return std::find(roots_before_required_rejected.begin(), roots_before_required_rejected.end(), root.raw_pointer()) ==
					roots_before_required_rejected.end();
			});
		REQUIRE(required_root_it != fixture.parser.get_nodes().end());
		CHECK(required_root_it->is<StructDeclarationNode>());
		CHECK_FALSE(required_root_it->is<FunctionDeclarationNode>());
		CHECK(after_required_rejected.syntax_objects > before_required_rejected.syntax_objects);
		CHECK(after_required_rejected.canonical_type_records > before_required_rejected.canonical_type_records);
		CHECK_FALSE(call_explicit("RequiredHardUseRejectedOwner").has_value());
		const FrontendTelemetrySnapshot after_required_rejected_repeat = context.telemetrySnapshot();
		CHECK(after_required_rejected_repeat.syntax_objects == after_required_rejected.syntax_objects);
		CHECK(after_required_rejected_repeat.canonical_type_records == after_required_rejected.canonical_type_records);
		CHECK(fixture.parser.get_nodes().size() == required_rejected_roots_after);
	}

	TEST_CASE("Rolled-back probes clear pointer-keyed sema query caches for reused AST addresses") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const auto make_literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const ASTNode surviving_expression = make_literal(9);
		const void* stale_expression_key = nullptr;
		const void* stale_subscript_key = nullptr;
		fixture.inRolledBackScratchTransaction(context, [&] {
			const ASTNode expression = make_literal(5);
			stale_expression_key = static_cast<const void*>(&expression.as<ExpressionNode>());
			CHECK(fixture.semantic_analysis.analyzeExpressionTypeQuery(expression).hasValue());
			CHECK(fixture.semantic_analysis.getOverloadResolutionArgTypeQuery(expression).state !=
				TypeSpecifierQueryResult::State::NotYetAnalyzed);
			const ASTNode left = make_literal(1);
			const ASTNode right = make_literal(2);
			const ASTNode subscript_node = ASTNode::emplace_node<ExpressionNode>(
				ArraySubscriptNode(left, right, Token(Token::Type::Operator, std::string_view("["), 1, 1, 0)));
			const ArraySubscriptNode& subscript = std::get<ArraySubscriptNode>(subscript_node.as<ExpressionNode>());
			stale_subscript_key = static_cast<const void*>(&subscript);
			fixture.semantic_analysis.markCodegenSynthesizedSubscript(subscript, int_type);
			CHECK(fixture.semantic_analysis.getResolvedOpSubscriptQuery(&subscript).state ==
				ResolvedFunctionQueryResult::State::AnalyzedAbsent);
		});
		const ASTNode reused_expression = make_literal(6);
		CHECK(static_cast<const void*>(&reused_expression.as<ExpressionNode>()) == stale_expression_key);
		CHECK(fixture.semantic_analysis.getOverloadResolutionArgTypeQuery(reused_expression).state ==
			TypeSpecifierQueryResult::State::NotYetAnalyzed);
		const ASTNode reused_left = make_literal(3);
		const ASTNode reused_right = make_literal(4);
		const ASTNode reused_subscript_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(reused_left, reused_right, Token(Token::Type::Operator, std::string_view("["), 1, 1, 0)));
		const ArraySubscriptNode& reused_subscript = std::get<ArraySubscriptNode>(reused_subscript_node.as<ExpressionNode>());
		CHECK(static_cast<const void*>(&reused_subscript) == stale_subscript_key);
		CHECK(fixture.semantic_analysis.getResolvedOpSubscriptQuery(&reused_subscript).state ==
			ResolvedFunctionQueryResult::State::NotYetAnalyzed);
	}

	TEST_CASE("Nested rollback retains surviving normalization markers until the outer rollback") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const auto make_literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const size_t baseline_ast_nodes = gChunkedAnyStorage.size();
		const void* outer_key = nullptr;
		const void* inner_key = nullptr;
		{
			auto outer = context.beginScratchTransaction();
			ASTNode outer_node = make_literal(1);
			outer_key = outer_node.raw_pointer();
			fixture.normalizeExpressionForTest(outer_node);
			CHECK(fixture.isAstNodeNormalizedForTest(outer_node));
			{
				auto inner = context.beginScratchTransaction();
				ASTNode inner_node = make_literal(2);
				inner_key = inner_node.raw_pointer();
				fixture.normalizeExpressionForTest(inner_node);
				CHECK(fixture.isAstNodeNormalizedForTest(inner_node));
				inner.rollback();
			}
			CHECK(gChunkedAnyStorage.containsAddress(outer_key));
			CHECK(fixture.isNormalizedAstKeyForTest(outer_key));
			CHECK_FALSE(fixture.isNormalizedAstKeyForTest(inner_key));
			ASTNode reused_inner_node = make_literal(3);
			CHECK(reused_inner_node.raw_pointer() == inner_key);
			CHECK_FALSE(fixture.isAstNodeNormalizedForTest(reused_inner_node));
			outer.rollback();
		}
		CHECK(gChunkedAnyStorage.size() == baseline_ast_nodes);
		CHECK_FALSE(gChunkedAnyStorage.containsAddress(outer_key));
		CHECK_FALSE(fixture.isNormalizedAstKeyForTest(outer_key));
		CHECK_FALSE(fixture.isNormalizedAstKeyForTest(inner_key));
	}

	TEST_CASE("Deferred front roots preserve order and roll back through publication and token checkpoints") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const auto make_late_variable = [](std::string_view name) {
			const Token name_token(Token::Type::Identifier, name, 1, 1, 0);
			const ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
				TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
			const ASTNode declaration = ASTNode::emplace_node<DeclarationNode>(type_node, name_token);
			return ASTNode::emplace_node<VariableDeclarationNode>(
				declaration, std::nullopt, StorageClass::None);
		};
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const size_t pending_count_before = fixture.pendingSemanticRootCountForTest();
		const ASTNode first = make_late_variable("deferred_front_first");
		const ASTNode second = make_late_variable("deferred_front_second");
		fixture.runScratchTransaction(context, false, [&] {
			fixture.parser.registerLateMaterializedTopLevelNodeFront(first);
			CHECK(fixture.deferredFrontRootCountForTest() == 1);
			CHECK(fixture.hasInstantiatedNodeKeyForTest(first));
			CHECK(fixture.hasPendingSemanticRootKeyForTest(first));
			CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before + 1);
			fixture.parser.registerLateMaterializedTopLevelNodeFront(second);
			CHECK(fixture.deferredFrontRootCountForTest() == 2);
			CHECK(fixture.hasInstantiatedNodeKeyForTest(second));
			CHECK(fixture.hasPendingSemanticRootKeyForTest(second));
			CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before + 2);
		});
		CHECK(fixture.parser.get_nodes().size() == root_count_before);
		CHECK(fixture.deferredFrontRootCountForTest() == 0);
		CHECK_FALSE(fixture.hasInstantiatedNodeKeyForTest(first));
		CHECK_FALSE(fixture.hasInstantiatedNodeKeyForTest(second));
		CHECK_FALSE(fixture.hasPendingSemanticRootKeyForTest(first));
		CHECK_FALSE(fixture.hasPendingSemanticRootKeyForTest(second));
		CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before);

		fixture.runScratchTransaction(context, true, [&] {
			const size_t token_checkpoint = fixture.saveTokenForTest();
			fixture.parser.registerLateMaterializedTopLevelNodeFront(first);
			CHECK(fixture.deferredFrontRootCountForTest() == 1);
			CHECK(fixture.hasInstantiatedNodeKeyForTest(first));
			CHECK(fixture.hasPendingSemanticRootKeyForTest(first));
			fixture.restoreTokenForTest(token_checkpoint);
			fixture.discardTokenForTest(token_checkpoint);
			CHECK(fixture.deferredFrontRootCountForTest() == 0);
			CHECK_FALSE(fixture.hasInstantiatedNodeKeyForTest(first));
			CHECK_FALSE(fixture.hasPendingSemanticRootKeyForTest(first));
			CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before);
		});
		CHECK(fixture.parser.get_nodes().size() == root_count_before);
		CHECK(fixture.deferredFrontRootCountForTest() == 0);

		fixture.runScratchTransaction(context, true, [&] {
			fixture.parser.registerLateMaterializedTopLevelNodeFront(first);
			fixture.parser.registerLateMaterializedTopLevelNodeFront(second);
			CHECK(fixture.deferredFrontRootCountForTest() == 2);
		});
		REQUIRE(fixture.parser.get_nodes().size() == root_count_before + 2);
		CHECK(fixture.parser.get_nodes()[0].raw_pointer() == second.raw_pointer());
		CHECK(fixture.parser.get_nodes()[1].raw_pointer() == first.raw_pointer());
	}

	TEST_CASE("Rollback restores struct participation, readiness, and codegen readiness") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct ReadinessProbe { int value; };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle("ReadinessProbe"));
		REQUIRE(type_info != nullptr);
		StructTypeInfo* struct_info = const_cast<StructTypeInfo*>(type_info->getStructInfo());
		REQUIRE(struct_info != nullptr);
		const size_t codegen_before = fixture.codegenReadyTypeCountForTest();
		fixture.runScratchTransaction(context, false, [&] {
			REQUIRE(!fixture.parser.get_nodes().empty());
			fixture.normalizeTopLevelNodeForTest(fixture.parser.get_nodes().front());
			CHECK(struct_info->entity_participation == StructEntityParticipation::ProgramEntity);
			CHECK(struct_info->semantic_readiness == StructSemanticReadiness::SemaReady);
			CHECK(fixture.isCodegenReadyTypeForTest(*struct_info));
			CHECK(fixture.codegenReadyTypeCountForTest() == codegen_before + 1);
		});
		CHECK(struct_info->entity_participation == StructEntityParticipation::Unclassified);
		CHECK(struct_info->semantic_readiness == StructSemanticReadiness::AwaitingSema);
		CHECK_FALSE(fixture.isCodegenReadyTypeForTest(*struct_info));
		CHECK(fixture.codegenReadyTypeCountForTest() == codegen_before);
	}

	TEST_CASE("Pending receiver-call annotations restore drained entries on rollback") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		fixture.clearPendingReceiverCallAnnotationsForTest();
		const Token callee_token(Token::Type::Identifier, std::string_view("pending_receiver_probe"), 1, 1, 0);
		const TypeSpecifierNode callee_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const DeclarationNode callee_declaration(callee_type, callee_token);
		ASTNode call_node = ASTNode::emplace_node<CallExprNode>(
			CalleeDescriptor::freeFunction(callee_declaration), ChunkedVector<ASTNode>{}, callee_token);
		fixture.queuePendingReceiverCallAnnotationForTest(call_node.as<CallExprNode>());
		CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 1);
		fixture.runScratchTransaction(context, false, [&] {
			fixture.queuePendingReceiverCallAnnotationForTest(call_node.as<CallExprNode>());
			CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 1);
			ASTNode inner_call_node = ASTNode::emplace_node<CallExprNode>(
				CalleeDescriptor::freeFunction(callee_declaration), ChunkedVector<ASTNode>{}, callee_token);
			fixture.queuePendingReceiverCallAnnotationForTest(inner_call_node.as<CallExprNode>());
			CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 2);
			fixture.resolvePendingReceiverCallAnnotationsForTest();
			CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 0);
		});
		CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 1);
		fixture.clearPendingReceiverCallAnnotationsForTest();
	}

	TEST_CASE("Pending receiver annotation validity sweep drops discarded owning functions") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		fixture.clearPendingReceiverCallAnnotationsForTest();
		const Token callee_token(Token::Type::Identifier, std::string_view("pending_receiver_owner_probe"), 1, 1, 0);
		const TypeSpecifierNode callee_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const DeclarationNode callee_declaration(callee_type, callee_token);
		ASTNode call_node = ASTNode::emplace_node<CallExprNode>(
			CalleeDescriptor::freeFunction(callee_declaration), ChunkedVector<ASTNode>{}, callee_token);
		const FunctionDeclarationNode* discarded_owner = reinterpret_cast<const FunctionDeclarationNode*>(&callee_declaration);
		fixture.appendPendingReceiverCallAnnotationForTest(call_node.as<CallExprNode>(), discarded_owner);
		CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 1);
		fixture.rollbackDiscardedAstStateForTest();
		CHECK(fixture.pendingReceiverCallAnnotationCountForTest() == 0);
	}

	TEST_CASE("Pending copy-init annotations restore drained entries on rollback") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		fixture.clearPendingCopyInitAnnotationsForTest();
		const auto make_literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const ASTNode outer_init = make_literal(21);
		fixture.queuePendingCopyInitAnnotationForTest(outer_init);
		CHECK(fixture.pendingCopyInitAnnotationCountForTest() == 1);
		fixture.runScratchTransaction(context, false, [&] {
			const ASTNode inner_init = make_literal(22);
			fixture.queuePendingCopyInitAnnotationForTest(inner_init);
			CHECK(fixture.pendingCopyInitAnnotationCountForTest() == 2);
			fixture.resolvePendingCopyInitAnnotationsForTest();
			CHECK(fixture.pendingCopyInitAnnotationCountForTest() == 0);
		});
		CHECK(fixture.pendingCopyInitAnnotationCountForTest() == 1);
		fixture.clearPendingCopyInitAnnotationsForTest();
	}

	TEST_CASE("Semantic member-template operator probes keep only selected const and non-const materialization") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct PlusConstProbe { template<class V> int operator+(V rhs) const { return 1; } }; "
			"struct PlusMutableProbe { template<class V> int operator+(V rhs) { return 2; } }; "
			"struct PlusAmbiguousLeft { template<class V> int operator+(V rhs) const { return 3; } }; "
			"struct PlusAmbiguousRight { template<class V> int operator+(V rhs) const { return 4; } }; "
			"struct PlusAmbiguousProbe : PlusAmbiguousLeft, PlusAmbiguousRight {}; "
			"struct PlusUnavailableProbe { template<class V> requires (sizeof(V) == 0) int operator+(V rhs) const { return 5; } }; "
			"struct SubscriptConstProbe { template<class V> int operator[](V index) const { return 6; } }; "
			"struct SubscriptMutableProbe { template<class V> int operator[](V index) { return 7; } }; "
			"struct SubscriptAmbiguousLeft { template<class V> int operator[](V index) const { return 8; } }; "
			"struct SubscriptAmbiguousRight { template<class V> int operator[](V index) const { return 9; } }; "
			"struct SubscriptAmbiguousProbe : SubscriptAmbiguousLeft, SubscriptAmbiguousRight {}; "
			"struct SubscriptUnavailableProbe { template<class V> requires (sizeof(V) == 0) int operator[](V index) const { return 10; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const auto make_owner_type = [&](std::string_view name, bool is_const) {
			const TypeInfo* info = findTypeByName(StringTable::getOrInternStringHandle(name));
			REQUIRE(info != nullptr);
			TypeSpecifierNode type(TypeCategory::Struct, TypeQualifier::None, 64, Token{}, is_const ? CVQualifier::Const : CVQualifier::None);
			type.set_type_index(info->registeredTypeIndex());
			tryBindPublishedTypeEntity(type);
			REQUIRE(type.has_type_entity());
			return type;
		};
		const auto make_receiver = [&](std::string_view name, const TypeSpecifierNode& type) {
			fixture.addSemaLocalTypeForTest(StringTable::getOrInternStringHandle(name), type);
			const Token token(Token::Type::Identifier, name, 1, 1, 0);
			return ASTNode::emplace_node<ExpressionNode>(IdentifierNode(token));
		};
		const auto make_int = [&](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const Token bracket_token(Token::Type::Operator, std::string_view("["), 1, 1, 0);
		fixture.pushSemaScopeForTest();
		auto scope_guard = ScopeGuard([&]() {
			fixture.popSemaScopeForTest();
		});
		const TypeSpecifierNode plus_const_type = make_owner_type("PlusConstProbe", true);
		const TypeSpecifierNode plus_mutable_type = make_owner_type("PlusMutableProbe", false);
		const TypeSpecifierNode plus_ambiguous_type = make_owner_type("PlusAmbiguousProbe", false);
		const TypeSpecifierNode plus_unavailable_type = make_owner_type("PlusUnavailableProbe", false);
		const TypeSpecifierNode plus_const_receiver_type = make_owner_type("PlusMutableProbe", true);
		const ASTNode plus_const_lhs = make_receiver("plus_const_receiver", plus_const_type);
		const ASTNode plus_mutable_lhs = make_receiver("plus_mutable_receiver", plus_mutable_type);
		const ASTNode plus_ambiguous_lhs = make_receiver("plus_ambiguous_receiver", plus_ambiguous_type);
		const ASTNode plus_unavailable_lhs = make_receiver("plus_unavailable_receiver", plus_unavailable_type);
		const ASTNode plus_const_mutable_lhs = make_receiver("plus_const_mutable_receiver", plus_const_receiver_type);
		const ASTNode plus_rhs = make_int(4);
		BinaryOperatorNode plus_const_bin(plus_token, plus_const_lhs, plus_rhs);
		BinaryOperatorNode plus_mutable_bin(plus_token, plus_mutable_lhs, plus_rhs);
		BinaryOperatorNode plus_ambiguous_bin(plus_token, plus_ambiguous_lhs, plus_rhs);
		BinaryOperatorNode plus_unavailable_bin(plus_token, plus_unavailable_lhs, plus_rhs);
		BinaryOperatorNode plus_const_mutable_bin(plus_token, plus_const_mutable_lhs, plus_rhs);

		const FrontendTelemetrySnapshot before_plus_const = context.telemetrySnapshot();
		const OperatorOverloadResult plus_const_result = fixture.resolveBinaryOperatorTemplateForTest(
			plus_const_bin, OverloadableOperator::Plus, plus_const_type, int_type);
		REQUIRE(plus_const_result.has_match);
		CHECK_FALSE(plus_const_result.is_ambiguous);
		REQUIRE(plus_const_result.member_overload != nullptr);
		const StructMemberFunction* plus_const_member = plus_const_result.member_overload;
		const FrontendTelemetrySnapshot after_plus_const = context.telemetrySnapshot();
		CHECK(after_plus_const.syntax_objects > before_plus_const.syntax_objects);
		const OperatorOverloadResult plus_const_repeat = fixture.resolveBinaryOperatorTemplateForTest(
			plus_const_bin, OverloadableOperator::Plus, plus_const_type, int_type);
		REQUIRE(plus_const_repeat.has_match);
		CHECK(plus_const_repeat.member_overload == plus_const_member);
		const FrontendTelemetrySnapshot after_plus_const_repeat = context.telemetrySnapshot();
		CHECK(after_plus_const_repeat.syntax_objects == after_plus_const.syntax_objects);
		CHECK(after_plus_const_repeat.declaration_records == after_plus_const.declaration_records);
		CHECK(after_plus_const_repeat.canonical_type_records == after_plus_const.canonical_type_records);

		const FrontendTelemetrySnapshot before_plus_mutable = context.telemetrySnapshot();
		const OperatorOverloadResult plus_mutable_result = fixture.resolveBinaryOperatorTemplateForTest(
			plus_mutable_bin, OverloadableOperator::Plus, plus_mutable_type, int_type);
		REQUIRE(plus_mutable_result.has_match);
		CHECK_FALSE(plus_mutable_result.is_ambiguous);
		REQUIRE(plus_mutable_result.member_overload != nullptr);
		const FrontendTelemetrySnapshot after_plus_mutable = context.telemetrySnapshot();
		CHECK(after_plus_mutable.syntax_objects > before_plus_mutable.syntax_objects);

		const FrontendTelemetrySnapshot before_plus_ambiguous = context.telemetrySnapshot();
		const size_t plus_ambiguous_roots = fixture.parser.get_nodes().size();
		const OperatorOverloadResult plus_ambiguous_result = fixture.resolveBinaryOperatorTemplateForTest(
			plus_ambiguous_bin, OverloadableOperator::Plus, plus_ambiguous_type, int_type);
		CHECK(plus_ambiguous_result.is_ambiguous);
		CHECK_FALSE(plus_ambiguous_result.has_match);
		const FrontendTelemetrySnapshot after_plus_ambiguous = context.telemetrySnapshot();
		CHECK(after_plus_ambiguous.syntax_objects == before_plus_ambiguous.syntax_objects);
		CHECK(after_plus_ambiguous.declaration_records == before_plus_ambiguous.declaration_records);
		CHECK(after_plus_ambiguous.entity_records == before_plus_ambiguous.entity_records);
		CHECK(after_plus_ambiguous.canonical_type_records == before_plus_ambiguous.canonical_type_records);
		CHECK(after_plus_ambiguous.template_declaration_records == before_plus_ambiguous.template_declaration_records);
		CHECK(after_plus_ambiguous.semantic_expression_result_records == before_plus_ambiguous.semantic_expression_result_records);
		CHECK(fixture.parser.get_nodes().size() == plus_ambiguous_roots);

		const FrontendTelemetrySnapshot before_plus_unavailable = context.telemetrySnapshot();
		const OperatorOverloadResult plus_unavailable_result = fixture.resolveBinaryOperatorTemplateForTest(
			plus_unavailable_bin, OverloadableOperator::Plus, plus_unavailable_type, int_type);
		CHECK_FALSE(plus_unavailable_result.has_match);
		CHECK_FALSE(plus_unavailable_result.is_ambiguous);
		const FrontendTelemetrySnapshot after_plus_unavailable = context.telemetrySnapshot();
		CHECK(after_plus_unavailable.syntax_objects == before_plus_unavailable.syntax_objects);
		CHECK(after_plus_unavailable.declaration_records == before_plus_unavailable.declaration_records);
		CHECK(after_plus_unavailable.canonical_type_records == before_plus_unavailable.canonical_type_records);

		const FrontendTelemetrySnapshot before_plus_const_mismatch = context.telemetrySnapshot();
		const size_t plus_const_mismatch_roots = fixture.parser.get_nodes().size();
		CHECK_THROWS_AS(
			(void)fixture.resolveBinaryOperatorTemplateForTest(
				plus_const_mutable_bin, OverloadableOperator::Plus, plus_const_receiver_type, int_type),
			CompileError);
		const FrontendTelemetrySnapshot after_plus_const_mismatch = context.telemetrySnapshot();
		CHECK(after_plus_const_mismatch.syntax_objects == before_plus_const_mismatch.syntax_objects);
		CHECK(after_plus_const_mismatch.declaration_records == before_plus_const_mismatch.declaration_records);
		CHECK(after_plus_const_mismatch.canonical_type_records == before_plus_const_mismatch.canonical_type_records);
		CHECK(fixture.parser.get_nodes().size() == plus_const_mismatch_roots);

		const TypeSpecifierNode subscript_const_type = make_owner_type("SubscriptConstProbe", true);
		const TypeSpecifierNode subscript_mutable_type = make_owner_type("SubscriptMutableProbe", false);
		const TypeSpecifierNode subscript_ambiguous_type = make_owner_type("SubscriptAmbiguousProbe", true);
		const TypeSpecifierNode subscript_unavailable_type = make_owner_type("SubscriptUnavailableProbe", true);
		const TypeSpecifierNode subscript_const_mutable_type = make_owner_type("SubscriptMutableProbe", true);
		const ASTNode subscript_const_lhs = make_receiver("subscript_const_receiver", subscript_const_type);
		const ASTNode subscript_mutable_lhs = make_receiver("subscript_mutable_receiver", subscript_mutable_type);
		const ASTNode subscript_ambiguous_lhs = make_receiver("subscript_ambiguous_receiver", subscript_ambiguous_type);
		const ASTNode subscript_unavailable_lhs = make_receiver("subscript_unavailable_receiver", subscript_unavailable_type);
		const ASTNode subscript_const_mutable_lhs = make_receiver("subscript_const_mutable_receiver", subscript_const_mutable_type);
		const ASTNode subscript_index = make_int(2);
		const ASTNode subscript_const_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(subscript_const_lhs, subscript_index, bracket_token));
		const ASTNode subscript_mutable_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(subscript_mutable_lhs, subscript_index, bracket_token));
		const ASTNode subscript_ambiguous_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(subscript_ambiguous_lhs, subscript_index, bracket_token));
		const ASTNode subscript_unavailable_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(subscript_unavailable_lhs, subscript_index, bracket_token));
		const ASTNode subscript_const_mutable_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(subscript_const_mutable_lhs, subscript_index, bracket_token));
		const auto& subscript_const = std::get<ArraySubscriptNode>(subscript_const_node.as<ExpressionNode>());
		const auto& subscript_mutable = std::get<ArraySubscriptNode>(subscript_mutable_node.as<ExpressionNode>());
		const auto& subscript_ambiguous = std::get<ArraySubscriptNode>(subscript_ambiguous_node.as<ExpressionNode>());
		const auto& subscript_unavailable = std::get<ArraySubscriptNode>(subscript_unavailable_node.as<ExpressionNode>());
		const auto& subscript_const_mutable = std::get<ArraySubscriptNode>(subscript_const_mutable_node.as<ExpressionNode>());

		const FrontendTelemetrySnapshot before_subscript_const = context.telemetrySnapshot();
		fixture.resolveSubscriptOperatorForTest(subscript_const);
		const ResolvedFunctionQueryResult subscript_const_result = fixture.resolvedSubscriptQueryForTest(&subscript_const);
		REQUIRE(subscript_const_result.hasValue());
		REQUIRE(subscript_const_result.function != nullptr);
		CHECK(subscript_const_result.function->is_const_member_function());
		const FunctionDeclarationNode* subscript_const_function = subscript_const_result.function;
		const FrontendTelemetrySnapshot after_subscript_const = context.telemetrySnapshot();
		CHECK(after_subscript_const.syntax_objects > before_subscript_const.syntax_objects);
		fixture.resolveSubscriptOperatorForTest(subscript_const);
		const ResolvedFunctionQueryResult subscript_const_repeat = fixture.resolvedSubscriptQueryForTest(&subscript_const);
		REQUIRE(subscript_const_repeat.hasValue());
		CHECK(subscript_const_repeat.function == subscript_const_function);
		const FrontendTelemetrySnapshot after_subscript_const_repeat = context.telemetrySnapshot();
		CHECK(after_subscript_const_repeat.syntax_objects == after_subscript_const.syntax_objects);
		CHECK(after_subscript_const_repeat.declaration_records == after_subscript_const.declaration_records);

		const FrontendTelemetrySnapshot before_subscript_mutable = context.telemetrySnapshot();
		fixture.resolveSubscriptOperatorForTest(subscript_mutable);
		const ResolvedFunctionQueryResult subscript_mutable_result = fixture.resolvedSubscriptQueryForTest(&subscript_mutable);
		REQUIRE(subscript_mutable_result.hasValue());
		REQUIRE(subscript_mutable_result.function != nullptr);
		CHECK_FALSE(subscript_mutable_result.function->is_const_member_function());
		const FrontendTelemetrySnapshot after_subscript_mutable = context.telemetrySnapshot();
		CHECK(after_subscript_mutable.syntax_objects > before_subscript_mutable.syntax_objects);

		const FrontendTelemetrySnapshot before_subscript_ambiguous = context.telemetrySnapshot();
		const size_t subscript_ambiguous_roots = fixture.parser.get_nodes().size();
		CHECK_THROWS_AS(fixture.resolveSubscriptOperatorForTest(subscript_ambiguous), CompileError);
		const FrontendTelemetrySnapshot after_subscript_ambiguous = context.telemetrySnapshot();
		CHECK(after_subscript_ambiguous.syntax_objects == before_subscript_ambiguous.syntax_objects);
		CHECK(after_subscript_ambiguous.declaration_records == before_subscript_ambiguous.declaration_records);
		CHECK(after_subscript_ambiguous.canonical_type_records == before_subscript_ambiguous.canonical_type_records);
		CHECK(fixture.parser.get_nodes().size() == subscript_ambiguous_roots);

		const FrontendTelemetrySnapshot before_subscript_unavailable = context.telemetrySnapshot();
		fixture.resolveSubscriptOperatorForTest(subscript_unavailable);
		const ResolvedFunctionQueryResult subscript_unavailable_result = fixture.resolvedSubscriptQueryForTest(&subscript_unavailable);
		CHECK(subscript_unavailable_result.state == ResolvedFunctionQueryResult::State::AnalyzedAbsent);
		const FrontendTelemetrySnapshot after_subscript_unavailable = context.telemetrySnapshot();
		CHECK(after_subscript_unavailable.syntax_objects == before_subscript_unavailable.syntax_objects);
		CHECK(after_subscript_unavailable.declaration_records == before_subscript_unavailable.declaration_records);
		CHECK(after_subscript_unavailable.canonical_type_records == before_subscript_unavailable.canonical_type_records);

		const FrontendTelemetrySnapshot before_subscript_mismatch = context.telemetrySnapshot();
		const size_t subscript_mismatch_roots = fixture.parser.get_nodes().size();
		CHECK_THROWS_AS(fixture.resolveSubscriptOperatorForTest(subscript_const_mutable), CompileError);
		const FrontendTelemetrySnapshot after_subscript_mismatch = context.telemetrySnapshot();
		CHECK(after_subscript_mismatch.syntax_objects == before_subscript_mismatch.syntax_objects);
		CHECK(after_subscript_mismatch.declaration_records == before_subscript_mismatch.declaration_records);
		CHECK(after_subscript_mismatch.canonical_type_records == before_subscript_mismatch.canonical_type_records);
		CHECK(fixture.parser.get_nodes().size() == subscript_mismatch_roots);
	}

	TEST_CASE("Required hard-use replay survives outer rollback, nested commits, cached repeats, and multiple defaults") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"template<int N> struct RequiredReplayRecordA { using type = int; }; "
			"template<int N> struct RequiredReplayRecordB { using type = int; }; "
			"template<int N> struct RequiredReplayRecordC { using type = int; }; "
			"template<int N> struct RequiredReplayRecordD { using type = int; }; "
			"template<int N> struct RequiredReplayRecordE { using type = int; }; "
			"template<int N> struct RequiredReplayLeaf { char bytes[N]; }; "
			"template<int N> struct RequiredReplayFactory { using type = RequiredReplayLeaf<N>; }; "
			"template<int N> struct RequiredReplayPrefixRecord { using type = int; }; "
			"struct HardUseSingleReplayOwner { template<class T, class U = typename RequiredReplayRecordA<sizeof(T)>::type> "
			"int pick(T value) { return static_cast<int>(sizeof(T)); } }; "
			"struct HardUseCachedReplayOwner { template<class T, class U = typename RequiredReplayRecordB<sizeof(T)>::type> "
			"int pick(T value) { return static_cast<int>(sizeof(T)); } }; "
			"struct HardUseNestedReplayOwner { template<class T, class U = typename RequiredReplayRecordC<sizeof(T)>::type> "
			"int pick(T value) { return static_cast<int>(sizeof(T)); } }; "
			"struct RequiredReplayChainOwner { template<class T, class U = typename RequiredReplayRecordD<sizeof(T)>::type, "
			"class V = typename RequiredReplayRecordE<sizeof(T)>::type> int pick(T value) requires (sizeof(T) == 0) { return 0; } }; "
			"struct RequiredReplayTypedPrefixOwner { template<class T, class U = typename RequiredReplayFactory<sizeof(T)>::type, "
			"class V = typename RequiredReplayPrefixRecord<sizeof(U)>::type> int pick(T value) requires (sizeof(T) == 0) { return 0; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeSpecifierNode short_type(TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None);
		TemplateArgumentVector explicit_args;
		explicit_args.push_back(TemplateTypeArg(short_type));
		const auto call_explicit = [&](std::string_view owner) {
			return template_engine.tryInstantiateMemberFunctionTemplateExplicit(owner, "pick", explicit_args);
		};
		const auto root_count = [&]() {
			return fixture.parser.get_nodes().size();
		};
		const auto count_struct_roots = [&]() {
			size_t count = 0;
			for (const ASTNode& root : fixture.parser.get_nodes()) {
				if (root.is<StructDeclarationNode>()) {
					++count;
				}
			}
			return count;
		};

		const size_t single_roots_before = root_count();
		fixture.inRolledBackScratchTransaction(context, [&] {
			REQUIRE(call_explicit("HardUseSingleReplayOwner").has_value());
		});
		CHECK(root_count() == single_roots_before + 1);

		const size_t cached_roots_before = root_count();
		fixture.inRolledBackScratchTransaction(context, [&] {
			const std::optional<ASTNode> first = call_explicit("HardUseCachedReplayOwner");
			REQUIRE(first.has_value());
			const std::optional<ASTNode> second = call_explicit("HardUseCachedReplayOwner");
			REQUIRE(second.has_value());
			CHECK(second->raw_pointer() == first->raw_pointer());
		});
		CHECK(root_count() == cached_roots_before + 1);

		const size_t nested_roots_before = root_count();
		fixture.inRolledBackScratchTransaction(context, [&] {
			fixture.runScratchTransaction(context, true, [&] {
				REQUIRE(call_explicit("HardUseNestedReplayOwner").has_value());
			});
		});
		CHECK(root_count() == nested_roots_before + 1);

		const size_t chain_roots_before = root_count();
		const size_t chain_structs_before = count_struct_roots();
		fixture.inRolledBackScratchTransaction(context, [&] {
			CHECK_FALSE(call_explicit("RequiredReplayChainOwner").has_value());
		});
		CHECK(root_count() == chain_roots_before + 2);
		CHECK(count_struct_roots() == chain_structs_before + 2);

		const size_t typed_roots_before = root_count();
		fixture.inRolledBackScratchTransaction(context, [&] {
			CHECK_FALSE(call_explicit("RequiredReplayTypedPrefixOwner").has_value());
		});
		CHECK(root_count() >= typed_roots_before + 3);
	}

	TEST_CASE("Failed required default replay throws instead of silently dropping the publication") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const Token param_token(Token::Type::Identifier, std::string_view("ReplayFailureParam"), 1, 1, 0);
		TemplateParameterNode invalid_param(StringTable::getOrInternStringHandle("ReplayFailureParam"), param_token);
		invalid_param.set_default_value(ASTNode{});
		std::vector<TemplateParameterNode> params;
		params.push_back(invalid_param);
		TemplateArgumentVector args;
		args.push_back(TemplateTypeArg::makeType(nativeTypeIndex(TypeCategory::Int)));
		CHECK_THROWS_AS(fixture.runScratchTransaction(context, false, [&] {
			fixture.recordRequiredDefaultArgPublicationForTest(
				params[0], std::span<const TemplateParameterNode>(params.data(), params.size()),
				std::span<const TemplateTypeArg>(args.data(), args.size()));
		}), InternalError);
		CHECK(fixture.pendingRequiredDefaultArgReplayCountForTest() == 0);
		CHECK_NOTHROW(fixture.runDestructorRollbackScratchTransaction(context, [&] {
			fixture.recordRequiredDefaultArgPublicationForTest(
				params[0], std::span<const TemplateParameterNode>(params.data(), params.size()),
				std::span<const TemplateTypeArg>(args.data(), args.size()));
		}));
		CHECK(fixture.pendingRequiredDefaultArgReplayCountForTest() == 1);
		CHECK_THROWS_AS(fixture.runScratchTransaction(context, true, [] {}), InternalError);
		CHECK(fixture.pendingRequiredDefaultArgReplayCountForTest() == 0);
	}

	TEST_CASE("Rolled-back pointer cache writes invalidate surviving AST keys safely") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const auto make_literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const TypeSpecifierNode long_long_type(TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		const ASTNode surviving_expression = make_literal(4);
		CHECK(fixture.semantic_analysis.analyzeExpressionTypeQuery(surviving_expression).hasValue());
		fixture.cacheOverloadResolutionArgTypeForTest(surviving_expression, int_type);
		const ASTNode left = make_literal(1);
		const ASTNode right = make_literal(2);
		const ASTNode subscript_node = ASTNode::emplace_node<ExpressionNode>(
			ArraySubscriptNode(left, right, Token(Token::Type::Operator, std::string_view("["), 1, 1, 0)));
		const ArraySubscriptNode& subscript = std::get<ArraySubscriptNode>(subscript_node.as<ExpressionNode>());
		const Token function_token(Token::Type::Identifier, std::string_view("cache_subscript_target"), 1, 1, 0);
		DeclarationNode function_declaration(int_type, function_token);
		const ASTNode function_node = ASTNode::emplace_node<FunctionDeclarationNode>(function_declaration, "CacheSubscriptOwner");
		const FunctionDeclarationNode* original_function = &function_node.as<FunctionDeclarationNode>();
		fixture.setResolvedSubscriptCacheForTest(subscript, original_function);
		CHECK(fixture.semantic_analysis.getResolvedOpSubscriptQuery(&subscript).function == original_function);
		const FunctionDeclarationNode* stale_function = nullptr;
		fixture.inRolledBackScratchTransaction(context, [&] {
			fixture.cacheOverloadResolutionArgTypeForTest(surviving_expression, long_long_type);
			const TypeSpecifierQueryResult overwritten = fixture.semantic_analysis.getOverloadResolutionArgTypeQuery(surviving_expression);
			REQUIRE(overwritten.hasValue());
			REQUIRE(overwritten.type.has_value());
			CHECK(overwritten.type->type() == TypeCategory::LongLong);
			const ASTNode stale_node = ASTNode::emplace_node<FunctionDeclarationNode>(function_declaration, "StaleSubscriptOwner");
			stale_function = &stale_node.as<FunctionDeclarationNode>();
			fixture.setResolvedSubscriptCacheForTest(subscript, stale_function);
			CHECK(fixture.semantic_analysis.getResolvedOpSubscriptQuery(&subscript).function == stale_function);
		});
		CHECK(stale_function != nullptr);
		const TypeSpecifierQueryResult surviving_query = fixture.semantic_analysis.getOverloadResolutionArgTypeQuery(surviving_expression);
		CHECK(surviving_query.state != TypeSpecifierQueryResult::State::Available);
		const std::optional<TypeSpecifierNode> recomputed = fixture.semantic_analysis.getOverloadResolutionArgType(surviving_expression);
		REQUIRE(recomputed.has_value());
		CHECK(recomputed->type() == TypeCategory::Int);
		CHECK(fixture.semantic_analysis.getResolvedOpSubscriptQuery(&subscript).state ==
			ResolvedFunctionQueryResult::State::NotYetAnalyzed);
	}

	TEST_CASE("Rollback truncates ODR special-member records and cast-info table entries") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const StringHandle owner_name = StringTable::getOrInternStringHandle("OdrRollbackOwner");
		StructTypeInfo struct_info(owner_name, AccessSpecifier::Public, false, NamespaceRegistry::GLOBAL_NAMESPACE);
		const TypeId owner_type_id{77};
		const auto make_literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const size_t odr_before = fixture.odrUsedSpecialMemberCountForTest();
		const size_t cast_before = fixture.castInfoTableCountForTest();
		fixture.inRolledBackScratchTransaction(context, [&] {
			fixture.recordOdrUsedSpecialMemberForTest(
				owner_type_id, struct_info, SpecialMemberKind::CopyConstructor, make_literal(5));
			CHECK(fixture.odrUsedSpecialMemberCountForTest() == odr_before + 1);
			fixture.allocateCastInfoForTest();
			fixture.allocateCastInfoForTest();
			CHECK(fixture.castInfoTableCountForTest() == cast_before + 2);
			fixture.runScratchTransaction(context, true, [&] {
				fixture.allocateCastInfoForTest();
				CHECK(fixture.castInfoTableCountForTest() == cast_before + 3);
			});
			CHECK(fixture.castInfoTableCountForTest() == cast_before + 3);
		});
		CHECK(fixture.odrUsedSpecialMemberCountForTest() == odr_before);
		CHECK(fixture.castInfoTableCountForTest() == cast_before);
		const ASTNode surviving_declaration = make_literal(6);
		fixture.recordOdrUsedSpecialMemberForTest(
			owner_type_id, struct_info, SpecialMemberKind::CopyConstructor, surviving_declaration);
		CHECK(fixture.odrUsedSpecialMemberCountForTest() == odr_before + 1);
	}

	TEST_CASE("Nested token restore ignores deferred-root counts from closed checkpoints") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const auto make_late_variable = [](std::string_view name) {
			const Token name_token(Token::Type::Identifier, name, 1, 1, 0);
			const ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
				TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
			const ASTNode declaration = ASTNode::emplace_node<DeclarationNode>(type_node, name_token);
			return ASTNode::emplace_node<VariableDeclarationNode>(declaration, std::nullopt, StorageClass::None);
		};
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const size_t pending_count_before = fixture.pendingSemanticRootCountForTest();
		const ASTNode parent_root = make_late_variable("deferred_parent_checkpoint");
		const ASTNode child_root = make_late_variable("deferred_child_checkpoint");
		size_t inner_token = 0;
		fixture.runScratchTransaction(context, false, [&] {
			fixture.parser.registerLateMaterializedTopLevelNodeFront(parent_root);
			fixture.runScratchTransaction(context, true, [&] {
				inner_token = fixture.saveTokenForTest();
				fixture.parser.registerLateMaterializedTopLevelNodeFront(child_root);
			});
			CHECK(fixture.deferredFrontRootCountForTest() == 2);
			CHECK(fixture.hasInstantiatedNodeKeyForTest(parent_root));
			CHECK(fixture.hasInstantiatedNodeKeyForTest(child_root));
			fixture.restoreTokenForTest(inner_token);
			fixture.forgetSavedTokenForTest(inner_token);
			CHECK(fixture.deferredFrontRootCountForTest() == 2);
			CHECK(fixture.hasInstantiatedNodeKeyForTest(parent_root));
			CHECK(fixture.hasInstantiatedNodeKeyForTest(child_root));
			CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before + 2);
		});
		CHECK(fixture.parser.get_nodes().size() == root_count_before);
		CHECK(fixture.deferredFrontRootCountForTest() == 0);
		CHECK_FALSE(fixture.hasInstantiatedNodeKeyForTest(parent_root));
		CHECK_FALSE(fixture.hasInstantiatedNodeKeyForTest(child_root));
		CHECK(fixture.pendingSemanticRootCountForTest() == pending_count_before);
	}

	TEST_CASE("Scratch rollback restores virtual member vtable pointers and member addresses") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct VirtualBase { virtual int f() { return 1; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* type_info = findTypeByName(StringTable::getOrInternStringHandle("VirtualBase"));
		REQUIRE(type_info != nullptr);
		StructTypeInfo* struct_info = const_cast<StructTypeInfo*>(type_info->getStructInfo());
		REQUIRE(struct_info != nullptr);
		REQUIRE(!struct_info->member_functions.empty());
		CHECK(struct_info->rebuildVTable());
		REQUIRE(struct_info->has_vtable);
		const size_t initial_member_count = struct_info->member_functions.size();
		const StructMemberFunction* surviving_member = &struct_info->member_functions.front();
		const void* surviving_declaration = surviving_member->function_decl.raw_pointer();
		const std::vector<const StructMemberFunction*> initial_vtable = struct_info->vtable;
		const bool initial_is_abstract = struct_info->is_abstract;
		const std::string_view initial_vtable_symbol = struct_info->vtable_symbol;
		const StructMemberFunction* appended_member = nullptr;
		fixture.inRolledBackScratchTransaction(context, [&] {
			Token member_token(Token::Type::Identifier, std::string_view("g"), 1, 1, 0);
			ASTNode return_type = ASTNode::emplace_node<TypeSpecifierNode>(
				TypeCategory::Int, TypeQualifier::None, 32, member_token, CVQualifier::None);
			ASTNode member_decl = ASTNode::emplace_node<DeclarationNode>(return_type, member_token);
			ASTNode member_function = ASTNode::emplace_node<FunctionDeclarationNode>(member_decl.as<DeclarationNode>(), "VirtualBase");
			struct_info->addMemberFunction(member_token.handle(), member_function, AccessSpecifier::Public, true, false, false, false);
			REQUIRE(struct_info->member_functions.size() == initial_member_count + 1);
			appended_member = &struct_info->member_functions.back();
			REQUIRE(struct_info->rebuildVTable());
			CHECK(struct_info->vtable.size() == initial_vtable.size() + 1);
			CHECK(std::find(struct_info->vtable.begin(), struct_info->vtable.end(), appended_member) != struct_info->vtable.end());
		});
		REQUIRE(appended_member != nullptr);
		CHECK(struct_info->member_functions.size() == initial_member_count);
		CHECK(&struct_info->member_functions.front() == surviving_member);
		CHECK(surviving_member->function_decl.raw_pointer() == surviving_declaration);
		CHECK(struct_info->vtable.size() == initial_vtable.size());
		for (size_t index = 0; index < initial_vtable.size(); ++index) {
			CHECK(struct_info->vtable[index] == initial_vtable[index]);
		}
		CHECK(std::find(struct_info->vtable.begin(), struct_info->vtable.end(), appended_member) == struct_info->vtable.end());
		CHECK(struct_info->has_vtable);
		CHECK(struct_info->is_abstract == initial_is_abstract);
		CHECK(struct_info->vtable_symbol == initial_vtable_symbol);
	}

	TEST_CASE("Conversion template probes reuse selected signatures and roll back rejected candidates") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"template<class T> concept AtLeastTwoByteProbe = sizeof(T) >= 2; "
			"template<class T> concept ExactFourByteProbe = sizeof(T) == 4; "
			"struct SelectedConversionProbe { "
			"template<AtLeastTwoByteProbe T> operator T() const { return static_cast<T>(7); } "
			"template<AtLeastTwoByteProbe T> requires ExactFourByteProbe<T> operator T() const { return static_cast<T>(9); } "
			"}; "
			"struct RejectedConversionProbe { "
			"template<class T> requires ExactFourByteProbe<T> operator T() const { return T{}; } "
			"}; "
			"struct AmbiguousConversionProbeA { template<class T> operator T() const { return T{}; } }; "
			"struct AmbiguousConversionProbeB { template<class T> operator T() const { return T{}; } }; "
			"struct AmbiguousConversionProbeSource : AmbiguousConversionProbeA, AmbiguousConversionProbeB {};";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const auto make_source_type = [&](std::string_view name) {
			const TypeInfo* info = findTypeByName(StringTable::getOrInternStringHandle(name));
			REQUIRE(info != nullptr);
			TypeSpecifierNode type(TypeCategory::Struct, TypeQualifier::None, 8, Token{}, CVQualifier::None);
			type.set_type_index(info->registeredTypeIndex());
			tryBindPublishedTypeEntity(type);
			REQUIRE(type.has_type_entity());
			return type;
		};
		const TypeSpecifierNode int_target(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const TypeSpecifierNode short_target(TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None);
		const ASTNode argument = ASTNode::emplace_node<ExpressionNode>(
			IdentifierNode(Token(Token::Type::Identifier, std::string_view("source"), 0, 0, 0)));
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		// Each conversion result still materializes helper syntax records classified
		// as SyntaxAstFamily::Other; every typed syntax family and the declaration,
		// entity, canonical, template and semantic-result state must stay stable.
		const auto check_non_other_syntax_families_unchanged = [](const FrontendTelemetrySnapshot& before_snapshot,
			const FrontendTelemetrySnapshot& after_snapshot) {
			for (size_t family = 0; family < static_cast<size_t>(SyntaxAstFamily::Other); ++family) {
				CHECK(after_snapshot.syntax_family_counts[family] == before_snapshot.syntax_family_counts[family]);
			}
		};

		const TypeSpecifierNode selected_source = make_source_type("SelectedConversionProbe");
		const FrontendTelemetrySnapshot selected_before = context.telemetrySnapshot();
		const ArgumentConversionInfo selected_first = fixture.semantic_analysis.buildCallArgumentConversion(selected_source, int_target, &argument);
		REQUIRE(selected_first.is_valid);
		CHECK(selected_first.rank == ConversionRank::UserDefined);
		CHECK(selected_first.user_defined_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		const FrontendTelemetrySnapshot selected_after_first = context.telemetrySnapshot();
		CHECK(selected_after_first.syntax_objects > selected_before.syntax_objects);
		CHECK(selected_after_first.declaration_records >= selected_before.declaration_records);
		FrontendTelemetrySnapshot selected_previous = selected_after_first;
		for (int probe = 0; probe < 2; ++probe) {
			const ArgumentConversionInfo repeated =
				fixture.semantic_analysis.buildCallArgumentConversion(selected_source, int_target, &argument);
			REQUIRE(repeated.is_valid);
			CHECK(sameUserDefinedConversionIdentity(selected_first, repeated));
			const FrontendTelemetrySnapshot after_repeat = context.telemetrySnapshot();
			check_non_other_syntax_families_unchanged(selected_previous, after_repeat);
			CHECK(after_repeat.declaration_records == selected_previous.declaration_records);
			CHECK(after_repeat.entity_records == selected_previous.entity_records);
			CHECK(after_repeat.canonical_type_records == selected_previous.canonical_type_records);
			CHECK(after_repeat.dependent_expression_records == selected_previous.dependent_expression_records);
			CHECK(after_repeat.template_declaration_records == selected_previous.template_declaration_records);
			CHECK(after_repeat.semantic_expression_result_records == selected_previous.semantic_expression_result_records);
			selected_previous = after_repeat;
		}

		const TypeSpecifierNode rejected_source = make_source_type("RejectedConversionProbe");
		const FrontendTelemetrySnapshot rejected_before = context.telemetrySnapshot();
		const size_t rejected_slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t rejected_result_count = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			(void)fixture.semantic_analysis.buildCallArgumentConversion(rejected_source, short_target, &argument);
			const FrontendTelemetrySnapshot after_rejected = context.telemetrySnapshot();
			check_non_other_syntax_families_unchanged(rejected_before, after_rejected);
			CHECK(after_rejected.declaration_records == rejected_before.declaration_records);
			CHECK(after_rejected.entity_records == rejected_before.entity_records);
			CHECK(after_rejected.canonical_type_records == rejected_before.canonical_type_records);
			CHECK(after_rejected.dependent_expression_records == rejected_before.dependent_expression_records);
			CHECK(after_rejected.template_declaration_records == rejected_before.template_declaration_records);
			CHECK(after_rejected.semantic_expression_result_records == rejected_before.semantic_expression_result_records);
			CHECK(context.semanticExpressionResults().size() == rejected_result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == rejected_slot_mark);
		}

		const TypeSpecifierNode ambiguous_source = make_source_type("AmbiguousConversionProbeSource");
		const FrontendTelemetrySnapshot ambiguous_before = context.telemetrySnapshot();
		const size_t ambiguous_slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t ambiguous_result_count = context.semanticExpressionResults().size();
		for (int probe = 0; probe < 2; ++probe) {
			const ArgumentConversionInfo ambiguous = fixture.semantic_analysis.buildCallArgumentConversion(ambiguous_source, int_target, &argument);
			REQUIRE(ambiguous.is_valid);
			CHECK(ambiguous.rank == ConversionRank::UserDefined);
			const FrontendTelemetrySnapshot after_ambiguous = context.telemetrySnapshot();
			check_non_other_syntax_families_unchanged(ambiguous_before, after_ambiguous);
			CHECK(after_ambiguous.declaration_records == ambiguous_before.declaration_records);
			CHECK(after_ambiguous.entity_records == ambiguous_before.entity_records);
			CHECK(after_ambiguous.canonical_type_records == ambiguous_before.canonical_type_records);
			CHECK(after_ambiguous.dependent_expression_records == ambiguous_before.dependent_expression_records);
			CHECK(after_ambiguous.template_declaration_records == ambiguous_before.template_declaration_records);
			CHECK(after_ambiguous.semantic_expression_result_records == ambiguous_before.semantic_expression_result_records);
			CHECK(context.semanticExpressionResults().size() == ambiguous_result_count);
			CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == ambiguous_slot_mark);
		}
		CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
		CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
	}

	TEST_CASE("Best user-defined conversion rolls back losing template winner and handles no-template sources") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"struct MixedConversionProbe { "
			"operator int() const { return 7; } "
			"template<class T> operator T() const { return static_cast<T>(9); } "
			"}; "
			"struct NonTemplateConversionProbe { operator int() const { return 5; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const auto make_source_type = [&](std::string_view name) {
			const TypeInfo* info = findTypeByName(StringTable::getOrInternStringHandle(name));
			REQUIRE(info != nullptr);
			TypeSpecifierNode type(TypeCategory::Struct, TypeQualifier::None, 8, Token{}, CVQualifier::None);
			type.set_type_index(info->registeredTypeIndex());
			tryBindPublishedTypeEntity(type);
			REQUIRE(type.has_type_entity());
			return type;
		};
		TypeSpecifierNode const_int_lvalue(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::Const);
		const_int_lvalue.set_reference_qualifier(ReferenceQualifier::LValueReference);
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const TypeSpecifierNode mixed_source = make_source_type("MixedConversionProbe");
		const FrontendTelemetrySnapshot mixed_before = context.telemetrySnapshot();
		const size_t mixed_slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t mixed_result_count = context.semanticExpressionResults().size();
		const auto mixed_selection = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(
			mixed_source, const_int_lvalue, ConversionFunctionContext::Implicit, false, ValueCategory::PRValue,
			FunctionTemplateInstantiation::SignatureOnly);
		REQUIRE(mixed_selection.has_value());
		REQUIRE(!mixed_selection->ambiguous);
		REQUIRE(mixed_selection->function != nullptr);
		CHECK(mixed_selection->conversion_template == nullptr);
		const FrontendTelemetrySnapshot mixed_after = context.telemetrySnapshot();
		CHECK(mixed_after.declaration_records == mixed_before.declaration_records);
		CHECK(mixed_after.entity_records == mixed_before.entity_records);
		CHECK(mixed_after.dependent_expression_records == mixed_before.dependent_expression_records);
		CHECK(mixed_after.template_declaration_records == mixed_before.template_declaration_records);
		CHECK(mixed_after.semantic_expression_result_records == mixed_before.semantic_expression_result_records);
		CHECK(context.semanticExpressionResults().size() == mixed_result_count);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == mixed_slot_mark);
		const auto mixed_repeat = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(
			mixed_source, const_int_lvalue, ConversionFunctionContext::Implicit, false, ValueCategory::PRValue,
			FunctionTemplateInstantiation::SignatureOnly);
		REQUIRE(mixed_repeat.has_value());
		REQUIRE(!mixed_repeat->ambiguous);
		CHECK(mixed_repeat->function == mixed_selection->function);
		CHECK(mixed_repeat->conversion_template == nullptr);
		const FrontendTelemetrySnapshot mixed_repeat_after = context.telemetrySnapshot();
		CHECK(mixed_repeat_after.syntax_objects == mixed_after.syntax_objects);
		CHECK(mixed_repeat_after.declaration_records == mixed_after.declaration_records);
		CHECK(mixed_repeat_after.entity_records == mixed_after.entity_records);
		CHECK(mixed_repeat_after.canonical_type_records == mixed_after.canonical_type_records);
		CHECK(mixed_repeat_after.template_declaration_records == mixed_after.template_declaration_records);
		const TypeSpecifierNode non_template_source = make_source_type("NonTemplateConversionProbe");
		const FrontendTelemetrySnapshot non_template_before = context.telemetrySnapshot();
		const auto non_template_selection = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(
			non_template_source, const_int_lvalue, ConversionFunctionContext::Implicit, false, ValueCategory::PRValue,
			FunctionTemplateInstantiation::SignatureOnly);
		REQUIRE(non_template_selection.has_value());
		REQUIRE(!non_template_selection->ambiguous);
		REQUIRE(non_template_selection->function != nullptr);
		CHECK(non_template_selection->conversion_template == nullptr);
		const FrontendTelemetrySnapshot non_template_after = context.telemetrySnapshot();
		CHECK(non_template_after.declaration_records == non_template_before.declaration_records);
		CHECK(non_template_after.entity_records == non_template_before.entity_records);
		CHECK(non_template_after.template_declaration_records == non_template_before.template_declaration_records);
		const auto non_template_repeat = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(
			non_template_source, const_int_lvalue, ConversionFunctionContext::Implicit, false, ValueCategory::PRValue,
			FunctionTemplateInstantiation::SignatureOnly);
		REQUIRE(non_template_repeat.has_value());
		REQUIRE(!non_template_repeat->ambiguous);
		CHECK(non_template_repeat->function == non_template_selection->function);
		CHECK(non_template_repeat->conversion_template == nullptr);
		const FrontendTelemetrySnapshot non_template_repeat_after = context.telemetrySnapshot();
		CHECK(non_template_repeat_after.syntax_objects == non_template_after.syntax_objects);
		CHECK(non_template_repeat_after.declaration_records == non_template_after.declaration_records);
		CHECK(non_template_repeat_after.canonical_type_records == non_template_after.canonical_type_records);
		CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
		CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
	}

	TEST_CASE("Speculative conversion template selection commits provisionally and restores registry reuse") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct ProvisionalConversionProbe { template<class T> operator T() const { return T{}; } };";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const TypeInfo* source_info = findTypeByName(StringTable::getOrInternStringHandle("ProvisionalConversionProbe"));
		REQUIRE(source_info != nullptr);
		TypeSpecifierNode source_type(TypeCategory::Struct, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		source_type.set_type_index(source_info->registeredTypeIndex());
		tryBindPublishedTypeEntity(source_type);
		REQUIRE(source_type.has_type_entity());
		const TypeSpecifierNode int_target(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const ASTNode argument = ASTNode::emplace_node<ExpressionNode>(
			IdentifierNode(Token(Token::Type::Identifier, std::string_view("source"), 0, 0, 0)));
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		FrontendTelemetrySnapshot after_first_probe;
		fixture.inRolledBackScratchTransaction(context, [&] {
			const ArgumentConversionInfo first = fixture.semantic_analysis.buildCallArgumentConversion(source_type, int_target, &argument);
			REQUIRE(first.is_valid);
			CHECK(first.rank == ConversionRank::UserDefined);
			CHECK(first.user_defined_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
			after_first_probe = context.telemetrySnapshot();
			CHECK(after_first_probe.syntax_objects > before.syntax_objects);
			CHECK(after_first_probe.declaration_records >= before.declaration_records);
			const ArgumentConversionInfo repeated = fixture.semantic_analysis.buildCallArgumentConversion(source_type, int_target, &argument);
			REQUIRE(repeated.is_valid);
			CHECK(sameUserDefinedConversionIdentity(first, repeated));
			const FrontendTelemetrySnapshot after_repeated_probe = context.telemetrySnapshot();
			for (size_t family = 0; family < static_cast<size_t>(SyntaxAstFamily::Other); ++family) {
				CHECK(after_repeated_probe.syntax_family_counts[family] == after_first_probe.syntax_family_counts[family]);
			}
			CHECK(after_repeated_probe.declaration_records == after_first_probe.declaration_records);
			CHECK(after_repeated_probe.entity_records == after_first_probe.entity_records);
			CHECK(after_repeated_probe.canonical_type_records == after_first_probe.canonical_type_records);
			CHECK(after_repeated_probe.template_declaration_records == after_first_probe.template_declaration_records);
			CHECK(after_repeated_probe.semantic_expression_result_records == after_first_probe.semantic_expression_result_records);
		});
		const FrontendTelemetrySnapshot after_rollback = context.telemetrySnapshot();
		CHECK(after_rollback.syntax_objects == before.syntax_objects);
		CHECK(after_rollback.declaration_records == before.declaration_records);
		CHECK(after_rollback.entity_records == before.entity_records);
		CHECK(after_rollback.canonical_type_records == before.canonical_type_records);
		CHECK(after_rollback.dependent_expression_records == before.dependent_expression_records);
		CHECK(after_rollback.template_declaration_records == before.template_declaration_records);
		CHECK(after_rollback.semantic_expression_result_records == before.semantic_expression_result_records);
		CHECK(context.semanticExpressionResults().size() == result_count);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
		CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
		CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		const ArgumentConversionInfo committed = fixture.semantic_analysis.buildCallArgumentConversion(source_type, int_target, &argument);
		REQUIRE(committed.is_valid);
		CHECK(committed.rank == ConversionRank::UserDefined);
		const FrontendTelemetrySnapshot after_committed = context.telemetrySnapshot();
		CHECK(after_committed.syntax_objects > before.syntax_objects);
		CHECK(after_committed.declaration_records >= before.declaration_records);
		const FrontendTelemetrySnapshot committed_snapshot = after_committed;
		const ArgumentConversionInfo committed_repeat = fixture.semantic_analysis.buildCallArgumentConversion(source_type, int_target, &argument);
		REQUIRE(committed_repeat.is_valid);
		CHECK(sameUserDefinedConversionIdentity(committed, committed_repeat));
		const FrontendTelemetrySnapshot after_committed_repeat = context.telemetrySnapshot();
		for (size_t family = 0; family < static_cast<size_t>(SyntaxAstFamily::Other); ++family) {
			CHECK(after_committed_repeat.syntax_family_counts[family] == committed_snapshot.syntax_family_counts[family]);
		}
		CHECK(after_committed_repeat.declaration_records == committed_snapshot.declaration_records);
		CHECK(after_committed_repeat.canonical_type_records == committed_snapshot.canonical_type_records);
		const auto definition = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(source_type, int_target,
			ConversionFunctionContext::Implicit, false, ValueCategory::PRValue, FunctionTemplateInstantiation::Definition);
		REQUIRE(definition.has_value());
		REQUIRE(!definition->ambiguous);
		REQUIRE(definition->function != nullptr);
		CHECK(definition->function->is_materialized());
		CHECK(definition->function->get_definition().has_value());
		const FrontendTelemetrySnapshot after_definition = context.telemetrySnapshot();
		const auto definition_repeat = fixture.semantic_analysis.selectBestUserDefinedConversionForOverloadResolution(source_type, int_target,
			ConversionFunctionContext::Implicit, false, ValueCategory::PRValue, FunctionTemplateInstantiation::Definition);
		REQUIRE(definition_repeat.has_value());
		REQUIRE(!definition_repeat->ambiguous);
		CHECK(definition_repeat->function == definition->function);
		CHECK(definition_repeat->function->is_materialized());
		const FrontendTelemetrySnapshot after_definition_repeat = context.telemetrySnapshot();
		for (size_t family = 0; family < static_cast<size_t>(SyntaxAstFamily::Other); ++family) {
			CHECK(after_definition_repeat.syntax_family_counts[family] == after_definition.syntax_family_counts[family]);
		}
		CHECK(after_definition_repeat.declaration_records == after_definition.declaration_records);
		CHECK(after_definition_repeat.canonical_type_records == after_definition.canonical_type_records);
	}

	TEST_CASE("Template registry transaction journals roll back outer binding writes") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		const StringHandle binding_name = StringTable::getOrInternStringHandle("SpeculativeBindingOwner::member");
		REQUIRE(gTemplateRegistry.getOuterTemplateBinding(binding_name) == nullptr);
		fixture.inRolledBackScratchTransaction(context, [&] {
			CHECK_THROWS_AS(gTemplateRegistry.clear(), InternalError);
			CHECK_THROWS_AS(LazyMemberInstantiationRegistry::getInstance().clear(), InternalError);
			OuterTemplateBinding binding;
			binding.param_names.push_back(StringTable::getOrInternStringHandle("T"));
			gTemplateRegistry.registerOuterTemplateBinding(binding_name, std::move(binding));
			REQUIRE(gTemplateRegistry.getOuterTemplateBinding(binding_name) != nullptr);
		});
		CHECK(gTemplateRegistry.getOuterTemplateBinding(binding_name) == nullptr);
		OuterTemplateBinding committed_binding;
		committed_binding.param_names.push_back(StringTable::getOrInternStringHandle("T"));
		gTemplateRegistry.registerOuterTemplateBinding(binding_name, std::move(committed_binding));
		CHECK(gTemplateRegistry.getOuterTemplateBinding(binding_name) != nullptr);
	}

	TEST_CASE("Rolled-back lazy member materialization restores registries and member state") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"template<class T> struct LazyRollbackStore { "
			"T value; "
			"long long describe(T input) const { return static_cast<long long>(value) + static_cast<long long>(sizeof(input)); } "
			"}; "
			"void* lazy_member_pointer = &LazyRollbackStore<int>::describe; "
			"int main() { return 0; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		const StringHandle describe_name = StringTable::getOrInternStringHandle("describe");
		const StructTypeInfo* struct_info = nullptr;
		const StructMemberFunction* stub_member = nullptr;
		const FunctionDeclarationNode* stub_declaration = nullptr;
		for (const auto& [type_name, type_info] : getTypesByNameMap()) {
			if (type_info == nullptr || !type_info->isTemplateInstantiation()) {
				continue;
			}
			const StructTypeInfo* candidate = type_info->getStructInfo();
			if (candidate == nullptr || !StringTable::getStringView(type_name).starts_with("LazyRollbackStore")) {
				continue;
			}
			for (const StructMemberFunction& member : candidate->member_functions) {
				if (!member.getName().isValid() || member.getName() != describe_name) {
					continue;
				}
				const FunctionDeclarationNode* function = get_function_decl_node(member.function_decl);
				if (function != nullptr && function->needs_body_materialization()) {
					struct_info = candidate;
					stub_member = &member;
					stub_declaration = function;
					break;
				}
			}
			if (struct_info != nullptr) {
				break;
			}
		}
		REQUIRE(struct_info != nullptr);
		REQUIRE(stub_member != nullptr);
		REQUIRE(stub_declaration != nullptr);
		const StringHandle owner_name = struct_info->name;
		const StringHandle qualified_member_name = StringTable::getOrInternStringHandle(
			StringBuilder().append(owner_name).append("::describe").commit());
		const OuterTemplateBinding* const outer_binding_before = gTemplateRegistry.getOuterTemplateBinding(qualified_member_name);
		auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
		const size_t uninstantiated_before = lazy_registry.getUninstantiatedCount();
		const size_t odr_used_before = lazy_registry.getOdrUsedCount();
		const size_t initial_member_count = struct_info->member_functions.size();
		const size_t frontend_diagnostics_before = context.diagnostics().diagnostics().size();
		const size_t parser_diagnostics_before = fixture.parser.diagnostics().diagnostics().size();
		const FrontendTelemetrySnapshot before = context.telemetrySnapshot();
		const size_t slot_mark = fixture.semantic_analysis.expressionSlotJournalMark();
		const size_t result_count = context.semanticExpressionResults().size();
		const size_t root_count_before = fixture.parser.get_nodes().size();
		const bool describe_is_const = stub_declaration->is_const_member_function();
		const auto lazy_info = lazy_registry.getLazyMemberInfo(owner_name, describe_name, describe_is_const);
		REQUIRE(lazy_info.has_value());
		const StringHandle lazy_signature_key = lazy_info->registry_key;
		const LazyMemberKey lazy_member_key = LazyMemberKey::exact(owner_name, describe_name, describe_is_const, lazy_signature_key, stub_declaration);
		REQUIRE(lazy_registry.needsInstantiation(lazy_member_key));
		const ASTNode baseline_signature = fixture.parser.get_nodes().front();
		const ASTNode overwrite_signature = fixture.parser.get_nodes().back();
		REQUIRE(baseline_signature.raw_pointer() != overwrite_signature.raw_pointer());
		lazy_registry.cacheMaterializedSignature(lazy_signature_key, baseline_signature);
		const auto cached_baseline = lazy_registry.getCachedMaterializedSignature(lazy_signature_key);
		REQUIRE(cached_baseline.has_value());
		CHECK(cached_baseline->raw_pointer() == baseline_signature.raw_pointer());
		fixture.inRolledBackScratchTransaction(context, [&] {
			lazy_registry.cacheMaterializedSignature(lazy_signature_key, overwrite_signature);
			const auto cached_overwrite = lazy_registry.getCachedMaterializedSignature(lazy_signature_key);
			REQUIRE(cached_overwrite.has_value());
			CHECK(cached_overwrite->raw_pointer() == overwrite_signature.raw_pointer());
			lazy_registry.markInstantiated(lazy_member_key);
			CHECK_FALSE(lazy_registry.needsInstantiation(lazy_member_key));
			CHECK_FALSE(lazy_registry.getCachedMaterializedSignature(lazy_signature_key).has_value());
		});
		CHECK(lazy_registry.needsInstantiation(lazy_member_key));
		CHECK(lazy_registry.needsInstantiationAny(owner_name, describe_name));
		const auto restored_signature = lazy_registry.getCachedMaterializedSignature(lazy_signature_key);
		REQUIRE(restored_signature.has_value());
		CHECK(restored_signature->raw_pointer() == baseline_signature.raw_pointer());
		CHECK_FALSE(lazy_registry.isOdrUsed(owner_name, describe_name, describe_is_const));
		fixture.inRolledBackScratchTransaction(context, [&] {
			const FunctionDeclarationNode* materialized = fixture.tryMaterializeLazyCallTargetForTest(*stub_declaration);
			REQUIRE(materialized != nullptr);
			CHECK(materialized != stub_declaration);
			CHECK(materialized->is_materialized());
			CHECK(materialized->get_definition().has_value());
			CHECK(lazy_registry.getUninstantiatedCount() == uninstantiated_before - 1);
			CHECK(lazy_registry.getOdrUsedCount() == odr_used_before + 1);
			CHECK(gTemplateRegistry.getOuterTemplateBinding(qualified_member_name) != nullptr);
			CHECK(fixture.parser.get_nodes().size() > root_count_before);
		});
		const FrontendTelemetrySnapshot after_rollback = context.telemetrySnapshot();
		CHECK(after_rollback.syntax_objects == before.syntax_objects);
		CHECK(after_rollback.declaration_records == before.declaration_records);
		CHECK(after_rollback.entity_records == before.entity_records);
		CHECK(after_rollback.canonical_type_records == before.canonical_type_records);
		CHECK(after_rollback.dependent_expression_records == before.dependent_expression_records);
		CHECK(after_rollback.template_declaration_records == before.template_declaration_records);
		CHECK(after_rollback.semantic_expression_result_records == before.semantic_expression_result_records);
		CHECK(context.semanticExpressionResults().size() == result_count);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == slot_mark);
		CHECK(context.diagnostics().diagnostics().size() == frontend_diagnostics_before);
		CHECK(fixture.parser.diagnostics().diagnostics().size() == parser_diagnostics_before);
		CHECK(lazy_registry.getUninstantiatedCount() == uninstantiated_before);
		CHECK(lazy_registry.getOdrUsedCount() == odr_used_before);
		CHECK_FALSE(lazy_registry.isOdrUsed(owner_name, describe_name, describe_is_const));
		CHECK(lazy_registry.needsInstantiationAny(owner_name, describe_name));
		CHECK(gTemplateRegistry.getOuterTemplateBinding(qualified_member_name) == outer_binding_before);
		CHECK(struct_info->member_functions.size() == initial_member_count);
		CHECK(&struct_info->member_functions.front() == stub_member);
		CHECK(get_function_decl_node(struct_info->member_functions.front().function_decl) == stub_declaration);
		CHECK(fixture.parser.get_nodes().size() == root_count_before);
		const FunctionDeclarationNode* committed = fixture.tryMaterializeLazyCallTargetForTest(*stub_declaration);
		REQUIRE(committed != nullptr);
		CHECK(committed != stub_declaration);
		CHECK(committed->is_materialized());
		CHECK(committed->get_definition().has_value());
		CHECK(lazy_registry.getOdrUsedCount() == odr_used_before + 1);
		CHECK(gTemplateRegistry.getOuterTemplateBinding(qualified_member_name) != nullptr);
		const FrontendTelemetrySnapshot after_committed = context.telemetrySnapshot();
		CHECK(after_committed.syntax_objects > before.syntax_objects);
		CHECK(after_committed.declaration_records >= before.declaration_records);
		const FunctionDeclarationNode* repeated = fixture.tryMaterializeLazyCallTargetForTest(*stub_declaration);
		REQUIRE(repeated != nullptr);
		CHECK(repeated == committed);
		const FrontendTelemetrySnapshot after_repeated = context.telemetrySnapshot();
		CHECK(after_repeated.syntax_objects == after_committed.syntax_objects);
		CHECK(after_repeated.declaration_records == after_committed.declaration_records);
		CHECK(after_repeated.canonical_type_records == after_committed.canonical_type_records);
	}

	TEST_CASE("Constexpr evaluation handles a manually built 64-level binary expression") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		CompileContext compile_context;
		const std::string code;
		Lexer lexer(code);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());

		ASTNode expression = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{0}, TypeCategory::Int, TypeQualifier::None, 32));
		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		for (uint64_t i = 0; i < 64; ++i) {
			const ASTNode operand = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32));
			expression = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(plus_token, expression, operand));
		}

		ConstExpr::EvaluationContext context(gSymbolTable, sema);
		const ConstExpr::EvalResult result = ConstExpr::Evaluator::evaluate(expression, context);
		REQUIRE(result.success());
		CHECK(result.as_int() == 64);
		CHECK(context.evaluation_depth == 0u);
		CHECK(context.current_depth == 0u);
		CHECK(context.step_count >= 64u);
	}

	TEST_CASE("Dependent expression batches roll back a late publication failure") {
		FrontendContext context;
		auto& expressions = context.dependentExpressions();
		const auto literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const ASTNode existing_node = literal(3);
		const ExprId existing = expressions.intern(existing_node);
		const size_t original_size = expressions.size();
		std::vector<DependentExpressionBatchEntry> batch{{existing_node, {}}};
		for (uint64_t value = 100; value < 170; ++value) batch.push_back({literal(value), {}});
		batch.push_back({batch[1].expression, {}});
		batch.push_back({ASTNode::emplace_node<BreakStatementNode>(Token{}), {}});
		CHECK_THROWS_AS(expressions.internBatch(batch), InternalError);
		CHECK(std::all_of(batch.begin(), batch.end(), [](const auto& entry) { return entry.identity == ExprId{}; }));
		CHECK(expressions.size() == original_size);
		CHECK(expressions.intern(existing_node) == existing);
		const ExprId retry = expressions.intern(batch[1].expression);
		CHECK(retry.value == original_size + 1);
		CHECK(expressions.intern(batch[1].expression) == retry);
	}

	TEST_CASE("Dependent expression batches commit ordered deduplicated identities") {
		FrontendContext context;
		auto& expressions = context.dependentExpressions();
		const auto literal = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const ASTNode first = literal(7);
		const ASTNode second = literal(8);
		const ASTNode third = literal(9);
		const ExprId existing = expressions.intern(first);
		DependentExpressionBatchEntry batch[] = {{first, {}}, {second, {}}, {second, {}}, {third, {}}};
		expressions.internBatch(batch);
		CHECK(batch[0].identity == existing);
		CHECK(batch[1].identity == batch[2].identity);
		CHECK(batch[1].identity != batch[3].identity);
		CHECK(expressions.size() == 3);
		CHECK_NOTHROW(expressions.internBatch(std::span<DependentExpressionBatchEntry>{}));
		DependentExpressionBatchEntry late_unsupported[] = {{literal(10), {}},
			{ASTNode::emplace_node<BreakStatementNode>(Token{}), {}}};
		CHECK_THROWS_AS(expressions.internBatch(late_unsupported), InternalError);
		CHECK(late_unsupported[0].identity == ExprId{});
		CHECK(late_unsupported[1].identity == ExprId{});
		CHECK(expressions.size() == 3);
		CHECK(expressions.intern(first) == existing);
		CHECK(expressions.intern(late_unsupported[0].expression).value == 4);
	}

	TEST_CASE("Dependent expression batches reject prepopulated output identities") {
		FrontendContext context;
		auto& expressions = context.dependentExpressions();
		const ASTNode node = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{42}, TypeCategory::Int, TypeQualifier::None, 32));
		const ExprId existing = expressions.intern(node);
		DependentExpressionBatchEntry batch[] = {{node, existing}};
		CHECK_THROWS_AS(expressions.internBatch(batch), InternalError);
		CHECK(batch[0].identity == existing);
		CHECK(expressions.size() == 1);
		CHECK(expressions.intern(node) == existing);
	}

	TEST_CASE("Alias-base identity path rejects repeated declaration IDs") {
		std::vector<TemplateDeclId> alias_path;
		const TemplateDeclId first_alias{31};
		const TemplateDeclId second_alias{47};

		CHECK_FALSE(tryEnterAliasTemplateIdentity(alias_path, TemplateDeclId{}));
		CHECK(tryEnterAliasTemplateIdentity(alias_path, first_alias));
		CHECK(tryEnterAliasTemplateIdentity(alias_path, second_alias));
		CHECK_FALSE(tryEnterAliasTemplateIdentity(alias_path, first_alias));
		CHECK(alias_path.size() == 2);
	}

	TEST_CASE("Flat hash table preserves colliding keys across erase and rehash") {
		struct ConstantHash {
			size_t operator()(int) const {
				return 1;
			}
		};
		FlashCpp::FlatHashTable<int, int, ConstantHash, std::equal_to<int>> table;
		table.insert(1, 10);
		table.insert(1, 11);
		table.insert(2, 20);
		for (int key = 3; key < 32; ++key) {
			table.insert(key, key * 10);
		}

		std::vector<int> values;
		table.forEachValue(1, [&](int value) {
			values.push_back(value);
			return false;
		});
		CHECK((values == std::vector<int>{10, 11}));
		CHECK(table.eraseOne(1));
		CHECK(table.contains(2));
		CHECK(table.size() == 31);

		FlashCpp::FlatHashSet<int, ConstantHash, std::equal_to<int>> set;
		CHECK(set.insert(4));
		CHECK_FALSE(set.insert(4));
		CHECK(set.insert(5));
		CHECK(set.erase(4));
		CHECK_FALSE(set.contains(4));
		CHECK(set.contains(5));
	}

	TEST_CASE("Scratch budget permits exact-budget typed allocations") {
		struct Value {
			double real;
			int count;
			bool operator==(const Value&) const = default;
		};
		auto check_exact = []<typename T>(T value) {
			DiagnosticEngine diagnostics;
			MonotonicScratchArena arena(diagnostics, sizeof(T));
			T* object = arena.allocateObject<T>(value);
			CHECK(*object == value);
			CHECK(reinterpret_cast<uintptr_t>(object) % alignof(T) == 0);
			CHECK(arena.currentBytes() == sizeof(T));
			CHECK(arena.reservedBytes() == sizeof(T));
			CHECK_FALSE(diagnostics.hasErrors());
		};
		check_exact(uint64_t{42});
		check_exact(short{7});
		check_exact(Value{3.5, 19});
	}

	TEST_CASE("Scratch budget rejects before mutation and permits the exact limit") {
		const uint64_t outside_before = diagnosticsEmittedOutsideEngineCount();
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, 16);
		CHECK(arena.allocate(16, 1) != nullptr);
		CHECK(arena.currentBytes() == 16);
		CHECK(arena.reservedBytes() == 16);
		const auto checkpoint = arena.mark();
		const auto peak = arena.peakBytes();
		const auto reserved_peak = arena.peakReservedBytes();
		try {
			arena.allocate(1, 1);
			FAIL("exhausted scratch budget accepted an allocation");
		} catch (const CompileError& error) {
			REQUIRE(error.structuredDiagnostic() != nullptr);
			CHECK(error.structuredDiagnostic()->id == DiagnosticId::ScratchAllocationLimit);
			CHECK(error.structuredDiagnostic()->severity == DiagnosticSeverity::Fatal);
			CHECK(error.structuredDiagnostic()->message_template == "Scratch allocation budget exhausted");
		}
		CHECK(diagnostics.count(DiagnosticSeverity::Fatal) == 1);
		CHECK(arena.mark().block_index == checkpoint.block_index);
		CHECK(arena.mark().block_used == checkpoint.block_used);
		CHECK(arena.mark().destructor_count == checkpoint.destructor_count);
		CHECK(arena.currentBytes() == 16);
		CHECK(arena.reservedBytes() == 16);
		CHECK(arena.discardedBytes() == 0);
		CHECK(arena.peakBytes() == peak);
		CHECK(arena.peakReservedBytes() == reserved_peak);
		CHECK(arena.allocate(0, 1) == nullptr);
		CHECK(diagnostics.count(DiagnosticSeverity::Fatal) == 1);
		CHECK(diagnosticsEmittedOutsideEngineCount() == outside_before);
	}

	TEST_CASE("Scratch budget counts 4096 failed probes without replenishment") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, 4096);
		ScratchProbeRegistry registry;
		for (uint32_t index = 0; index < 4096; ++index) {
			ScratchTransaction probe(arena, registry);
			CHECK(probe.registry().registerEntry() == 1);
			probe.arena().allocate(1, 1);
		}
		CHECK(arena.currentBytes() == 0);
		CHECK(arena.discardedBytes() == 4096);
		CHECK(arena.reservedBytes() == 4096);
		CHECK(registry.liveCount() == 0);
		CHECK_THROWS_AS(arena.allocate(1, 1), CompileError);
		CHECK(arena.discardedBytes() == arena.byteLimit());
	}

	TEST_CASE("Scratch budget exhaustion unwinds nested probes exactly once") {
		struct Tracked {
			int* destroyed;
			explicit Tracked(int* count) : destroyed(count) {}
			~Tracked() { ++*destroyed; }
		};
		DiagnosticEngine diagnostics;
		int destroyed = 0;
		MonotonicScratchArena arena(diagnostics, 3 * sizeof(Tracked));
		ScratchProbeRegistry registry;
		registry.registerEntry();
		registry.commitToCurrent();
		arena.allocateObject<Tracked>(&destroyed);
		try {
			ScratchTransaction outer(arena, registry);
			registry.registerEntry();
			arena.allocateObject<Tracked>(&destroyed);
			ScratchTransaction inner(arena, registry);
			registry.registerEntry();
			arena.allocateObject<Tracked>(&destroyed);
			arena.allocateObject<Tracked>(&destroyed);
			FAIL("nested probe exceeded its budget");
		} catch (const CompileError&) {
			CHECK(destroyed == 2);
		}
		CHECK(destroyed == 2);
		CHECK(registry.committedCount() == 1);
		CHECK(registry.liveCount() == 1);
		CHECK(registry.registerEntry() == 2);
		CHECK(arena.currentBytes() == sizeof(Tracked));
		CHECK(arena.discardedBytes() == 2 * sizeof(Tracked));
		CHECK(arena.mark().destructor_count == 1);
	}

	TEST_CASE("Scratch arena registers a destructor before constructing the object") {
		struct SelfObserving {
			const MonotonicScratchArena* arena;
			std::size_t destructor_count_at_construction;
			explicit SelfObserving(const MonotonicScratchArena* owner)
				: arena(owner)
				, destructor_count_at_construction(owner->mark().destructor_count) {}
			~SelfObserving() {}
		};
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, 4096);
		SelfObserving* object = arena.allocateObject<SelfObserving>(&arena);
		// The destructor must be registered before the constructor runs so a
		// throwing registration cannot strand a constructed object.
		CHECK(object->destructor_count_at_construction == 1);
		CHECK(arena.mark().destructor_count == 1);
		CHECK_FALSE(diagnostics.hasErrors());
	}

	TEST_CASE("Scratch budget charges alignment padding and bounds retained blocks") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, 8192);
		arena.allocate(1, 1);
		arena.allocate(8, 8);
		CHECK(arena.currentBytes() == 16);
		const auto checkpoint = arena.mark();
		arena.allocate(4096, 1);
		CHECK(arena.reservedBytes() == 8192);
		arena.rollbackTo(checkpoint);
		CHECK(arena.reservedBytes() == 4096);
		CHECK(arena.currentBytes() == 16);
		CHECK(arena.discardedBytes() == 4096);
		CHECK_THROWS_AS(arena.allocate(4096, 1), CompileError);
		CHECK(arena.reservedBytes() == 4096);
		CHECK(arena.peakReservedBytes() == 8192);
		arena.allocate(4080, 1);
		CHECK(arena.currentBytes() + arena.discardedBytes() == arena.byteLimit());
	}

	TEST_CASE("Scratch budget validates zero and oversized requests without allocation") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena empty(diagnostics, 0);
		CHECK(empty.allocate(0, 1) == nullptr);
		CHECK_THROWS_AS(empty.allocate(1, 1), CompileError);
		CHECK(empty.reservedBytes() == 0);
		MonotonicScratchArena arena(diagnostics, 64);
		CHECK_THROWS_AS(arena.allocate(static_cast<std::size_t>(-1), 8), CompileError);
		CHECK_THROWS_AS(arena.allocate(1, std::size_t{1} << (sizeof(std::size_t) * 8 - 1)), CompileError);
		CHECK_THROWS_AS(arena.allocate(1, 0), InternalError);
		CHECK_THROWS_AS(arena.allocate(1, 3), InternalError);
		CHECK(arena.currentBytes() == 0);
		CHECK(arena.reservedBytes() == 0);
		CHECK(arena.peakBytes() == 0);
		CHECK(arena.peakReservedBytes() == 0);
		CHECK(arena.discardedBytes() == 0);
		MonotonicScratchArena overflow(diagnostics, UINT64_MAX);
		CHECK_THROWS_AS(overflow.allocate(static_cast<std::size_t>(-1), 8), CompileError);
		CHECK(overflow.currentBytes() == 0);
		CHECK(overflow.reservedBytes() == 0);
		CHECK(overflow.peakReservedBytes() == 0);
	}

	TEST_CASE("Scratch budget rejects padding and reservation exhaustion independently") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena padded(diagnostics, 16);
		padded.allocate(1, 1);
		const auto padding_checkpoint = padded.mark();
		padded.allocate(14, 1);
		padded.rollbackTo(padding_checkpoint);
		CHECK_THROWS_AS(padded.allocate(1, 8), CompileError);
		CHECK(padded.currentBytes() == 1);
		CHECK(padded.peakBytes() == 15);
		CHECK(padded.reservedBytes() == 16);
		CHECK(padded.discardedBytes() == 14);
		CHECK(padded.mark().block_used == padding_checkpoint.block_used);
		CHECK(padded.allocate(1, 1) != nullptr);

		MonotonicScratchArena fragmented(diagnostics, 8192);
		fragmented.allocate(3000, 1);
		fragmented.allocate(3000, 1);
		REQUIRE(fragmented.currentBytes() == 6000);
		REQUIRE(fragmented.reservedBytes() == 8192);
		const auto checkpoint = fragmented.mark();
		CHECK_THROWS_AS(fragmented.allocate(2000, 1), CompileError);
		CHECK(fragmented.currentBytes() == 6000);
		CHECK(fragmented.peakBytes() == 6000);
		CHECK(fragmented.reservedBytes() == 8192);
		CHECK(fragmented.peakReservedBytes() == 8192);
		CHECK(fragmented.discardedBytes() == 0);
		CHECK(fragmented.mark().block_index == checkpoint.block_index);
		CHECK(fragmented.mark().block_used == checkpoint.block_used);
	}

	TEST_CASE("Scratch budget aligns typed objects by address") {
		struct alignas(256) Aligned { int value; };
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, 4096);
		arena.allocate(1, 1);
		const auto before = arena.currentBytes();
		Aligned* object = arena.allocateObject<Aligned>();
		CHECK(reinterpret_cast<uintptr_t>(object) % alignof(Aligned) == 0);
		CHECK(arena.currentBytes() >= before + sizeof(Aligned));
		CHECK(arena.currentBytes() < before + sizeof(Aligned) + alignof(Aligned));
		object->value = 73;
		CHECK(object->value == 73);
	}

	TEST_CASE("Strong semantic IDs reject pointer construction") {
		static_assert(!std::is_default_constructible_v<MonotonicScratchArena>);
		static_assert(!std::is_constructible_v<ScopeId, const void*>);
		static_assert(!std::is_constructible_v<OwnerId, const void*>);
		static_assert(!std::is_constructible_v<DeclId, const void*>);
		static_assert(!std::is_constructible_v<EntityId, const void*>);
		static_assert(!std::is_constructible_v<ExprId, const void*>);
		static_assert(!std::is_constructible_v<TypeId, const void*>);
		static_assert(!std::is_constructible_v<TemplateDeclId, const void*>);
		static_assert(sizeof(ScopeId) == 4);
		static_assert(sizeof(TypeId) == 4);
	}

	TEST_CASE("Scratch probe rollback restores committed registry entries") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		ScratchProbeRegistry registry;
		const uint32_t committed = registry.registerEntry();
		registry.commitToCurrent();
		CHECK(registry.committedCount() == 1);
		CHECK(registry.liveCount() == 1);

		{
			ScratchTransaction probe(arena, registry);
			CHECK(probe.registry().registerEntry() == committed + 1);
			CHECK(registry.liveCount() == 2);
			probe.rollback();
		}

		CHECK(registry.committedCount() == 1);
		CHECK(registry.liveCount() == 1);
		CHECK(registry.registerEntry() == committed + 1);
	}

	TEST_CASE("Nested scratch registry transactions restore outer checkpoint") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		ScratchProbeRegistry registry;

		ScratchTransaction outer(arena, registry);
		CHECK(outer.registry().registerEntry() == 1);

		{
			ScratchTransaction inner(arena, registry);
			CHECK(inner.registry().registerEntry() == 2);
			inner.commit();
		}

		CHECK(registry.liveCount() == 2);
		CHECK(registry.committedCount() == 2);

		outer.rollback();

		CHECK(registry.liveCount() == 0);
		CHECK(registry.committedCount() == 0);
		CHECK(registry.registerEntry() == 1);
	}

	TEST_CASE("Frontend scratch rollback restores symbol and namespace publication") {
		auto make_literal = [](uint64_t value) {
			Token token(Token::Type::Literal, std::string_view("0"), 0, 0, 0);
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(token, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);

		const StringHandle existing_namespace_name =
			StringTable::getOrInternStringHandle("frontend_tx_existing_namespace");
		const NamespaceHandle existing_namespace = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, existing_namespace_name);
		const NamespaceHandle inline_child = gNamespaceRegistry.getOrCreateNamespace(
			existing_namespace, StringTable::getOrInternStringHandle("frontend_tx_inline_child"));
		const StringHandle existing_symbol_name =
			StringTable::getOrInternStringHandle("frontend_tx_existing_symbol");
		const StringHandle temporary_symbol_name =
			StringTable::getOrInternStringHandle("frontend_tx_temporary_symbol");
		const StringHandle nested_symbol_name =
			StringTable::getOrInternStringHandle("frontend_tx_nested_symbol");
		const ASTNode existing_symbol = make_literal(1);
		table.insert_into_namespace(existing_namespace, existing_symbol_name, existing_symbol, false);
		const std::size_t namespace_count_before = gNamespaceRegistry.currentSize();
		REQUIRE_FALSE(gNamespaceRegistry.isDeclared(existing_namespace));
		REQUIRE_FALSE(gNamespaceRegistry.isInline(inline_child));

		auto outer = context.beginScratchTransaction();
		gNamespaceRegistry.markDeclared(existing_namespace);
		gNamespaceRegistry.markInline(inline_child);
		table.insert_into_namespace(existing_namespace, existing_symbol_name, make_literal(2), false);
		table.insert_into_namespace(existing_namespace, temporary_symbol_name, make_literal(3), false);
		REQUIRE(table.insert(std::string_view("frontend_tx_global_symbol"), make_literal(4)));
		const NamespaceHandle provisional_namespace = gNamespaceRegistry.getOrCreateNamespace(
			existing_namespace, StringTable::getOrInternStringHandle("frontend_tx_provisional_namespace"));
		CHECK(provisional_namespace.isValid());

		{
			auto inner = context.beginScratchTransaction();
			table.insert_into_namespace(existing_namespace, nested_symbol_name, make_literal(5), false);
			inner.commit();
		}
		outer.rollback();

		CHECK(gNamespaceRegistry.currentSize() == namespace_count_before);
		CHECK_FALSE(gNamespaceRegistry.isDeclared(existing_namespace));
		CHECK_FALSE(gNamespaceRegistry.isInline(inline_child));
		CHECK(gNamespaceRegistry.getInlineChildren(existing_namespace).empty());
		CHECK(gNamespaceRegistry.lookupNamespace(
			existing_namespace,
			StringTable::getOrInternStringHandle("frontend_tx_provisional_namespace")).isValid() == false);
		const auto existing_symbols = table.lookup_qualified_all(existing_namespace, existing_symbol_name);
		REQUIRE(existing_symbols.size() == 1u);
		CHECK(existing_symbols.front().raw_pointer() == existing_symbol.raw_pointer());
		CHECK_FALSE(table.lookup_qualified(existing_namespace, temporary_symbol_name).has_value());
		CHECK_FALSE(table.lookup_qualified(existing_namespace, nested_symbol_name).has_value());
		CHECK_FALSE(table.lookup("frontend_tx_global_symbol").has_value());
		CHECK_FALSE(table.lookup_qualified(
			NamespaceRegistry::GLOBAL_NAMESPACE,
			StringTable::getOrInternStringHandle("frontend_tx_global_symbol")).has_value());
	}

	TEST_CASE("Frontend scratch rollback restores semantic expression results") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		TransactionalSemanticExpressionResults& results = context.semanticExpressionResults();
		SemanticExprInfo info;
		info.flags = SemanticExprFlags::IsResultPublished;
		const size_t initial_count = results.size();

		ExprId committed_id;
		{
			auto outer = context.beginScratchTransaction();
			CHECK(results.publish(info).value == initial_count + 1);
			{
				auto inner = context.beginScratchTransaction();
				const ExprId probe_id = results.publish(info);
				context.binaryOperationFacts().getOrCreate(probe_id).operand_common_type = CanonicalTypeId{7};
				CHECK(results.find(probe_id) != nullptr);
				inner.rollback();
				CHECK(results.find(probe_id) == nullptr);
				CHECK(context.binaryOperationFacts().find(probe_id) == nullptr);
				CHECK(results.size() == initial_count + 1);
			}
			committed_id = results.publish(info);
			outer.commit();
		}
		CHECK(committed_id.value == initial_count + 2);
		CHECK(results.find(committed_id) != nullptr);
		CHECK(results.size() == initial_count + 2);
		CHECK(context.telemetrySnapshot().semantic_expression_result_records == results.size());

		{
			auto probe = context.beginScratchTransaction();
			const ExprId discarded_id = results.publish(info);
			CHECK(results.find(discarded_id) != nullptr);
			probe.rollback();
		}
		CHECK(results.size() == initial_count + 2);
		const ExprId reused = results.publish(info);
		CHECK(reused.value == initial_count + 3);
		CHECK(results.find(committed_id) != nullptr);
		CHECK(results.find(reused) != nullptr);
	}

	TEST_CASE("Frontend scratch rollback invalidates stale expression result holders") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		SemanticAnalysis& sema = parser_fixture_context.semantic_analysis;
		auto& results = context.semanticExpressionResults();
		auto& facts = context.binaryOperationFacts();
		SemanticExprInfo info;
		info.flags = SemanticExprFlags::IsResultPublished;
		const ExprId committed = results.publish(info);

		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const ASTNode lhs = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32));
		const ASTNode rhs = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32));
		const ASTNode binary = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(plus_token, lhs, rhs));
		const void* stale_key = static_cast<const void*>(&binary.as<ExpressionNode>());

		ExprId stale_id;
		{
			auto probe = context.beginScratchTransaction();
			SemanticExprInfo probe_info;
			probe_info.flags = SemanticExprFlags::IsResultPublished;
			stale_id = results.publish(probe_info);
			parser_fixture_context.setExpressionResultIdForTest(stale_key, stale_id);
			facts.getOrCreate(stale_id).operand_common_type = CanonicalTypeId{11};
			facts.getOrCreate(ExprId{70000}).operand_common_type = CanonicalTypeId{13};
			probe.rollback();
		}
		CHECK(stale_id.value == committed.value + 1);
		CHECK(!sema.getSlotBySyntaxHandle(stale_key).has_value());
		CHECK(facts.find(stale_id) == nullptr);
		CHECK(facts.find(ExprId{70000}) == nullptr);

		// Reuse an existing descriptor: inference for int + int cannot mint it.
		const CanonicalTypeId later_type_id{static_cast<uint32_t>(sema.typeContext().size())};
		SemanticExprInfo later_info;
		later_info.flags = SemanticExprFlags::IsResultPublished;
		later_info.type_id = later_type_id;
		const ExprId later_id = results.publish(later_info);
		CHECK(later_id == stale_id);
		CHECK(!sema.getSlotBySyntaxHandle(stale_key).has_value());
		CHECK(sema.expressionSemantics(binary).type_id != later_type_id);
	}

	TEST_CASE("Frontend rollback restores syntax handles and committed slot projections") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		auto& results = context.semanticExpressionResults();

		const Token token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const ASTNode binary = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(token,
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32)),
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32))));
		const CanonicalTypeId committed_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
		const CanonicalTypeId speculative_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		SemanticSlot committed;
		committed.type_id = committed_type;
		committed.value_category = ValueCategory::LValue;
		fixture.setExpressionSlotForTest(binary, committed);
		const ExprId committed_id = sema.getSlot(binary)->expression_result_id;
		REQUIRE(results.find(committed_id) != nullptr);

		{
			auto probe = context.beginScratchTransaction();
			SemanticSlot speculative;
			speculative.type_id = speculative_type;
			speculative.cast_info_index = CastInfoIndex{7};
			speculative.value_category = ValueCategory::PRValue;
			fixture.setExpressionSlotForTest(binary, speculative);
			CHECK(sema.getSlot(binary)->type_id == speculative_type);
			probe.rollback();
		}
		const auto restored = sema.getSlot(binary);
		REQUIRE(restored.has_value());
		CHECK(restored->expression_result_id == committed_id);
		CHECK(restored->type_id == committed_type);
		CHECK(restored->value_category == ValueCategory::LValue);
		CHECK(!restored->has_cast());
		CHECK(results.find(committed_id) != nullptr);

		const Token other_token(Token::Type::Identifier, std::string_view("probe_only"), 2, 1, 0);
		const ASTNode fresh = ASTNode::emplace_node<ExpressionNode>(IdentifierNode(other_token));
		const void* fresh_handle = static_cast<const void*>(&fresh.as<ExpressionNode>());
		{
			auto probe = context.beginScratchTransaction();
			SemanticSlot speculative;
			speculative.type_id = committed_type;
			fixture.setExpressionSlotForTest(fresh, speculative);
			REQUIRE(sema.getSlotBySyntaxHandle(fresh_handle).has_value());
			probe.rollback();
		}
		CHECK(!sema.getSlotBySyntaxHandle(fresh_handle).has_value());
	}

	TEST_CASE("Frontend scratch rollback restores in-place expression record refreshes") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		auto& results = context.semanticExpressionResults();

		const CanonicalTypeId committed_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
		const CanonicalTypeId long_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		const CanonicalTypeId short_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None));
		const CanonicalTypeId double_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Double, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		const auto make_type = [](TypeCategory category, uint32_t bits) {
			return TypeSpecifierNode(category, TypeQualifier::None, bits, Token{}, CVQualifier::None);
		};

		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const ASTNode expression = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(plus_token,
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32)),
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32))));
		const ExpressionNode& expression_node = expression.as<ExpressionNode>();
		const auto* binary = std::get_if<BinaryOperatorNode>(&expression_node);
		REQUIRE(binary != nullptr);

		SemanticExprInfo original;
		original.type_id = committed_type;
		original.value_category = ValueCategory::LValue;
		original.source_value_category = ValueCategory::XValue;
		original.flags = SemanticExprFlags::IsResultPublished | SemanticExprFlags::IsOperatorResultPublished |
			SemanticExprFlags::IsInitializerConstructorPublished;
		original.cast_info_index = CastInfoIndex{7};
		original.initializer_constructor_cast_info_index = CastInfoIndex{9};
		original.addressability.kind = SemanticAddressability::Kind::StaticDataMember;
		original.addressability.storage_name = StringTable::getOrInternStringHandle("journal_refresh_original");
		original.throw_operand_type_id = TypeId{5};
		original.throw_operand_cv = CVQualifier::Const;

		const ExprId committed_id = results.publish(original);
		SemanticSlot committed_slot;
		committed_slot.type_id = original.type_id;
		committed_slot.cast_info_index = original.cast_info_index;
		committed_slot.value_category = original.value_category;
		committed_slot.expression_result_id = committed_id;
		fixture.setExpressionSlotForTest(expression, committed_slot);
		const size_t results_before = results.size();
		const size_t journal_before = sema.expressionSlotJournalMark();

		const auto check_exact = [](const SemanticExprInfo& actual, const SemanticExprInfo& expected) {
			CHECK(actual.type_id == expected.type_id);
			CHECK(actual.value_category == expected.value_category);
			CHECK(actual.source_value_category == expected.source_value_category);
			CHECK(static_cast<int>(actual.flags) == static_cast<int>(expected.flags));
			CHECK(actual.cast_info_index.value == expected.cast_info_index.value);
			CHECK(actual.initializer_constructor_cast_info_index.value == expected.initializer_constructor_cast_info_index.value);
			CHECK(actual.addressability.kind == expected.addressability.kind);
			CHECK(actual.addressability.storage_name.handle == expected.addressability.storage_name.handle);
			CHECK(actual.throw_operand_type_id == expected.throw_operand_type_id);
			CHECK(actual.throw_operand_cv == expected.throw_operand_cv);
		};
		check_exact(results.get(committed_id), original);

		{
			auto outer = context.beginScratchTransaction();
			REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::LongLong, 64), ValueCategory::PRValue).has_value());
			CHECK(results.get(committed_id).type_id == long_type);
			CHECK(results.get(committed_id).value_category == ValueCategory::PRValue);
			CHECK(results.get(committed_id).source_value_category == ValueCategory::PRValue);

			SemanticAddressability outer_addressability;
			outer_addressability.kind = SemanticAddressability::Kind::FunctionLocalStatic;
			outer_addressability.storage_name = StringTable::getOrInternStringHandle("journal_refresh_outer");
			fixture.publishExpressionAddressabilityForTest(expression, outer_addressability);
			fixture.publishResolvedBinaryOperatorResultForTest(expression_node, *binary);
			CHECK(!hasFlag(results.get(committed_id).flags, SemanticExprFlags::IsOperatorResultPublished));

			// Repeated refresh of the same record in one transaction still restores once.
			REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::Double, 64), ValueCategory::XValue).has_value());
			const SemanticExprInfo outer_state = results.get(committed_id);
			CHECK(outer_state.type_id == double_type);
			CHECK(outer_state.value_category == ValueCategory::XValue);
			CHECK(outer_state.addressability.kind == outer_addressability.kind);
			CHECK(hasFlag(outer_state.flags, SemanticExprFlags::IsAddressabilityPublished));

			{
				auto inner = context.beginScratchTransaction();
				REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::Short, 16), ValueCategory::PRValue).has_value());
				SemanticAddressability inner_addressability;
				inner_addressability.kind = SemanticAddressability::Kind::NamespaceGlobal;
				inner_addressability.storage_name = StringTable::getOrInternStringHandle("journal_refresh_inner_rollback");
				fixture.publishExpressionAddressabilityForTest(expression, inner_addressability);
				CHECK(results.get(committed_id).type_id == short_type);
				CHECK(results.get(committed_id).addressability.kind == inner_addressability.kind);
				inner.rollback();
			}
			check_exact(results.get(committed_id), outer_state);

			{
				auto inner = context.beginScratchTransaction();
				SemanticSlot refreshed_slot;
				refreshed_slot.type_id = long_type;
				refreshed_slot.cast_info_index = CastInfoIndex{11};
				refreshed_slot.value_category = ValueCategory::LValue;
				refreshed_slot.expression_result_id = committed_id;
				fixture.setExpressionSlotForTest(expression, refreshed_slot);
				fixture.publishThrowOperandTypeForTest(expression);
				CHECK(results.get(committed_id).cast_info_index.value == 11);
				CHECK(results.get(committed_id).throw_operand_type_id.value != 0);
				// A nested commit stays provisional until the outer transaction commits.
				inner.commit();
			}
			const SemanticExprInfo provisional_state = results.get(committed_id);
			CHECK(provisional_state.type_id == long_type);
			CHECK(provisional_state.value_category == ValueCategory::LValue);
			CHECK(provisional_state.cast_info_index.value == 11);
			CHECK(results.size() == results_before);
			outer.rollback();
		}
		check_exact(results.get(committed_id), original);
		const auto restored_slot = sema.getSlot(expression);
		REQUIRE(restored_slot.has_value());
		CHECK(restored_slot->expression_result_id == committed_id);
		CHECK(restored_slot->type_id == original.type_id);
		CHECK(restored_slot->cast_info_index.value == original.cast_info_index.value);
		CHECK(restored_slot->value_category == original.value_category);
		CHECK(results.size() == results_before);
		CHECK(sema.expressionSlotJournalMark() == journal_before);

		// Replacing a live handle retires and journals the old record; rollback
		// restores it while arena truncation discards the newly published record.
		ExprId replacement_id;
		{
			auto probe = context.beginScratchTransaction();
			SemanticExprInfo replacement = original;
			replacement.type_id = short_type;
			replacement_id = results.publish(replacement);
			fixture.setExpressionResultIdForTest(static_cast<const void*>(&expression.as<ExpressionNode>()), replacement_id);
			REQUIRE(sema.getSlot(expression).has_value());
			CHECK(sema.getSlot(expression)->expression_result_id == replacement_id);
			probe.rollback();
		}
		CHECK(results.find(replacement_id) == nullptr);
		check_exact(results.get(committed_id), original);
		const auto retired_restored_slot = sema.getSlot(expression);
		REQUIRE(retired_restored_slot.has_value());
		CHECK(retired_restored_slot->expression_result_id == committed_id);
		CHECK(sema.expressionSlotJournalMark() == journal_before);
	}

	TEST_CASE("Expression record journal snapshots each record once per transaction segment") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		auto& results = context.semanticExpressionResults();

		const CanonicalTypeId int_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
		const CanonicalTypeId long_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		const CanonicalTypeId short_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Short, TypeQualifier::None, 16, Token{}, CVQualifier::None));
		const CanonicalTypeId double_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Double, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		const auto make_type = [](TypeCategory category, uint32_t bits) {
			return TypeSpecifierNode(category, TypeQualifier::None, bits, Token{}, CVQualifier::None);
		};

		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const ASTNode expression = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(plus_token,
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32)),
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32))));

		SemanticExprInfo original;
		original.type_id = int_type;
		original.value_category = ValueCategory::LValue;
		original.source_value_category = ValueCategory::XValue;
		original.flags = SemanticExprFlags::IsResultPublished;
		original.cast_info_index = CastInfoIndex{3};
		original.addressability.kind = SemanticAddressability::Kind::StaticDataMember;
		original.addressability.storage_name = StringTable::getOrInternStringHandle("journal_dedup_original");
		original.throw_operand_type_id = TypeId{4};
		original.throw_operand_cv = CVQualifier::Const;

		const ExprId committed_id = results.publish(original);
		SemanticSlot committed_slot;
		committed_slot.type_id = original.type_id;
		committed_slot.cast_info_index = original.cast_info_index;
		committed_slot.value_category = original.value_category;
		committed_slot.expression_result_id = committed_id;
		fixture.setExpressionSlotForTest(expression, committed_slot);
		const size_t journal_before = sema.expressionSlotJournalMark();

		const auto check_exact = [](const SemanticExprInfo& actual, const SemanticExprInfo& expected) {
			CHECK(actual.type_id == expected.type_id);
			CHECK(actual.value_category == expected.value_category);
			CHECK(actual.source_value_category == expected.source_value_category);
			CHECK(static_cast<int>(actual.flags) == static_cast<int>(expected.flags));
			CHECK(actual.cast_info_index.value == expected.cast_info_index.value);
			CHECK(actual.addressability.kind == expected.addressability.kind);
			CHECK(actual.addressability.storage_name.handle == expected.addressability.storage_name.handle);
			CHECK(actual.throw_operand_type_id == expected.throw_operand_type_id);
			CHECK(actual.throw_operand_cv == expected.throw_operand_cv);
		};
		check_exact(results.get(committed_id), original);

		{
			auto outer = context.beginScratchTransaction();
			REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::LongLong, 64), ValueCategory::PRValue).has_value());
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);
			REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::Double, 64), ValueCategory::XValue).has_value());
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);

			SemanticAddressability outer_addressability;
			outer_addressability.kind = SemanticAddressability::Kind::FunctionLocalStatic;
			outer_addressability.storage_name = StringTable::getOrInternStringHandle("journal_dedup_outer");
			fixture.publishExpressionAddressabilityForTest(expression, outer_addressability);
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);

			SemanticSlot refreshed_slot;
			refreshed_slot.type_id = double_type;
			refreshed_slot.cast_info_index = CastInfoIndex{11};
			refreshed_slot.value_category = ValueCategory::XValue;
			refreshed_slot.expression_result_id = committed_id;
			fixture.setExpressionSlotForTest(expression, refreshed_slot);
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);

			fixture.publishThrowOperandTypeForTest(expression);
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);

			const SemanticExprInfo outer_state = results.get(committed_id);
			CHECK(outer_state.type_id == double_type);
			CHECK(outer_state.cast_info_index.value == 11);
			CHECK(outer_state.addressability.kind == outer_addressability.kind);
			CHECK(outer_state.throw_operand_type_id.value != 0);
			CHECK(hasFlag(outer_state.flags, SemanticExprFlags::IsAddressabilityPublished));
			CHECK(hasFlag(outer_state.flags, SemanticExprFlags::IsThrowOperandPublished));

			{
				auto untouched_inner = context.beginScratchTransaction();
				CHECK(sema.expressionSlotJournalMark() == journal_before + 1);
				untouched_inner.commit();
				CHECK(sema.expressionSlotJournalMark() == journal_before + 1);
			}

			{
				auto inner = context.beginScratchTransaction();
				REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::Short, 16), ValueCategory::PRValue).has_value());
				CHECK(sema.expressionSlotJournalMark() == journal_before + 2);
				REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::LongLong, 64), ValueCategory::LValue).has_value());
				CHECK(sema.expressionSlotJournalMark() == journal_before + 2);
				SemanticAddressability inner_addressability;
				inner_addressability.kind = SemanticAddressability::Kind::NamespaceGlobal;
				inner_addressability.storage_name = StringTable::getOrInternStringHandle("journal_dedup_inner_rollback");
				fixture.publishExpressionAddressabilityForTest(expression, inner_addressability);
				CHECK(sema.expressionSlotJournalMark() == journal_before + 2);
				CHECK(results.get(committed_id).type_id == long_type);
				CHECK(results.get(committed_id).addressability.kind == inner_addressability.kind);
				inner.rollback();
			}
			check_exact(results.get(committed_id), outer_state);
			CHECK(sema.expressionSlotJournalMark() == journal_before + 1);

			{
				auto inner = context.beginScratchTransaction();
				REQUIRE(sema.publishKnownExpressionType(expression, make_type(TypeCategory::Short, 16), ValueCategory::PRValue).has_value());
				CHECK(sema.expressionSlotJournalMark() == journal_before + 2);
				inner.commit();
			}
			CHECK(results.get(committed_id).type_id == short_type);
			CHECK(sema.expressionSlotJournalMark() == journal_before + 2);
			outer.rollback();
		}
		check_exact(results.get(committed_id), original);
		const auto restored_slot = sema.getSlot(expression);
		REQUIRE(restored_slot.has_value());
		CHECK(restored_slot->expression_result_id == committed_id);
		CHECK(restored_slot->type_id == original.type_id);
		CHECK(restored_slot->cast_info_index.value == original.cast_info_index.value);
		CHECK(restored_slot->value_category == original.value_category);
		CHECK(sema.expressionSlotJournalMark() == journal_before);
	}

	TEST_CASE("Failed speculative slot publication leaves no syntax handle") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		auto& results = context.semanticExpressionResults();

		const Token plus_token(Token::Type::Operator, std::string_view("+"), 1, 1, 0);
		const ASTNode binary = ASTNode::emplace_node<ExpressionNode>(BinaryOperatorNode(plus_token,
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32)),
			ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32))));
		const void* handle = static_cast<const void*>(&binary.as<ExpressionNode>());

		SemanticExprInfo published;
		published.flags = SemanticExprFlags::IsResultPublished;
		published.type_id = CanonicalTypeId{1};
		published.value_category = ValueCategory::PRValue;
		{
			auto probe = context.beginScratchTransaction();
			const ExprId discarded = results.publish(published);
			fixture.setPublishedExpressionSlotForTest(handle, published, discarded);
			CHECK(sema.getSlotBySyntaxHandle(handle)->expression_result_id == discarded);
			probe.rollback();
		}
		CHECK(!sema.getSlotBySyntaxHandle(handle).has_value());
	}

	TEST_CASE("Expression type query publishes formerly parser-only expression shapes") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;

		const Token cast_token(Token::Type::Operator, std::string_view("static_cast"), 1, 1, 0);
		const ASTNode literal = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32));
		const TypeSpecifierNode target_type(TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		const ASTNode cast = ASTNode::emplace_node<ExpressionNode>(StaticCastNode(target_type, literal, cast_token, StaticCastNode::Form::StaticCast));

		const TypeSpecifierQueryResult query = sema.analyzeExpressionTypeQuery(cast);
		REQUIRE(query.hasValue());
		REQUIRE(query.type.has_value());
		CHECK(query.type->category() == TypeCategory::LongLong);
		CHECK(sema.getPublishedExpressionTypeId(cast).has_value());
	}

	TEST_CASE("Expression type query keeps resolved static reference member syntax") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"int backing = 3; "
			"struct StaticRefHolder { static int& ref; }; "
			"int& StaticRefHolder::ref = backing; "
			"int readStaticRef = StaticRefHolder::ref;";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		REQUIRE(!fixture.parser.parse().is_error());
		sema.run();

		const ASTNode* static_ref_expression = nullptr;
		for (const ASTNode& root : fixture.parser.get_nodes()) {
			if (!root.is<VariableDeclarationNode>()) {
				continue;
			}
			const VariableDeclarationNode& declaration = root.as<VariableDeclarationNode>();
			if (declaration.declaration().identifier_token().value() != "readStaticRef"sv ||
				!declaration.initializer().has_value()) {
				continue;
			}
			const ASTNode& initializer = *declaration.initializer();
			if (!initializer.is<ExpressionNode>()) {
				continue;
			}
			const ExpressionNode& expression = initializer.as<ExpressionNode>();
			if (std::holds_alternative<QualifiedIdentifierNode>(expression)) {
				static_ref_expression = &initializer;
				break;
			}
		}
		REQUIRE(static_ref_expression != nullptr);
		REQUIRE(sema.getPublishedExpressionTypeId(*static_ref_expression).has_value());

		const TypeSpecifierQueryResult query = sema.getExpressionTypeQuery(*static_ref_expression);
		REQUIRE(query.hasValue());
		REQUIRE(query.type.has_value());
		// Base 05207f94 returned the resolved static-member syntax over the
		// materialized published type, keeping the reference's ordered declarator.
		CHECK(query.type->token().value() == "ref"sv);
		CHECK(query.type->reference_qualifier() == ReferenceQualifier::LValueReference);
		REQUIRE(query.type->has_ordered_declarator());
		const std::span<const DeclaratorComponent> components = query.type->declarator_components();
		REQUIRE(components.size() == 1u);
		CHECK(components.front().kind == DeclaratorComponentKind::LValueReference);
	}

	TEST_CASE("Expression type query publishes literal results and fails closed for raw literals") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;

		const Token numeric_token(Token::Type::Literal, std::string_view("7"), 1, 1, 0);
		const ASTNode numeric_expression = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(numeric_token, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
		const Token string_token(Token::Type::StringLiteral, std::string_view("\"abc\""), 2, 1, 0);
		const ASTNode string_expression = ASTNode::emplace_node<ExpressionNode>(StringLiteralNode(string_token));
		CHECK(sema.getExpressionTypeQuery(numeric_expression).state == TypeSpecifierQueryResult::State::NotYetAnalyzed);
		const TypeSpecifierQueryResult before_string = sema.getExpressionTypeQuery(string_expression);
		CHECK_FALSE(before_string.hasValue());
		CHECK(before_string.state == TypeSpecifierQueryResult::State::NotYetAnalyzed);

		const TypeSpecifierQueryResult numeric_query = sema.analyzeExpressionTypeQuery(numeric_expression);
		REQUIRE(numeric_query.hasValue());
		REQUIRE(numeric_query.type.has_value());
		CHECK(numeric_query.type->category() == TypeCategory::Int);
		CHECK(sema.getPublishedExpressionTypeId(numeric_expression).has_value());

		const TypeSpecifierQueryResult string_query = sema.analyzeExpressionTypeQuery(string_expression);
		REQUIRE(string_query.hasValue());
		REQUIRE(string_query.type.has_value());
		CHECK(string_query.type->category() == TypeCategory::Char);
		CHECK(string_query.type->is_array());
		CHECK(string_query.type->is_const());
		REQUIRE(string_query.type->array_dimensions().size() == 1u);
		CHECK(string_query.type->array_dimensions().front() == 4u);
		CHECK(sema.getPublishedExpressionTypeId(string_expression).has_value());

		const ASTNode rolled_string = ASTNode::emplace_node<ExpressionNode>(StringLiteralNode(
			Token(Token::Type::StringLiteral, std::string_view("\"rollback\""), 3, 1, 0)));
		ExprId rolled_id{};
		{
			auto probe = context.beginScratchTransaction();
			const TypeSpecifierQueryResult inside = sema.analyzeExpressionTypeQuery(rolled_string);
			REQUIRE(inside.hasValue());
			const auto slot = sema.getSlot(rolled_string);
			REQUIRE(slot.has_value());
			rolled_id = slot->expression_result_id;
			REQUIRE(rolled_id);
			probe.rollback();
		}
		CHECK_FALSE(sema.getSlot(rolled_string).has_value());
		CHECK(sema.getExpressionTypeQuery(rolled_string).state == TypeSpecifierQueryResult::State::AnalyzedAbsent);
		CHECK_FALSE(sema.getPublishedExpressionTypeId(rolled_string).has_value());

		const ASTNode old_numeric = ASTNode::emplace_node<NumericLiteralNode>(
			Token(Token::Type::Literal, std::string_view("9"), 4, 1, 0), uint64_t{9}, TypeCategory::Int, TypeQualifier::None, 32);
		const ASTNode old_bool = ASTNode::emplace_node<BoolLiteralNode>(
			Token(Token::Type::Keyword, std::string_view("true"), 5, 1, 0), true);
		const ASTNode old_string = ASTNode::emplace_node<StringLiteralNode>(
			Token(Token::Type::StringLiteral, std::string_view("\"raw\""), 6, 1, 0));
		for (const ASTNode* old_literal : {&old_numeric, &old_bool, &old_string}) {
			const TypeSpecifierQueryResult raw_query = sema.getExpressionTypeQuery(*old_literal);
			CHECK_FALSE(raw_query.hasValue());
			CHECK(raw_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent);
		}
		const TypeSpecifierQueryResult old_arg_query = sema.getOverloadResolutionArgTypeQuery(old_numeric);
		CHECK_FALSE(old_arg_query.hasValue());
		CHECK(old_arg_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent);

		const ASTNode unpublished_string = ASTNode::emplace_node<ExpressionNode>(StringLiteralNode(
			Token(Token::Type::StringLiteral, std::string_view("\"unpublished\""), 7, 1, 0)));
		const CanonicalTypeId int_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
		SemanticSlot legacy;
		legacy.type_id = int_type;
		legacy.value_category = ValueCategory::LValue;
		fixture.setExpressionSlotForTest(unpublished_string, legacy);
		const TypeSpecifierQueryResult unpublished = sema.getExpressionTypeQuery(unpublished_string);
		CHECK_FALSE(unpublished.hasValue());
		CHECK(unpublished.state == TypeSpecifierQueryResult::State::NotYetAnalyzed);
	}

	TEST_CASE("Expression type query publishes static-member shape authority") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source =
			"int backing = 3; "
			"long long wide_backing = 5; "
			"using InnerFunction = int(double); "
			"using OuterFunction = InnerFunction*(int); "
			"struct StaticShapeHolder { "
			"static int& ref; "
			"static long long& wide_ref; "
			"static inline OuterFunction* (*callable)[3] = nullptr; "
			"}; "
			"int& StaticShapeHolder::ref = backing; "
			"long long& StaticShapeHolder::wide_ref = wide_backing; "
			"int readRef = StaticShapeHolder::ref; "
			"long long readWide = StaticShapeHolder::wide_ref; "
			"OuterFunction* (*readCallable)[3] = StaticShapeHolder::callable;";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		REQUIRE(!fixture.parser.parse().is_error());

		const auto find_initializer = [&](std::string_view variable_name) -> const ASTNode* {
			for (const ASTNode& root : fixture.parser.get_nodes()) {
				if (!root.is<VariableDeclarationNode>()) {
					continue;
				}
				const VariableDeclarationNode& declaration = root.as<VariableDeclarationNode>();
				if (declaration.declaration().identifier_token().value() != variable_name ||
					!declaration.initializer().has_value()) {
					continue;
				}
				const ASTNode& initializer = *declaration.initializer();
				if (initializer.is<ExpressionNode>()) {
					return &initializer;
				}
			}
			return nullptr;
		};

		const ASTNode* ref_expression = find_initializer("readRef");
		const ASTNode* wide_expression = find_initializer("readWide");
		const ASTNode* callable_expression = find_initializer("readCallable");
		REQUIRE(ref_expression != nullptr);
		REQUIRE(wide_expression != nullptr);
		REQUIRE(callable_expression != nullptr);
		CHECK(sema.getExpressionTypeQuery(*ref_expression).state == TypeSpecifierQueryResult::State::NotYetAnalyzed);

		const TypeSpecifierQueryResult wide_query = sema.analyzeExpressionTypeQuery(*wide_expression);
		REQUIRE(wide_query.hasValue());
		REQUIRE(wide_query.type.has_value());
		CHECK(wide_query.type->token().value() == "wide_ref"sv);
		CHECK(wide_query.type->reference_qualifier() == ReferenceQualifier::LValueReference);
		REQUIRE(wide_query.type->has_ordered_declarator());
		CHECK(wide_query.type->ordered_declarator_has_legacy_projection());
		const auto wide_slot = sema.getSlot(*wide_expression);
		REQUIRE(wide_slot.has_value());
		REQUIRE(wide_slot->expression_result_id);
		const SemanticStaticMemberQueryFact* wide_fact = context.staticMemberQueryFacts().find(wide_slot->expression_result_id);
		REQUIRE(wide_fact != nullptr);
		CHECK(wide_fact->type.token().value() == "wide_ref"sv);
		CHECK(wide_fact->type.reference_qualifier() == ReferenceQualifier::LValueReference);

		const TypeSpecifierQueryResult callable_query = sema.analyzeExpressionTypeQuery(*callable_expression);
		REQUIRE(callable_query.hasValue());
		REQUIRE(callable_query.type.has_value());
		CHECK(callable_query.type->token().value() == "callable"sv);
		REQUIRE(callable_query.type->has_ordered_declarator());
		CHECK_FALSE(callable_query.type->ordered_declarator_has_legacy_projection());
		const auto callable_slot = sema.getSlot(*callable_expression);
		REQUIRE(callable_slot.has_value());
		const SemanticStaticMemberQueryFact* callable_fact =
			context.staticMemberQueryFacts().find(callable_slot->expression_result_id);
		REQUIRE(callable_fact != nullptr);
		CHECK(callable_fact->type.token().value() == "callable"sv);
		CHECK_FALSE(callable_fact->type.ordered_declarator_has_legacy_projection());

		// A typed slot without published authority must fail closed even though
		// the qualified resolution table still knows the static member.
		SemanticExprInfo& unpublished_record =
			context.semanticExpressionResults().getMutable(wide_slot->expression_result_id);
		unpublished_record.flags = clearFlag(unpublished_record.flags, SemanticExprFlags::IsResultPublished);
		const TypeSpecifierQueryResult unpublished = sema.getExpressionTypeQuery(*wide_expression);
		CHECK_FALSE(unpublished.hasValue());
		CHECK(unpublished.state == TypeSpecifierQueryResult::State::AnalyzedAbsent);
	}

	TEST_CASE("Expression type query rolls back static-member query facts with result ids") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		const CanonicalTypeId int_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
		const ASTNode expression = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(
			Token(Token::Type::Literal, std::string_view("5"), 1, 1, 0), uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));

		ExprId provisional_id{};
		{
			auto probe = context.beginScratchTransaction();
			SemanticExprInfo published_info;
			published_info.type_id = int_type;
			published_info.value_category = ValueCategory::PRValue;
			published_info.source_value_category = ValueCategory::PRValue;
			published_info.flags = SemanticExprFlags::IsResultPublished;
			provisional_id = context.semanticExpressionResults().publish(published_info);
			SemanticSlot slot;
			slot.type_id = int_type;
			slot.value_category = ValueCategory::PRValue;
			slot.expression_result_id = provisional_id;
			fixture.setExpressionSlotForTest(expression, slot);
			SemanticStaticMemberQueryFact fact;
			fact.expression = provisional_id;
			fact.type = TypeSpecifierNode(TypeCategory::LongLong, TypeQualifier::None, 64,
				Token(Token::Type::Identifier, std::string_view("stale_static_ref"), 1, 1, 0), CVQualifier::None);
			context.staticMemberQueryFacts().publish(fact);
			const TypeSpecifierQueryResult inside = sema.getExpressionTypeQuery(expression);
			REQUIRE(inside.hasValue());
			REQUIRE(inside.type.has_value());
			CHECK(inside.type->token().value() == "stale_static_ref"sv);
			probe.rollback();
		}
		CHECK(context.staticMemberQueryFacts().find(provisional_id) == nullptr);
		CHECK(context.staticMemberQueryFacts().size() == 0);
		CHECK_FALSE(sema.getSlot(expression).has_value());

		const TypeSpecifierQueryResult reused_query = sema.analyzeExpressionTypeQuery(expression);
		REQUIRE(reused_query.hasValue());
		REQUIRE(reused_query.type.has_value());
		CHECK(reused_query.type->category() == TypeCategory::Int);
		const auto reused_slot = sema.getSlot(expression);
		REQUIRE(reused_slot.has_value());
		CHECK(reused_slot->expression_result_id == provisional_id);
		CHECK(context.staticMemberQueryFacts().find(provisional_id) == nullptr);
	}

	TEST_CASE("Standalone expression re-normalization preserves specialized published facts") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		auto& results = context.semanticExpressionResults();
		const CanonicalTypeId int_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));

		const Token first_token(Token::Type::Literal, std::string_view("7"), 1, 1, 0);
		const ASTNode expression = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(first_token, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
		SemanticExprInfo original;
		original.type_id = int_type;
		original.value_category = ValueCategory::PRValue;
		original.source_value_category = ValueCategory::PRValue;
		original.flags = SemanticExprFlags::IsResultPublished | SemanticExprFlags::IsThrowOperandPublished |
			SemanticExprFlags::IsInitializerConstructorPublished;
		original.throw_operand_type_id = TypeId{5};
		original.throw_operand_cv = CVQualifier::Const;
		original.initializer_constructor_cast_info_index = CastInfoIndex{7};
		const ExprId published_id = results.publish(original);
		SemanticSlot slot;
		slot.type_id = original.type_id;
		slot.value_category = original.value_category;
		slot.expression_result_id = published_id;
		fixture.setExpressionSlotForTest(expression, slot);

		REQUIRE(sema.analyzeExpressionTypeQuery(expression).hasValue());
		const SemanticExprInfo& refreshed = results.get(published_id);
		CHECK(refreshed.type_id == int_type);
		CHECK(hasFlag(refreshed.flags, SemanticExprFlags::IsResultPublished));
		CHECK(hasFlag(refreshed.flags, SemanticExprFlags::IsThrowOperandPublished));
		CHECK(hasFlag(refreshed.flags, SemanticExprFlags::IsInitializerConstructorPublished));
		CHECK(refreshed.throw_operand_type_id == TypeId{5});
		CHECK(refreshed.throw_operand_cv == CVQualifier::Const);
		CHECK(refreshed.initializer_constructor_cast_info_index.value == 7);

		// A genuinely different record without those authority flags must not
		// inherit the old facts.
		const Token second_token(Token::Type::Literal, std::string_view("8"), 2, 1, 0);
		const ASTNode separate = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(second_token, uint64_t{8}, TypeCategory::Int, TypeQualifier::None, 32));
		SemanticExprInfo plain;
		plain.type_id = int_type;
		plain.value_category = ValueCategory::PRValue;
		plain.source_value_category = ValueCategory::PRValue;
		plain.flags = SemanticExprFlags::IsResultPublished;
		const ExprId plain_id = results.publish(plain);
		SemanticSlot plain_slot;
		plain_slot.type_id = plain.type_id;
		plain_slot.value_category = plain.value_category;
		plain_slot.expression_result_id = plain_id;
		fixture.setExpressionSlotForTest(separate, plain_slot);

		REQUIRE(sema.analyzeExpressionTypeQuery(separate).hasValue());
		const SemanticExprInfo& refreshed_plain = results.get(plain_id);
		CHECK_FALSE(hasFlag(refreshed_plain.flags, SemanticExprFlags::IsThrowOperandPublished));
		CHECK_FALSE(hasFlag(refreshed_plain.flags, SemanticExprFlags::IsInitializerConstructorPublished));
		CHECK(refreshed_plain.throw_operand_type_id == TypeId{});
		CHECK(refreshed_plain.throw_operand_cv == CVQualifier::None);
		CHECK(refreshed_plain.initializer_constructor_cast_info_index.value == 0);
	}

	TEST_CASE("Expression type query fails closed for unpublished and rolled-back slots") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		SemanticAnalysis& sema = fixture.semantic_analysis;

		const Token token(Token::Type::Identifier, std::string_view("unpublished_query_slot"), 2, 1, 0);
		const ASTNode expression = ASTNode::emplace_node<ExpressionNode>(IdentifierNode(token));
		const CanonicalTypeId long_type = fixture.internTypeForTest(TypeSpecifierNode(
			TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None));
		SemanticSlot legacy;
		legacy.type_id = long_type;
		legacy.value_category = ValueCategory::LValue;
		{
			auto probe = context.beginScratchTransaction();
			fixture.setExpressionSlotForTest(expression, legacy);
			const TypeSpecifierQueryResult speculative = sema.getExpressionTypeQuery(expression);
			CHECK_FALSE(speculative.hasValue());
			CHECK(speculative.state == TypeSpecifierQueryResult::State::NotYetAnalyzed);
			probe.rollback();
		}
		CHECK(!sema.getSlot(expression).has_value());
		CHECK(!sema.getExpressionTypeQuery(expression).hasValue());
		{
			auto committed = context.beginScratchTransaction();
			fixture.setExpressionSlotForTest(expression, legacy);
			committed.commit();
		}
		const TypeSpecifierQueryResult queried = sema.getExpressionTypeQuery(expression);
		CHECK_FALSE(queried.hasValue());
		CHECK(queried.state == TypeSpecifierQueryResult::State::NotYetAnalyzed);
	}

	TEST_CASE("Published cast info accessor validates authority and cast index") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "struct Boxed { operator int() const { return 42; } }; "
			"int convert_boxed(const Boxed& value) { return const_cast<const Boxed&>(value); }";
		ScratchTransactionParserFixture fixture(context, source);
		SemanticAnalysis& sema = fixture.semantic_analysis;
		REQUIRE(!fixture.parser.parse().is_error());
		sema.run();
		REQUIRE(!sema.castInfoTable().empty());

		const Token token(Token::Type::Identifier, std::string_view("cast_accessor_operand"), 0, 0, 0);
		const ASTNode operand = ASTNode::emplace_node<ExpressionNode>(IdentifierNode(token));
		const void* key = static_cast<const void*>(&operand.as<ExpressionNode>());
		const auto stamp = [&fixture, key](const SemanticExprInfo& published, ExprId id) {
			fixture.setPublishedExpressionSlotForTest(key, published, id);
		};
		CHECK(!sema.getPublishedCastInfo(operand).has_value());
		CHECK(!sema.getPublishedCastInfo(ASTNode{}).has_value());
		CHECK(sema.getPublishedResultValueCategory(operand) == std::nullopt);

		auto& results = context.semanticExpressionResults();
		SemanticExprInfo info;
		info.flags = SemanticExprFlags::IsResultPublished;
		info.type_id = CanonicalTypeId{1};
		info.cast_info_index = CastInfoIndex{1};
		info.value_category = ValueCategory::PRValue;
		stamp(info, results.publish(info));
		const auto published_cast = sema.getPublishedCastInfo(operand);
		REQUIRE(published_cast.has_value());
		CHECK(published_cast->source_type_id == sema.castInfoTable()[0].source_type_id);
		CHECK(sema.getPublishedResultValueCategory(operand) == ValueCategory::PRValue);

		fixture.setExpressionResultIdForTest(key, ExprId{});
		CHECK(!sema.getPublishedCastInfo(operand).has_value());
		stamp(info, results.publish(info));

		SemanticExprInfo unpublished = info;
		unpublished.flags = SemanticExprFlags::None;
		stamp(unpublished, results.publish(unpublished));
		CHECK(!sema.getPublishedCastInfo(operand).has_value());
		CHECK(sema.getPublishedResultValueCategory(operand) == std::nullopt);

		SemanticExprInfo out_of_range = info;
		out_of_range.cast_info_index = CastInfoIndex{static_cast<uint16_t>(sema.castInfoTable().size() + 1u)};
		stamp(out_of_range, results.publish(out_of_range));
		CHECK(!sema.getPublishedCastInfo(operand).has_value());

		fixture.setExpressionResultIdForTest(key, ExprId{static_cast<uint32_t>(results.size() + 100u)});
		CHECK(!sema.getPublishedCastInfo(operand).has_value());
		CHECK(sema.getPublishedResultValueCategory(operand) == std::nullopt);
	}

	TEST_CASE("Frontend scratch rollback restores legacy type registry publication") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle retained_name = StringTable::getOrInternStringHandle("frontend_tx_retained_type");
		const StringHandle alias_name = StringTable::getOrInternStringHandle("frontend_tx_type_alias_binding");
		TypeCreationResult retained = add_struct_type(retained_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		getTypesByNameMap()[alias_name] = &retained.info;
		const size_t count_before = getTypeInfoCount();

		const StringHandle provisional_name = StringTable::getOrInternStringHandle("frontend_tx_provisional_type");
		const StringHandle nested_name = StringTable::getOrInternStringHandle("frontend_tx_nested_type");
		const StringHandle committed_name = StringTable::getOrInternStringHandle("frontend_tx_committed_type");
		{
			auto transaction = context.beginScratchTransaction();
			TypeCreationResult provisional = add_struct_type(provisional_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			getTypesByNameMap()[alias_name] = &provisional.info;
			CHECK(findTypeByName(provisional_name) == &provisional.info);
			CHECK(findTypeByName(alias_name) == &provisional.info);
			CHECK(getTypeInfoCount() == count_before + 1);
			{
				auto nested = context.beginScratchTransaction();
				TypeCreationResult nested_type = add_struct_type(nested_name, NamespaceRegistry::GLOBAL_NAMESPACE);
				CHECK(findTypeByName(nested_name) == &nested_type.info);
				nested.commit();
			}
			CHECK(findTypeByName(nested_name) != nullptr);
			transaction.rollback();
		}

		CHECK(getTypeInfoCount() == count_before);
		CHECK(findTypeByName(retained_name) == &retained.info);
		CHECK(findTypeByName(alias_name) == &retained.info);
		CHECK(findTypeByName(provisional_name) == nullptr);
		CHECK(findTypeByName(nested_name) == nullptr);

		{
			auto transaction = context.beginScratchTransaction();
			TypeCreationResult committed = add_struct_type(committed_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			transaction.commit();
			CHECK(findTypeByName(committed_name) == &committed.info);
		}

		CHECK(getTypeInfoCount() == count_before + 1);
		CHECK(findTypeByName(committed_name) != nullptr);
		CHECK(findTypeByName(provisional_name) == nullptr);
	}

	TEST_CASE("Frontend scratch rollback restores cold type payload publication") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle retained_name = StringTable::getOrInternStringHandle("frontend_tx_cold_retained_type");
		TypeCreationResult retained = add_user_type(retained_name, 32, NamespaceRegistry::GLOBAL_NAMESPACE);
		TemplateArgInfoVector retained_args;
		TypeInfo::TemplateArgInfo retained_arg;
		retained_arg.is_value = true;
		retained_arg.value = int64_t{7};
		retained_args.push_back(retained_arg);
		CHECK(storeTypeInfoTemplateArgs(retained_args) != TypeInfo::kNoTemplateArgs);
		const size_t type_before = getTypeInfoCount();
		const size_t dependent_name_before = getDependentQualifiedNameRecordCount();
		const size_t template_args_before = getTypeInfoTemplateArgsCount();
		const size_t cold_payload_before = getTemplateArgInfoColdPayloadCount();
		const size_t instantiation_context_before = getInstantiationContextCount();

		const StringHandle provisional_name = StringTable::getOrInternStringHandle("frontend_tx_cold_provisional_type");
		{
			auto transaction = context.beginScratchTransaction();
			TypeCreationResult provisional = add_user_type(provisional_name, 32, NamespaceRegistry::GLOBAL_NAMESPACE);
			TypeInfo::DependentQualifiedNameRecord record{};
			provisional.info.setDependentQualifiedName(std::move(record));
			TemplateArgInfoVector provisional_args;
			TypeInfo::TemplateArgInfo provisional_arg;
			provisional_arg.is_value = true;
			provisional_arg.value = int64_t{11};
			provisional_args.push_back(provisional_arg);
			CHECK(storeTypeInfoTemplateArgs(provisional_args) == template_args_before);
			storeInstantiationContext(TypeInfo::InstantiationContext{});
			TypeInfo::TemplateArgInfoColdPayload payload;
			payload.dependent_expr = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{3}, TypeCategory::Int, TypeQualifier::None, 32));
			storeTemplateArgInfoColdPayload(std::move(payload));
			CHECK(getDependentQualifiedNameRecordCount() == dependent_name_before + 1);
			CHECK(getTypeInfoTemplateArgsCount() == template_args_before + 1);
			CHECK(getTemplateArgInfoColdPayloadCount() == cold_payload_before + 1);
			CHECK(getInstantiationContextCount() == instantiation_context_before + 1);
			{
				auto nested = context.beginScratchTransaction();
				TypeInfo::TemplateArgInfoColdPayload nested_payload;
				nested_payload.dependent_expr = ASTNode::emplace_node<ExpressionNode>(
					NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));
				storeTemplateArgInfoColdPayload(std::move(nested_payload));
				nested.commit();
			}
			transaction.rollback();
		}

		CHECK(getTypeInfoCount() == type_before);
		CHECK(findTypeByName(retained_name) == &retained.info);
		CHECK(findTypeByName(provisional_name) == nullptr);
		CHECK(getDependentQualifiedNameRecordCount() == dependent_name_before);
		CHECK(getTypeInfoTemplateArgsCount() == template_args_before);
		CHECK(getTemplateArgInfoColdPayloadCount() == cold_payload_before);
		CHECK(getInstantiationContextCount() == instantiation_context_before);

		// The intern bucket entry created in the discarded transaction must not
		// survive its truncated argument list.
		TemplateArgInfoVector retry_args;
		TypeInfo::TemplateArgInfo retry_arg;
		retry_arg.is_value = true;
		retry_arg.value = int64_t{11};
		retry_args.push_back(retry_arg);
		CHECK(storeTypeInfoTemplateArgs(retry_args) == template_args_before);
		CHECK(getTypeInfoTemplateArgsCount() == template_args_before + 1);
	}

	TEST_CASE("Frontend scratch rollback restores pointer-keyed cold record publication") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle retained_name = StringTable::getOrInternStringHandle("frontend_tx_cold_arena_retained");
		TypeCreationResult retained = add_struct_type(retained_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		retained.info.setStructInfo(
			StructTypeInfo(retained_name, AccessSpecifier::Public, false, NamespaceRegistry::GLOBAL_NAMESPACE));
		const size_t structs_before = getStructTypeInfoCount();
		const size_t enums_before = getEnumTypeInfoCount();

		const StringHandle provisional_name = StringTable::getOrInternStringHandle("frontend_tx_cold_arena_provisional");
		const StringHandle provisional_enum_name = StringTable::getOrInternStringHandle("frontend_tx_cold_arena_enum");
		{
			auto transaction = context.beginScratchTransaction();
			TypeCreationResult provisional = add_struct_type(provisional_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			provisional.info.emplaceStructInfo(provisional_name, AccessSpecifier::Public, false, NamespaceRegistry::GLOBAL_NAMESPACE);
			TypeCreationResult provisional_enum = add_user_type(provisional_enum_name, 32, NamespaceRegistry::GLOBAL_NAMESPACE);
			provisional_enum.info.setEnumInfo(EnumTypeInfo(provisional_enum_name, false));
			CHECK(getStructTypeInfoCount() == structs_before + 1);
			CHECK(getEnumTypeInfoCount() == enums_before + 1);
			transaction.rollback();
		}

		CHECK(getStructTypeInfoCount() == structs_before);
		CHECK(getEnumTypeInfoCount() == enums_before);
		CHECK(findTypeByName(provisional_name) == nullptr);
		CHECK(findTypeByName(provisional_enum_name) == nullptr);
		CHECK(retained.info.getStructInfo() != nullptr);
	}

	TEST_CASE("Frontend scratch rollback restores in-place cold record bindings") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle survivor_name = StringTable::getOrInternStringHandle("frontend_tx_cold_arena_survivor");
		TypeCreationResult survivor = add_struct_type(survivor_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		const size_t structs_before = getStructTypeInfoCount();
		{
			auto transaction = context.beginScratchTransaction();
			survivor.info.setStructInfo(
				StructTypeInfo(survivor_name, AccessSpecifier::Public, false, NamespaceRegistry::GLOBAL_NAMESPACE));
			CHECK(getStructTypeInfoCount() == structs_before + 1);
			transaction.rollback();
		}

		// The pre-existing row is restored before cold arenas truncate.
		CHECK(survivor.info.getStructInfo() == nullptr);
		CHECK(getStructTypeInfoCount() == structs_before);
	}

	TEST_CASE("Frontend scratch rollback restores in-place cold payload bindings") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle survivor_name = StringTable::getOrInternStringHandle("frontend_tx_cold_payload_survivor");
		TypeCreationResult survivor = add_struct_type(survivor_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		const size_t lists_before = getTypeInfoTemplateArgsCount();
		const size_t dependent_names_before = getDependentQualifiedNameRecordCount();
		{
			auto transaction = context.beginScratchTransaction();
			TemplateArgInfoVector args;
			TypeInfo::TemplateArgInfo argument;
			argument.is_value = true;
			argument.value = int64_t{13};
			args.push_back(argument);
			survivor.info.setTemplateInstantiationInfo(QualifiedIdentifier{}, std::move(args), TemplateDeclId{});
			TypeInfo::DependentQualifiedNameRecord record{};
			survivor.info.setDependentQualifiedName(std::move(record));
			CHECK(getTypeInfoTemplateArgsCount() == lists_before + 1);
			CHECK(getDependentQualifiedNameRecordCount() == dependent_names_before + 1);
			transaction.rollback();
		}

		// The pre-existing row is restored before cold arenas truncate.
		CHECK(getTypeInfoTemplateArgsCount() == lists_before);
		CHECK(getDependentQualifiedNameRecordCount() == dependent_names_before);
		CHECK(survivor.info.templateArgs().empty());
		CHECK(survivor.info.dependentQualifiedName() == nullptr);
	}

	TEST_CASE("Frontend scratch rollback restores direct mutable type row access") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle type_name = StringTable::getOrInternStringHandle("frontend_tx_direct_mutation_type");
		TypeCreationResult survivor = add_struct_type(type_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		const NamespaceHandle original_namespace = survivor.info.namespaceHandle();
		const int original_size = survivor.info.fallback_size_bits_;
		{
			auto transaction = context.beginScratchTransaction();
			TypeInfo& mutable_row = getTypeInfoMut(survivor.index);
			REQUIRE(&mutable_row == &survivor.info);
			const NamespaceHandle replacement_namespace = gNamespaceRegistry.getOrCreateNamespace(
				NamespaceRegistry::GLOBAL_NAMESPACE,
				StringTable::getOrInternStringHandle("frontend_tx_direct_mutation_namespace"));
			mutable_row.setNamespaceHandle(replacement_namespace);
			mutable_row.fallback_size_bits_ = original_size + 64;
			transaction.rollback();
		}
		CHECK(survivor.info.namespaceHandle() == original_namespace);
		CHECK(survivor.info.fallback_size_bits_ == original_size);
	}

	TEST_CASE("Frontend scratch rollback retains cold records for direct row writes") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const StringHandle survivor_name = StringTable::getOrInternStringHandle("frontend_tx_bypass_survivor");
		TypeCreationResult survivor = add_struct_type(survivor_name, NamespaceRegistry::GLOBAL_NAMESPACE);
		const size_t structs_before = getStructTypeInfoCount();
		const size_t lists_before = getTypeInfoTemplateArgsCount();
		{
			auto transaction = context.beginScratchTransaction();
			const StringHandle transient_name = StringTable::getOrInternStringHandle("frontend_tx_bypass_transient");
			TypeCreationResult transient = add_struct_type(transient_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			transient.info.createStructInfo(transient_name, AccessSpecifier::Public, false, NamespaceRegistry::GLOBAL_NAMESPACE);
			TemplateArgInfoVector args;
			TypeInfo::TemplateArgInfo argument;
			argument.is_value = true;
			argument.value = int64_t{17};
			args.push_back(argument);
			transient.info.setTemplateInstantiationInfo(QualifiedIdentifier{}, std::move(args), TemplateDeclId{});
			survivor.info.struct_info_ = transient.info.getStructInfo();
			survivor.info.template_args_index_ = transient.info.template_args_index_;
			transaction.rollback();
		}
		CHECK(survivor.info.getStructInfo() != nullptr);
		CHECK_FALSE(survivor.info.templateArgs().empty());
		CHECK(getStructTypeInfoCount() >= structs_before + 1);
		CHECK(getTypeInfoTemplateArgsCount() >= lists_before + 1);
	}

	TEST_CASE("Frontend scratch rollback truncates legacy AST nodes") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const ASTNode survivor = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{3}, TypeCategory::Int, TypeQualifier::None, 32));
		const size_t baseline = gChunkedAnyStorage.size();
		{
			auto outer = context.beginScratchTransaction();
			ASTNode outer_node = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));
			{
				auto inner = context.beginScratchTransaction();
				ASTNode inner_node = ASTNode::emplace_node<ExpressionNode>(
					NumericLiteralNode(Token{}, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
				CHECK(gChunkedAnyStorage.size() == baseline + 2);
				inner.rollback();
				CHECK(gChunkedAnyStorage.size() == baseline + 1);
			}
			outer.rollback();
		}
		CHECK(gChunkedAnyStorage.size() == baseline);
		CHECK(std::get<unsigned long long>(std::get<NumericLiteralNode>(survivor.as<ExpressionNode>()).value()) == 3ULL);

		{
			auto committed = context.beginScratchTransaction();
			ASTNode committed_node = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{11}, TypeCategory::Int, TypeQualifier::None, 32));
			committed.commit();
		}
		CHECK(gChunkedAnyStorage.size() == baseline + 1);
	}

	TEST_CASE("Frontend scratch rollback restores parser context publication") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		Parser& parser = fixture.parser;
		const StringHandle member_context_name =
			StringTable::getOrInternStringHandle("frontend_tx_member_context");
		const StringHandle struct_context_name =
			StringTable::getOrInternStringHandle("frontend_tx_struct_context");
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		DeclarationNode declaration(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_function"), 1, 1, 0));
		FunctionDeclarationNode function(declaration);

		CHECK(fixture.memberContextDepthForTest() == 0u);
		CHECK(fixture.structContextDepthForTest() == 0u);
		CHECK(fixture.currentFunctionForTest() == nullptr);
		CHECK(fixture.currentLinkageForTest() == Linkage::None);
		{
			auto outer = context.beginScratchTransaction();
			fixture.pushMemberContextForTest(member_context_name);
			fixture.pushStructContextForTest(struct_context_name);
			fixture.setCurrentFunctionForTest(&function);
			fixture.setLinkageForTest(Linkage::C);
			CHECK(fixture.memberContextDepthForTest() == 1u);
			CHECK(fixture.structContextDepthForTest() == 1u);
			{
				auto inner = context.beginScratchTransaction();
				fixture.pushMemberContextForTest(member_context_name);
				fixture.pushStructContextForTest(struct_context_name);
				fixture.setCurrentFunctionForTest(nullptr);
				fixture.setLinkageForTest(Linkage::CPlusPlus);
				CHECK(fixture.memberContextDepthForTest() == 2u);
				CHECK(fixture.structContextDepthForTest() == 2u);
				inner.rollback();
			}
			CHECK(fixture.memberContextDepthForTest() == 1u);
			CHECK(fixture.structContextDepthForTest() == 1u);
			CHECK(fixture.currentFunctionForTest() == &function);
			CHECK(fixture.currentLinkageForTest() == Linkage::C);
			outer.rollback();
		}
		CHECK(fixture.memberContextDepthForTest() == 0u);
		CHECK(fixture.structContextDepthForTest() == 0u);
		CHECK(fixture.currentFunctionForTest() == nullptr);
		CHECK(fixture.currentLinkageForTest() == Linkage::None);

		{
			auto transaction = context.beginScratchTransaction();
			fixture.pushMemberContextForTest(member_context_name);
			CHECK_THROWS_AS(transaction.commit(), InternalError);
			transaction.rollback();
		}
		CHECK(fixture.memberContextDepthForTest() == 0u);
		CHECK(parser.get_nodes().empty());
	}

	TEST_CASE("Frontend scratch rollback restores remaining parser publication artifacts") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const StringHandle baseline_capture = StringTable::getOrInternStringHandle("frontend_tx_baseline_capture");
		const StringHandle outer_capture = StringTable::getOrInternStringHandle("frontend_tx_outer_capture");
		const StringHandle inner_capture = StringTable::getOrInternStringHandle("frontend_tx_inner_capture");
		TemplateArgumentVector baseline_args;
		baseline_args.push_back(TemplateTypeArg::makeValue(1, TypeCategory::Int));
		fixture.setPendingTemplateArgsForTest(std::move(baseline_args));
		fixture.setCallingConventionForTest(CallingConvention::Cdecl);

		CHECK(fixture.classTemplatePackDepthForTest() == 0u);
		CHECK(fixture.lambdaCaptureDepthForTest() == 0u);
		REQUIRE(fixture.hasPendingTemplateArgsForTest());
		CHECK(fixture.pendingTemplateArgCountForTest() == 1u);
		CHECK(fixture.pendingTemplateArgValueForTest(0) == 1);
		CHECK(fixture.callingConventionForTest() == CallingConvention::Cdecl);
		{
			auto outer = context.beginScratchTransaction();
			fixture.pushClassTemplatePackForTest("OuterPack", 3);
			fixture.pushLambdaCaptureForTest(outer_capture, LambdaCaptureNode::CaptureKind::ByReference);
			TemplateArgumentVector outer_args;
			outer_args.push_back(TemplateTypeArg::makeValue(7, TypeCategory::Int));
			fixture.setPendingTemplateArgsForTest(std::move(outer_args));
			fixture.setCallingConventionForTest(CallingConvention::Fastcall);
			CHECK(fixture.classTemplatePackDepthForTest() == 1u);
			CHECK(fixture.lambdaCaptureDepthForTest() == 1u);
			CHECK(fixture.classTemplatePackSizeForTest(0, 0) == 3u);
			CHECK(fixture.lambdaCaptureContainsForTest(0, outer_capture, LambdaCaptureNode::CaptureKind::ByReference));
			REQUIRE(fixture.hasPendingTemplateArgsForTest());
			CHECK(fixture.pendingTemplateArgValueForTest(0) == 7);
			CHECK(fixture.callingConventionForTest() == CallingConvention::Fastcall);
			{
				auto inner = context.beginScratchTransaction();
				fixture.pushClassTemplatePackForTest("InnerPack", 5);
				fixture.pushLambdaCaptureForTest(inner_capture, LambdaCaptureNode::CaptureKind::ByValue);
				TemplateArgumentVector inner_args;
				inner_args.push_back(TemplateTypeArg::makeValue(11, TypeCategory::Int));
				fixture.setPendingTemplateArgsForTest(std::move(inner_args));
				fixture.setCallingConventionForTest(CallingConvention::Vectorcall);
				CHECK(fixture.classTemplatePackDepthForTest() == 2u);
				CHECK(fixture.lambdaCaptureDepthForTest() == 2u);
				REQUIRE(fixture.hasPendingTemplateArgsForTest());
				CHECK(fixture.pendingTemplateArgValueForTest(0) == 11);
				CHECK(fixture.callingConventionForTest() == CallingConvention::Vectorcall);
				inner.rollback();
			}
			CHECK(fixture.classTemplatePackDepthForTest() == 1u);
			CHECK(fixture.lambdaCaptureDepthForTest() == 1u);
			CHECK(fixture.classTemplatePackSizeForTest(0, 0) == 3u);
			CHECK(fixture.lambdaCaptureContainsForTest(0, outer_capture, LambdaCaptureNode::CaptureKind::ByReference));
			REQUIRE(fixture.hasPendingTemplateArgsForTest());
			CHECK(fixture.pendingTemplateArgValueForTest(0) == 7);
			CHECK(fixture.callingConventionForTest() == CallingConvention::Fastcall);
			outer.rollback();
		}
		CHECK(fixture.classTemplatePackDepthForTest() == 0u);
		CHECK(fixture.lambdaCaptureDepthForTest() == 0u);
		REQUIRE(fixture.hasPendingTemplateArgsForTest());
		CHECK(fixture.pendingTemplateArgValueForTest(0) == 1);
		CHECK(fixture.callingConventionForTest() == CallingConvention::Cdecl);

		fixture.pushClassTemplatePackForTest("BaselinePack", 2);
		fixture.pushLambdaCaptureForTest(baseline_capture, LambdaCaptureNode::CaptureKind::ByValue);
		{
			auto transaction = context.beginScratchTransaction();
			fixture.openClassTemplatePackGuardForTest("GuardPack", 9);
			fixture.openLambdaCaptureGuardForTest(outer_capture, LambdaCaptureNode::CaptureKind::ByReference);
			CHECK(fixture.classTemplatePackDepthForTest() == 2u);
			CHECK(fixture.lambdaCaptureDepthForTest() == 2u);
			transaction.rollback();
			CHECK(fixture.classTemplatePackDepthForTest() == 1u);
			CHECK(fixture.lambdaCaptureDepthForTest() == 1u);
			fixture.closeClassTemplatePackGuardForTest();
			fixture.closeLambdaCaptureGuardForTest();
		}
		CHECK(fixture.classTemplatePackDepthForTest() == 1u);
		CHECK(fixture.lambdaCaptureDepthForTest() == 1u);
		CHECK(fixture.classTemplatePackSizeForTest(0, 0) == 2u);
		CHECK(fixture.lambdaCaptureContainsForTest(0, baseline_capture, LambdaCaptureNode::CaptureKind::ByValue));

		{
			auto transaction = context.beginScratchTransaction();
			fixture.pushClassTemplatePackForTest("RejectedPack", 1);
			fixture.pushLambdaCaptureForTest(inner_capture, LambdaCaptureNode::CaptureKind::ByValue);
			TemplateArgumentVector rejected_args;
			rejected_args.push_back(TemplateTypeArg::makeValue(13, TypeCategory::Int));
			fixture.setPendingTemplateArgsForTest(std::move(rejected_args));
			fixture.setCallingConventionForTest(CallingConvention::Vectorcall);
			CHECK_THROWS_AS(transaction.commit(), InternalError);
			transaction.rollback();
		}
		CHECK(fixture.classTemplatePackDepthForTest() == 1u);
		CHECK(fixture.lambdaCaptureDepthForTest() == 1u);
		REQUIRE(fixture.hasPendingTemplateArgsForTest());
		CHECK(fixture.pendingTemplateArgValueForTest(0) == 1);
		CHECK(fixture.callingConventionForTest() == CallingConvention::Cdecl);
	}

	TEST_CASE("Frontend scratch rollback restores in-place struct declaration rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const StringHandle owner_name = StringTable::getOrInternStringHandle("frontend_tx_struct_owner");
		ASTNode owner_node = ASTNode::emplace_node<StructDeclarationNode>(owner_name, false, false);
		StructDeclarationNode& owner = owner_node.as<StructDeclarationNode>();
		ASTNode member = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
		owner.mark_shape_only();
		CHECK(owner.members().empty());
		CHECK(owner.base_classes().empty());
		CHECK_FALSE(owner.is_final());
		CHECK_FALSE(owner.is_local_class());
		CHECK(owner.struct_body_state_tag() == StructDeclarationNode::StructBodyStateTag::ShapeOnly);
		{
			auto outer = context.beginScratchTransaction();
			owner.add_member(member, AccessSpecifier::Public);
			owner.add_base_class("FrontendOuterBase", TypeIndex{}, AccessSpecifier::Public, false, false);
			owner.set_is_final(true);
			owner.mark_materialized();
			CHECK(owner.members().size() == 1u);
			CHECK(owner.base_classes().size() == 1u);
			CHECK(owner.is_final());
			CHECK(owner.struct_body_state_tag() == StructDeclarationNode::StructBodyStateTag::Materialized);
			{
				auto inner = context.beginScratchTransaction();
				owner.add_member(member, AccessSpecifier::Private);
				owner.add_base_class("FrontendInnerBase", TypeIndex{}, AccessSpecifier::Private, false, false);
				owner.set_is_local_class(true);
				CHECK(owner.members().size() == 2u);
				CHECK(owner.base_classes().size() == 2u);
				CHECK(owner.is_local_class());
				inner.rollback();
			}
			CHECK(owner.members().size() == 1u);
			CHECK(owner.base_classes().size() == 1u);
			CHECK(owner.is_final());
			CHECK_FALSE(owner.is_local_class());
			CHECK(owner.struct_body_state_tag() == StructDeclarationNode::StructBodyStateTag::Materialized);
			outer.rollback();
		}
		CHECK(owner.members().empty());
		CHECK(owner.base_classes().empty());
		CHECK_FALSE(owner.is_final());
		CHECK_FALSE(owner.is_local_class());
		CHECK(owner.struct_body_state_tag() == StructDeclarationNode::StructBodyStateTag::ShapeOnly);

		{
			auto transaction = context.beginScratchTransaction();
			owner.add_member(member, AccessSpecifier::Public);
			owner.set_is_final(true);
			owner.mark_materialized();
			transaction.commit();
		}
		CHECK(owner.members().size() == 1u);
		CHECK(owner.is_final());
		CHECK(owner.struct_body_state_tag() == StructDeclarationNode::StructBodyStateTag::Materialized);
	}

	TEST_CASE("Frontend scratch rollback restores in-place function declaration rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		DeclarationNode declaration(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_function_owner"), 1, 1, 0));
		ASTNode owner_node = ASTNode::emplace_node<FunctionDeclarationNode>(declaration);
		FunctionDeclarationNode& owner = owner_node.as<FunctionDeclarationNode>();
		ASTNode block = ASTNode::emplace_node<BlockNode>();
		const StringHandle baseline_key = StringTable::getOrInternStringHandle("frontend_tx_function_baseline_key");
		const StringHandle outer_key = StringTable::getOrInternStringHandle("frontend_tx_function_outer_key");
		const StringHandle inner_key = StringTable::getOrInternStringHandle("frontend_tx_function_inner_key");
		owner.set_namespace_handle(NamespaceHandle{7});
		owner.set_entity_id(EntityId{8});
		owner.set_linkage(Linkage::C);
		owner.set_calling_convention(CallingConvention::Cdecl);
		owner.set_mangled_name("frontend_tx_baseline_mangled");
		owner.set_non_type_template_args({1});
		owner.set_lazy_member_registry_key(baseline_key);
		owner.set_is_inline(true);
		owner.decl_node().set_mangled_name("frontend_tx_baseline_declaration");
		{
			auto outer = context.beginScratchTransaction();
			owner.set_namespace_handle(NamespaceHandle{9});
			owner.decl_node().set_mangled_name("frontend_tx_outer_declaration");
			owner.set_entity_id(EntityId{10});
			owner.set_linkage(Linkage::CPlusPlus);
			owner.set_calling_convention(CallingConvention::Fastcall);
			owner.set_mangled_name("frontend_tx_outer_mangled");
			owner.set_non_type_template_args({2, 3});
			owner.set_lazy_member_registry_key(outer_key);
			owner.set_is_template_pattern(true);
			owner.set_is_inline(false);
			owner.add_parameter_node(block);
			REQUIRE(owner.set_definition(block));
			CHECK(owner.namespace_handle() == NamespaceHandle{9});
			CHECK(owner.entity_id() == EntityId{10});
			CHECK(owner.decl_node().mangled_name() == "frontend_tx_outer_declaration");
			CHECK(owner.linkage() == Linkage::CPlusPlus);
			CHECK(owner.calling_convention() == CallingConvention::Fastcall);
			CHECK(owner.mangled_name() == "frontend_tx_outer_mangled");
			CHECK(owner.non_type_template_args().size() == 2u);
			CHECK(owner.lazy_member_registry_key() == outer_key);
			CHECK(owner.is_template_pattern());
			CHECK_FALSE(owner.is_inline());
			CHECK(owner.parameter_nodes().size() == 1u);
			CHECK(owner.is_materialized());
			{
				auto inner = context.beginScratchTransaction();
				owner.set_namespace_handle(NamespaceHandle{11});
				owner.set_entity_id(EntityId{12});
				owner.decl_node().set_mangled_name("frontend_tx_inner_declaration");
				owner.set_linkage(Linkage::None);
				owner.set_calling_convention(CallingConvention::Vectorcall);
				owner.set_mangled_name("frontend_tx_inner_mangled");
				owner.set_non_type_template_args({4});
				owner.set_lazy_member_registry_key(inner_key);
				owner.set_is_template_pattern(false);
				CHECK(owner.namespace_handle() == NamespaceHandle{11});
				CHECK(owner.entity_id() == EntityId{12});
				CHECK(owner.decl_node().mangled_name() == "frontend_tx_inner_declaration");
				CHECK(owner.linkage() == Linkage::None);
				CHECK(owner.calling_convention() == CallingConvention::Vectorcall);
				CHECK(owner.mangled_name() == "frontend_tx_inner_mangled");
				CHECK(owner.non_type_template_args().size() == 1u);
				CHECK(owner.lazy_member_registry_key() == inner_key);
				CHECK_FALSE(owner.is_template_pattern());
				inner.rollback();
			}
			CHECK(owner.namespace_handle() == NamespaceHandle{9});
			CHECK(owner.entity_id() == EntityId{10});
			CHECK(owner.decl_node().mangled_name() == "frontend_tx_outer_declaration");
			CHECK(owner.linkage() == Linkage::CPlusPlus);
			CHECK(owner.calling_convention() == CallingConvention::Fastcall);
			CHECK(owner.mangled_name() == "frontend_tx_outer_mangled");
			CHECK(owner.non_type_template_args().size() == 2u);
			CHECK(owner.lazy_member_registry_key() == outer_key);
			CHECK(owner.is_template_pattern());
			CHECK_FALSE(owner.is_inline());
			CHECK(owner.parameter_nodes().size() == 1u);
			CHECK(owner.is_materialized());
			outer.rollback();
		}
		CHECK(owner.namespace_handle() == NamespaceHandle{7});
		CHECK(owner.entity_id() == EntityId{8});
		CHECK(owner.decl_node().mangled_name() == "frontend_tx_baseline_declaration");
		CHECK(owner.linkage() == Linkage::C);
		CHECK(owner.calling_convention() == CallingConvention::Cdecl);
		CHECK(owner.mangled_name() == "frontend_tx_baseline_mangled");
		REQUIRE(owner.non_type_template_args().size() == 1u);
		CHECK(owner.non_type_template_args()[0] == 1);
		CHECK(owner.lazy_member_registry_key() == baseline_key);
		CHECK_FALSE(owner.is_template_pattern());
		CHECK(owner.is_inline());
		CHECK(owner.parameter_nodes().empty());
		CHECK_FALSE(owner.get_definition().has_value());
		CHECK_FALSE(owner.is_materialized());

		{
			auto transaction = context.beginScratchTransaction();
			owner.set_mangled_name("frontend_tx_committed_mangled");
			owner.decl_node().set_mangled_name("frontend_tx_committed_declaration");
			owner.add_parameter_node(block);
			REQUIRE(owner.set_definition(block));
			transaction.commit();
		}
		CHECK(owner.mangled_name() == "frontend_tx_committed_mangled");
		CHECK(owner.decl_node().mangled_name() == "frontend_tx_committed_declaration");
		CHECK(owner.parameter_nodes().size() == 1u);
		CHECK(owner.is_materialized());
	}

	TEST_CASE("Frontend scratch rollback restores constructor and destructor declaration rewrites") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		const StringHandle owner_name = StringTable::getOrInternStringHandle("frontend_tx_constructor_owner");
		ASTNode constructor_node = ASTNode::emplace_node<ConstructorDeclarationNode>(owner_name, owner_name);
		ConstructorDeclarationNode& constructor = constructor_node.as<ConstructorDeclarationNode>();
		ASTNode destructor_node = ASTNode::emplace_node<DestructorDeclarationNode>(owner_name, owner_name);
		DestructorDeclarationNode& destructor = destructor_node.as<DestructorDeclarationNode>();
		ASTNode block = ASTNode::emplace_node<BlockNode>();
		const StringHandle baseline_key = StringTable::getOrInternStringHandle("frontend_tx_constructor_baseline_key");
		const StringHandle outer_key = StringTable::getOrInternStringHandle("frontend_tx_constructor_outer_key");
		const StringHandle destructor_baseline = StringTable::getOrInternStringHandle("frontend_tx_destructor_baseline");
		const StringHandle destructor_outer = StringTable::getOrInternStringHandle("frontend_tx_destructor_outer");
		const StringHandle destructor_inner = StringTable::getOrInternStringHandle("frontend_tx_destructor_inner");
		const StringHandle destructor_committed = StringTable::getOrInternStringHandle("frontend_tx_destructor_committed");
		constructor.set_owning_type_index(TypeIndex{7, TypeCategory::Struct});
		constructor.set_mangled_name("frontend_tx_constructor_baseline");
		constructor.set_lazy_member_registry_key(baseline_key);
		constructor.set_noexcept(false);
		destructor.set_mangled_name(destructor_baseline);
		destructor.set_lazy_member_registry_key(baseline_key);
		destructor.set_is_constexpr(false);
		const StringHandle baseline_parameter = StringTable::getOrInternStringHandle("frontend_tx_constructor_baseline_param");
		const StringHandle outer_parameter = StringTable::getOrInternStringHandle("frontend_tx_constructor_outer_param");
		const StringHandle inner_parameter = StringTable::getOrInternStringHandle("frontend_tx_constructor_inner_param");
		const auto set_bindings = [](auto& owner, StringHandle parameter, int64_t value) {
			TemplateParamNameVector names;
			names.push_back(parameter);
			TemplateArgInfoVector args;
			TypeInfo::TemplateArgInfo argument;
			argument.is_value = true;
			argument.value = value;
			args.push_back(argument);
			owner.set_outer_template_bindings(names, args);
		};
		set_bindings(constructor, baseline_parameter, 3);
		set_bindings(destructor, baseline_parameter, 3);
		{
			auto outer = context.beginScratchTransaction();
			constructor.set_owning_type_index(TypeIndex{9, TypeCategory::Struct});
			constructor.set_mangled_name("frontend_tx_constructor_outer");
			constructor.set_lazy_member_registry_key(outer_key);
			constructor.set_is_implicit(true);
			constructor.set_is_variadic(true);
			constructor.set_is_explicitly_defaulted(true);
			constructor.set_noexcept(true);
			constructor.add_parameter_node(block);
			REQUIRE(constructor.set_definition(block));
			destructor.set_mangled_name(destructor_outer);
			destructor.set_lazy_member_registry_key(outer_key);
			destructor.set_is_constexpr(true);
			destructor.set_is_inline(true);
			REQUIRE(destructor.set_definition(block));
			set_bindings(constructor, outer_parameter, 7);
			set_bindings(destructor, outer_parameter, 7);
			{
				auto inner = context.beginScratchTransaction();
				constructor.set_mangled_name("frontend_tx_constructor_inner");
				destructor.set_mangled_name(destructor_inner);
				destructor.set_noexcept(false);
				set_bindings(constructor, inner_parameter, 11);
				set_bindings(destructor, inner_parameter, 11);
				inner.rollback();
			}
			CHECK(constructor.mangled_name() == "frontend_tx_constructor_outer");
			CHECK(constructor.lazy_member_registry_key() == outer_key);
			CHECK(constructor.get_definition().has_value());
			CHECK(destructor.mangled_name() == destructor_outer);
			CHECK(destructor.lazy_member_registry_key() == outer_key);
			CHECK(destructor.is_noexcept());
			CHECK(destructor.get_definition().has_value());
			CHECK(constructor.outer_template_param_names()[0] == outer_parameter);
			CHECK(constructor.outer_template_args()[0].intValue() == 7);
			CHECK(destructor.outer_template_param_names()[0] == outer_parameter);
			CHECK(destructor.outer_template_args()[0].intValue() == 7);
			outer.rollback();
		}
		CHECK(constructor.owning_type_index() == TypeIndex{7, TypeCategory::Struct});
		CHECK(constructor.mangled_name() == "frontend_tx_constructor_baseline");
		CHECK(constructor.lazy_member_registry_key() == baseline_key);
		CHECK_FALSE(constructor.is_implicit());
		CHECK_FALSE(constructor.is_variadic());
		CHECK_FALSE(constructor.is_explicitly_defaulted());
		CHECK_FALSE(constructor.is_noexcept());
		CHECK(constructor.parameter_nodes().empty());
		CHECK_FALSE(constructor.get_definition().has_value());
		CHECK(destructor.mangled_name() == destructor_baseline);
		CHECK(destructor.lazy_member_registry_key() == baseline_key);
		CHECK(destructor.is_noexcept());
		CHECK_FALSE(destructor.is_constexpr());
		CHECK_FALSE(destructor.is_inline());
		CHECK_FALSE(destructor.get_definition().has_value());
		CHECK(constructor.outer_template_param_names()[0] == baseline_parameter);
		CHECK(constructor.outer_template_args()[0].intValue() == 3);
		CHECK(destructor.outer_template_param_names()[0] == baseline_parameter);
		CHECK(destructor.outer_template_args()[0].intValue() == 3);

		{
			auto committed = context.beginScratchTransaction();
			constructor.set_mangled_name("frontend_tx_constructor_committed");
			destructor.set_mangled_name(destructor_committed);
			committed.commit();
		}
		CHECK(constructor.mangled_name() == "frontend_tx_constructor_committed");
		CHECK(destructor.mangled_name() == destructor_committed);
	}

	TEST_CASE("Frontend scratch rollback restores standalone declaration and enum rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const StringHandle baseline_qualified = StringTable::getOrInternStringHandle("frontend_tx_baseline_owner");
		const StringHandle outer_qualified = StringTable::getOrInternStringHandle("frontend_tx_outer_owner");
		const StringHandle inner_qualified = StringTable::getOrInternStringHandle("frontend_tx_inner_owner");
		const StringHandle enum_name = StringTable::getOrInternStringHandle("frontend_tx_enum_owner");
		ASTNode declaration_node = ASTNode::emplace_node<DeclarationNode>(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_declaration_owner"), 1, 1, 0));
		DeclarationNode& declaration = declaration_node.as<DeclarationNode>();
		ASTNode enum_node = ASTNode::emplace_node<EnumDeclarationNode>(enum_name, false);
		EnumDeclarationNode& enum_declaration = enum_node.as<EnumDeclarationNode>();
		ASTNode dimension = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{4}, TypeCategory::Int, TypeQualifier::None, 32));
		ASTNode enumerator = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{3}, TypeCategory::Int, TypeQualifier::None, 32));
		declaration.set_mangled_name("frontend_tx_baseline_declaration");
		declaration.set_qualified_declarator_owner(baseline_qualified);
		declaration.set_custom_alignment(4);
		{
			auto outer = context.beginScratchTransaction();
			declaration.set_mangled_name("frontend_tx_outer_declaration");
			declaration.set_qualified_declarator_owner(outer_qualified);
			declaration.add_array_dimension(dimension);
			declaration.set_custom_alignment(8);
			declaration.set_parameter_pack(true);
			enum_declaration.set_underlying_type(int_type);
			enum_declaration.add_enumerator(enumerator);
			enum_declaration.set_is_forward_declaration(true);
			enum_declaration.set_entity_id(EntityId{21});
			CHECK(declaration.mangled_name() == "frontend_tx_outer_declaration");
			CHECK(declaration.qualified_declarator_owner() == outer_qualified);
			CHECK(declaration.array_dimensions().size() == 1u);
			CHECK(declaration.custom_alignment() == 8u);
			CHECK(declaration.is_parameter_pack());
			REQUIRE(enum_declaration.underlying_type().has_value());
			CHECK(enum_declaration.enumerators().size() == 1u);
			CHECK(enum_declaration.is_forward_declaration());
			CHECK(enum_declaration.entity_id() == EntityId{21});
			{
				auto inner = context.beginScratchTransaction();
				declaration.set_mangled_name("frontend_tx_inner_declaration");
				declaration.set_qualified_declarator_owner(inner_qualified);
				declaration.set_custom_alignment(16);
				enum_declaration.set_is_forward_declaration(false);
				enum_declaration.set_entity_id(EntityId{22});
				CHECK(declaration.mangled_name() == "frontend_tx_inner_declaration");
				CHECK(declaration.qualified_declarator_owner() == inner_qualified);
				CHECK(declaration.custom_alignment() == 16u);
				CHECK_FALSE(enum_declaration.is_forward_declaration());
				CHECK(enum_declaration.entity_id() == EntityId{22});
				inner.rollback();
			}
			CHECK(declaration.mangled_name() == "frontend_tx_outer_declaration");
			CHECK(declaration.qualified_declarator_owner() == outer_qualified);
			CHECK(declaration.array_dimensions().size() == 1u);
			CHECK(declaration.custom_alignment() == 8u);
			CHECK(declaration.is_parameter_pack());
			CHECK(enum_declaration.is_forward_declaration());
			CHECK(enum_declaration.entity_id() == EntityId{21});
			outer.rollback();
		}
		CHECK(declaration.mangled_name() == "frontend_tx_baseline_declaration");
		CHECK(declaration.qualified_declarator_owner() == baseline_qualified);
		CHECK(declaration.array_dimensions().empty());
		CHECK(declaration.custom_alignment() == 4u);
		CHECK_FALSE(declaration.is_parameter_pack());
		CHECK_FALSE(enum_declaration.underlying_type().has_value());
		CHECK(enum_declaration.enumerators().empty());
		CHECK_FALSE(enum_declaration.is_forward_declaration());
		CHECK(enum_declaration.entity_id() == EntityId{});

		{
			auto transaction = context.beginScratchTransaction();
			declaration.set_mangled_name("frontend_tx_committed_declaration");
			enum_declaration.add_enumerator(enumerator);
			enum_declaration.set_is_forward_declaration(true);
			transaction.commit();
		}
		CHECK(declaration.mangled_name() == "frontend_tx_committed_declaration");
		CHECK(enum_declaration.enumerators().size() == 1u);
		CHECK(enum_declaration.is_forward_declaration());
	}

	TEST_CASE("Frontend scratch rollback restores typedef declaration rewrites") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const Token alias_token(Token::Type::Identifier, std::string_view("frontend_tx_typedef_alias"), 1, 1, 0);
		ASTNode node = ASTNode::emplace_node<TypedefDeclarationNode>(int_type, alias_token);
		TypedefDeclarationNode& typedef_decl = node.as<TypedefDeclarationNode>();
		typedef_decl.set_lexical_scope_id(ScopeId{3});
		{
			auto outer = context.beginScratchTransaction();
			typedef_decl.set_lexical_scope_id(ScopeId{5});
			{
				auto inner = context.beginScratchTransaction();
				typedef_decl.set_lexical_scope_id(ScopeId{7});
				inner.rollback();
			}
			CHECK(typedef_decl.lexical_scope_id() == ScopeId{5});
			outer.rollback();
		}
		CHECK(typedef_decl.lexical_scope_id() == ScopeId{3});
		{
			auto committed = context.beginScratchTransaction();
			typedef_decl.set_lexical_scope_id(ScopeId{11});
			committed.commit();
		}
		CHECK(typedef_decl.lexical_scope_id() == ScopeId{11});
	}

	TEST_CASE("Frontend scratch rollback restores expression owner rewrites") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		const auto make_expression = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const Token identifier_token(Token::Type::Identifier, std::string_view("frontend_tx_owner_name"), 1, 1, 0);

		ASTNode identifier_node = ASTNode::emplace_node<IdentifierNode>(identifier_token);
		IdentifierNode& identifier = identifier_node.as<IdentifierNode>();
		ASTNode binary_node = ASTNode::emplace_node<BinaryOperatorNode>(Token{}, make_expression(1), make_expression(2));
		BinaryOperatorNode& binary = binary_node.as<BinaryOperatorNode>();
		ASTNode unary_node = ASTNode::emplace_node<UnaryOperatorNode>(Token{}, make_expression(3));
		UnaryOperatorNode& unary = unary_node.as<UnaryOperatorNode>();
		ASTNode if_node = ASTNode::emplace_node<IfStatementNode>(make_expression(1), make_expression(2));
		IfStatementNode& if_statement = if_node.as<IfStatementNode>();
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const DeclarationNode callee_declaration(int_type, identifier_token);
		ASTNode call_node = ASTNode::emplace_node<CallExprNode>(
			CalleeDescriptor::freeFunction(callee_declaration), ChunkedVector<ASTNode>{}, Token{});
		CallExprNode& call = call_node.as<CallExprNode>();
		ASTNode constructor_call_node = ASTNode::emplace_node<ConstructorCallNode>(int_type, ChunkedVector<ASTNode>{}, Token{});
		ConstructorCallNode& constructor_call = constructor_call_node.as<ConstructorCallNode>();
		ASTNode initializer_list_node = ASTNode::emplace_node<InitializerListNode>();
		InitializerListNode& initializer_list = initializer_list_node.as<InitializerListNode>();

		{
			auto outer = context.beginScratchTransaction();
			identifier.set_binding(IdentifierBinding::Global);
			identifier.set_resolved_name(StringTable::getOrInternStringHandle("frontend_tx_resolved_name"));
			binary.set_no_match_operator_overload();
			unary.mark_arithmetic_operator_validated();
			if_statement.set_constexpr_condition_value(true);
			call.add_argument(make_expression(4));
			call.set_mangled_name("frontend_tx_call_mangled");
			call.set_qualified_name("frontend_tx::call");
			call.set_template_arguments(std::vector<ASTNode>{make_expression(5)});
			call.set_deferred_overload_resolution();
			call.set_definition_lookup_record(FunctionCallDefinitionLookupRecord{});
			constructor_call.add_argument(make_expression(6));
			initializer_list.add_initializer(make_expression(7));
			{
				auto inner = context.beginScratchTransaction();
				identifier.set_binding(IdentifierBinding::Local);
				binary.set_ambiguous_operator_overload();
				call.set_mangled_name("frontend_tx_inner_call_mangled");
				initializer_list.add_initializer(make_expression(8));
				inner.rollback();
			}
			CHECK(identifier.binding() == IdentifierBinding::Global);
			CHECK(binary.has_no_match_operator_overload());
			CHECK(call.mangled_name() == "frontend_tx_call_mangled");
			CHECK(call.arguments().size() == 1u);
			CHECK(initializer_list.size() == 1u);
			outer.rollback();
		}
		CHECK(identifier.binding() == IdentifierBinding::Unresolved);
		CHECK_FALSE(identifier.resolved_name().isValid());
		CHECK_FALSE(binary.has_recorded_operator_overload_resolution());
		CHECK_FALSE(unary.arithmetic_operator_is_validated());
		CHECK_FALSE(if_statement.has_constexpr_condition_value());
		CHECK(call.arguments().empty());
		CHECK_FALSE(call.has_mangled_name());
		CHECK_FALSE(call.has_qualified_name());
		CHECK_FALSE(call.has_template_arguments());
		CHECK_FALSE(call.defers_overload_resolution());
		CHECK_FALSE(call.has_definition_lookup_record());
		CHECK(constructor_call.arguments().empty());
		CHECK(initializer_list.size() == 0u);

		{
			auto committed = context.beginScratchTransaction();
			identifier.set_binding(IdentifierBinding::Local);
			initializer_list.add_initializer(make_expression(9));
			committed.commit();
		}
		CHECK(identifier.binding() == IdentifierBinding::Local);
		CHECK(initializer_list.size() == 1u);
	}

	TEST_CASE("Frontend scratch rollback restores statement and parameter owner rewrites") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		const auto make_expression = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		ASTNode block_node = ASTNode::emplace_node<BlockNode>();
		BlockNode& block = block_node.as<BlockNode>();
		block.add_statement_node(make_expression(1));
		ASTNode ranged_for_node = ASTNode::emplace_node<RangedForStatementNode>(
			make_expression(2), make_expression(3), block_node, Token{});
		RangedForStatementNode& ranged_for = ranged_for_node.as<RangedForStatementNode>();
		ASTNode try_node = ASTNode::emplace_node<TryStatementNode>(block_node, std::vector<ASTNode>{}, Token{});
		TryStatementNode& try_statement = try_node.as<TryStatementNode>();
		const StringHandle parameter_name = StringTable::getOrInternStringHandle("frontend_tx_generic_parameter");
		ASTNode parameter_node = ASTNode::emplace_node<TemplateParameterNode>(parameter_name, Token{});
		TemplateParameterNode& parameter = parameter_node.as<TemplateParameterNode>();

		{
			auto outer = context.beginScratchTransaction();
			block.add_statement_node(make_expression(4));
			block.set_synthetic_decl_list(true);
			ranged_for.set_resolved_range_type(std::optional<TypeSpecifierNode>(int_type));
			ranged_for.set_resolved_begin_is_const(true);
			try_statement.set_is_ctor_dtor_function_try();
			parameter.set_registered_type_index(TypeIndex{5, TypeCategory::Struct});
			parameter.set_default_value(make_expression(5));
			parameter.set_default_value_position(SaveHandle{42});
			parameter.set_variadic(true);
			parameter.set_concept_constraint("frontend_tx_concept");
			parameter.set_concept_args(std::vector<ASTNode>{make_expression(6)});
			{
				auto inner = context.beginScratchTransaction();
				block.add_statement_node(make_expression(7));
				ranged_for.set_resolved_begin_is_const(false);
				parameter.set_variadic(false);
				inner.rollback();
			}
			CHECK(block.get_statements().size() == 2u);
			CHECK(block.is_synthetic_decl_list());
			CHECK(ranged_for.resolved_begin_is_const());
			CHECK(ranged_for.resolved_range_type().has_value());
			CHECK(try_statement.is_ctor_dtor_function_try());
			CHECK(parameter.is_variadic());
			outer.rollback();
		}
		CHECK(block.get_statements().size() == 1u);
		CHECK_FALSE(block.is_synthetic_decl_list());
		CHECK_FALSE(ranged_for.resolved_begin_is_const());
		CHECK_FALSE(ranged_for.resolved_range_type().has_value());
		CHECK_FALSE(try_statement.is_ctor_dtor_function_try());
		CHECK_FALSE(parameter.registered_type_index().is_valid());
		CHECK_FALSE(parameter.has_default());
		CHECK_FALSE(parameter.has_default_value_position());
		CHECK_FALSE(parameter.is_variadic());
		CHECK_FALSE(parameter.has_concept_constraint());
		CHECK_FALSE(parameter.has_concept_args());

		{
			auto committed = context.beginScratchTransaction();
			block.add_statement_node(make_expression(8));
			try_statement.set_is_ctor_dtor_function_try();
			parameter.set_variadic(true);
			committed.commit();
		}
		CHECK(block.get_statements().size() == 2u);
		CHECK(try_statement.is_ctor_dtor_function_try());
		CHECK(parameter.is_variadic());
	}

	TEST_CASE("Frontend scratch rollback truncates namespace declaration additions") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		ASTNode namespace_node = ASTNode::emplace_node<NamespaceDeclarationNode>(std::string_view("frontend_tx_namespace"));
		NamespaceDeclarationNode& namespace_decl = namespace_node.as<NamespaceDeclarationNode>();
		const auto make_declaration = [](uint64_t value) {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, value, TypeCategory::Int, TypeQualifier::None, 32));
		};
		namespace_decl.add_declaration(make_declaration(3));
		{
			auto outer = context.beginScratchTransaction();
			namespace_decl.add_declaration(make_declaration(5));
			{
				auto inner = context.beginScratchTransaction();
				namespace_decl.add_declaration(make_declaration(7));
				CHECK(namespace_decl.declarations().size() == 3u);
				inner.rollback();
			}
			CHECK(namespace_decl.declarations().size() == 2u);
			outer.rollback();
		}
		REQUIRE(namespace_decl.declarations().size() == 1u);
		CHECK(std::get<unsigned long long>(std::get<NumericLiteralNode>(namespace_decl.declarations()[0].as<ExpressionNode>()).value()) == 3ULL);
		{
			auto committed = context.beginScratchTransaction();
			namespace_decl.add_declaration(make_declaration(11));
			committed.commit();
		}
		CHECK(namespace_decl.declarations().size() == 2u);
	}

	TEST_CASE("Frontend scratch rollback restores template declaration rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		DeclarationNode declaration(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_template_function"), 1, 1, 0));
		ASTNode function_declaration = ASTNode::emplace_node<FunctionDeclarationNode>(declaration);
		ASTNode template_function_node = ASTNode::emplace_node<TemplateFunctionDeclarationNode>(
			TemplateParameterVector{}, function_declaration, std::nullopt);
		TemplateFunctionDeclarationNode& template_function = template_function_node.as<TemplateFunctionDeclarationNode>();
		const StringHandle class_name = StringTable::getOrInternStringHandle("frontend_tx_template_class");
		ASTNode class_declaration = ASTNode::emplace_node<StructDeclarationNode>(class_name, false, false);
		ASTNode template_class_node = ASTNode::emplace_node<TemplateClassDeclarationNode>(
			TemplateParameterVector{}, TemplateParamNameViewVector{}, class_declaration);
		TemplateClassDeclarationNode& template_class = template_class_node.as<TemplateClassDeclarationNode>();
		const StringHandle parameter_name = StringTable::getOrInternStringHandle("T");
		const Token parameter_token(Token::Type::Identifier, std::string_view("T"), 1, 1, 0);
		template_function.set_template_decl_id(TemplateDeclId{1});
		template_class.set_template_decl_id(TemplateDeclId{2});
		{
			auto outer = context.beginScratchTransaction();
			template_function.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
			template_function.set_template_decl_id(TemplateDeclId{3});
			template_class.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
			template_class.set_template_decl_id(TemplateDeclId{4});
			CHECK(template_function.template_parameters().size() == 1u);
			CHECK(template_function.template_decl_id() == TemplateDeclId{3});
			CHECK(template_class.template_parameters().size() == 1u);
			CHECK(template_class.template_decl_id() == TemplateDeclId{4});
			{
				auto inner = context.beginScratchTransaction();
				template_function.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
				template_function.set_template_decl_id(TemplateDeclId{5});
				template_class.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
				template_class.set_template_decl_id(TemplateDeclId{6});
				CHECK(template_function.template_parameters().size() == 2u);
				CHECK(template_function.template_decl_id() == TemplateDeclId{5});
				CHECK(template_class.template_parameters().size() == 2u);
				CHECK(template_class.template_decl_id() == TemplateDeclId{6});
				inner.rollback();
			}
			CHECK(template_function.template_parameters().size() == 1u);
			CHECK(template_function.template_decl_id() == TemplateDeclId{3});
			CHECK(template_class.template_parameters().size() == 1u);
			CHECK(template_class.template_decl_id() == TemplateDeclId{4});
			outer.rollback();
		}
		CHECK(template_function.template_parameters().empty());
		CHECK(template_function.template_decl_id() == TemplateDeclId{1});
		CHECK(template_class.template_parameters().empty());
		CHECK(template_class.template_decl_id() == TemplateDeclId{2});

		{
			auto transaction = context.beginScratchTransaction();
			template_function.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
			template_function.set_template_decl_id(TemplateDeclId{7});
			template_class.template_parameters().push_back(TemplateParameterNode(parameter_name, parameter_token));
			template_class.set_template_decl_id(TemplateDeclId{8});
			transaction.commit();
		}
		CHECK(template_function.template_parameters().size() == 1u);
		CHECK(template_function.template_decl_id() == TemplateDeclId{7});
		CHECK(template_class.template_parameters().size() == 1u);
		CHECK(template_class.template_decl_id() == TemplateDeclId{8});
	}

	TEST_CASE("Frontend scratch rollback restores alias variable and friend declaration rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const StringHandle alias_name = StringTable::getOrInternStringHandle("frontend_tx_template_alias");
		ASTNode alias_node = ASTNode::emplace_node<TemplateAliasNode>(
			TemplateParameterVector{}, TemplateParamNameVector{}, alias_name, int_type);
		TemplateAliasNode& alias = alias_node.as<TemplateAliasNode>();
		ASTNode variable_declaration = ASTNode::emplace_node<DeclarationNode>(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_template_variable"), 1, 1, 0));
		ASTNode variable_node = ASTNode::emplace_node<VariableDeclarationNode>(
			variable_declaration, std::nullopt, StorageClass::None);
		ASTNode template_variable_node = ASTNode::emplace_node<TemplateVariableDeclarationNode>(
			TemplateParameterVector{}, variable_node);
		TemplateVariableDeclarationNode& template_variable = template_variable_node.as<TemplateVariableDeclarationNode>();
		const StringHandle baseline_friend_name = StringTable::getOrInternStringHandle("frontend_tx_baseline_friend");
		const StringHandle outer_friend_name = StringTable::getOrInternStringHandle("frontend_tx_outer_friend");
		const StringHandle inner_friend_name = StringTable::getOrInternStringHandle("frontend_tx_inner_friend");
		ASTNode friend_node = ASTNode::emplace_node<FriendDeclarationNode>(FriendKind::Class, baseline_friend_name);
		FriendDeclarationNode& friend_declaration = friend_node.as<FriendDeclarationNode>();
		ASTNode bound = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));
		alias.set_template_decl_id(TemplateDeclId{9});
		friend_declaration.set_class_template_decl_id(TemplateDeclId{20});
		friend_declaration.set_class_template_name(baseline_friend_name);
		{
			auto outer = context.beginScratchTransaction();
			alias.set_template_decl_id(TemplateDeclId{10});
			alias.setArrayBoundExpressions({bound});
			template_variable.set_initializer_replay_metadata(1, TemplateDefinitionLookupContext{});
			friend_declaration.set_class_template_decl_id(TemplateDeclId{21});
			friend_declaration.set_class_template_name(outer_friend_name);
			friend_declaration.set_function_declaration(bound);
			CHECK(alias.template_decl_id() == TemplateDeclId{10});
			CHECK(alias.arrayBoundExpressions().size() == 1u);
			CHECK(template_variable.has_initializer_replay_position());
			CHECK(friend_declaration.class_template_decl_id() == TemplateDeclId{21});
			CHECK(friend_declaration.class_template_name() == outer_friend_name);
			CHECK(friend_declaration.function_declaration().has_value());
			{
				auto inner = context.beginScratchTransaction();
				alias.set_template_decl_id(TemplateDeclId{11});
				alias.setArrayBoundExpressions({bound, bound});
				template_variable.set_initializer_replay_metadata(2, TemplateDefinitionLookupContext{});
				friend_declaration.set_class_template_decl_id(TemplateDeclId{22});
				friend_declaration.set_class_template_name(inner_friend_name);
				CHECK(alias.template_decl_id() == TemplateDeclId{11});
				CHECK(alias.arrayBoundExpressions().size() == 2u);
				CHECK(friend_declaration.class_template_decl_id() == TemplateDeclId{22});
				CHECK(friend_declaration.class_template_name() == inner_friend_name);
				inner.rollback();
			}
			CHECK(alias.template_decl_id() == TemplateDeclId{10});
			CHECK(alias.arrayBoundExpressions().size() == 1u);
			CHECK(template_variable.has_initializer_replay_position());
			CHECK(friend_declaration.class_template_decl_id() == TemplateDeclId{21});
			CHECK(friend_declaration.class_template_name() == outer_friend_name);
			CHECK(friend_declaration.function_declaration().has_value());
			outer.rollback();
		}
		CHECK(alias.template_decl_id() == TemplateDeclId{9});
		CHECK(alias.arrayBoundExpressions().empty());
		CHECK_FALSE(template_variable.has_initializer_replay_position());
		CHECK(friend_declaration.class_template_decl_id() == TemplateDeclId{20});
		CHECK(friend_declaration.class_template_name() == baseline_friend_name);
		CHECK_FALSE(friend_declaration.function_declaration().has_value());
	}

	TEST_CASE("Frontend scratch rollback restores variable declaration rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		ASTNode declaration_node = ASTNode::emplace_node<DeclarationNode>(
			int_type, Token(Token::Type::Identifier, std::string_view("frontend_tx_variable_owner"), 1, 1, 0));
		ASTNode variable_node = ASTNode::emplace_node<VariableDeclarationNode>(
			declaration_node, std::nullopt, StorageClass::None);
		VariableDeclarationNode& variable = variable_node.as<VariableDeclarationNode>();
		ASTNode initializer = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{3}, TypeCategory::Int, TypeQualifier::None, 32));
		CHECK_FALSE(variable.initializer().has_value());
		CHECK(variable.storage_class() == StorageClass::None);
		CHECK_FALSE(variable.is_constexpr());
		CHECK_FALSE(variable.is_constinit());
		CHECK_FALSE(variable.is_thread_local());
		CHECK_FALSE(variable.is_selectany());
		CHECK(variable.linkage() == Linkage::None);
		{
			auto outer = context.beginScratchTransaction();
			variable.set_initializer(initializer);
			variable.set_is_constexpr(true);
			variable.set_linkage(Linkage::C);
			variable.set_is_selectany(true);
			variable.set_is_thread_local(true);
			CHECK(variable.initializer().has_value());
			CHECK(variable.is_constexpr());
			CHECK(variable.is_thread_local());
			CHECK(variable.is_selectany());
			CHECK(variable.linkage() == Linkage::C);
			{
				auto inner = context.beginScratchTransaction();
				variable.set_is_constinit(true);
				variable.set_linkage(Linkage::CPlusPlus);
				variable.set_is_selectany(false);
				CHECK(variable.is_constinit());
				CHECK(variable.linkage() == Linkage::CPlusPlus);
				CHECK_FALSE(variable.is_selectany());
				inner.rollback();
			}
			CHECK(variable.is_constexpr());
			CHECK_FALSE(variable.is_constinit());
			CHECK(variable.is_thread_local());
			CHECK(variable.is_selectany());
			CHECK(variable.linkage() == Linkage::C);
			outer.rollback();
		}
		CHECK_FALSE(variable.initializer().has_value());
		CHECK_FALSE(variable.is_constexpr());
		CHECK_FALSE(variable.is_constinit());
		CHECK_FALSE(variable.is_thread_local());
		CHECK_FALSE(variable.is_selectany());
		CHECK(variable.linkage() == Linkage::None);

		{
			auto transaction = context.beginScratchTransaction();
			variable.set_initializer(initializer);
			variable.set_is_constexpr(true);
			variable.set_linkage(Linkage::CPlusPlus);
			transaction.commit();
		}
		CHECK(variable.initializer().has_value());
		CHECK(variable.is_constexpr());
		CHECK(variable.linkage() == Linkage::CPlusPlus);
	}

	TEST_CASE("Frontend scratch rollback restores type specifier rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		TypeSpecifierNode& type = type_node.as<TypeSpecifierNode>();
		CHECK(type.category() == TypeCategory::Int);
		CHECK(type.size_in_bits() == 32);
		CHECK(type.cv_qualifier() == CVQualifier::None);
		CHECK(type.pointer_depth() == 0u);
		CHECK_FALSE(type.is_array());
		CHECK(type.reference_qualifier() == ReferenceQualifier::None);
		{
			auto outer = context.beginScratchTransaction();
			type.set_size_in_bits(64);
			type.set_cv_qualifier(CVQualifier::Const);
			type.add_pointer_level(CVQualifier::None);
			CHECK(type.size_in_bits() == 64);
			CHECK(type.cv_qualifier() == CVQualifier::Const);
			CHECK(type.pointer_depth() == 1u);
			{
				auto inner = context.beginScratchTransaction();
				type.add_pointer_level(CVQualifier::Volatile);
				type.set_array(true, 4);
				type.set_pack_expansion(true);
				type.set_reference_qualifier(ReferenceQualifier::LValueReference);
				CHECK(type.pointer_depth() == 2u);
				CHECK(type.is_array());
				CHECK(type.array_dimension_count() == 1u);
				CHECK(type.is_pack_expansion());
				CHECK(type.reference_qualifier() == ReferenceQualifier::LValueReference);
				inner.rollback();
			}
			CHECK(type.size_in_bits() == 64);
			CHECK(type.cv_qualifier() == CVQualifier::Const);
			CHECK(type.pointer_depth() == 1u);
			CHECK_FALSE(type.is_array());
			CHECK_FALSE(type.is_pack_expansion());
			CHECK(type.reference_qualifier() == ReferenceQualifier::None);
			outer.rollback();
		}
		CHECK(type.category() == TypeCategory::Int);
		CHECK(type.size_in_bits() == 32);
		CHECK(type.cv_qualifier() == CVQualifier::None);
		CHECK(type.pointer_depth() == 0u);
		CHECK_FALSE(type.is_array());

		{
			auto transaction = context.beginScratchTransaction();
			type.set_cv_qualifier(CVQualifier::Volatile);
			type.add_pointer_level(CVQualifier::Const);
			transaction.commit();
		}
		CHECK(type.cv_qualifier() == CVQualifier::Volatile);
		CHECK(type.pointer_depth() == 1u);
	}

	TEST_CASE("Frontend scratch rollback restores direct type specifier mutations") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		TypeSpecifierNode& type = type_node.as<TypeSpecifierNode>();
		const std::array<size_t, 2> dimensions{3, 4};
		type.set_array_dimensions(dimensions);
		TypeSpecifierNode source(TypeCategory::Double, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		source.add_pointer_level(CVQualifier::Const);
		{
			auto transaction = context.beginScratchTransaction();
			type.remove_outermost_array_dimension();
			type.set_pointee_array_declarator(true);
			type.markPointeeArrayAsArrayObject();
			type.set_concept_constraint("frontend_tx_direct_concept");
			CHECK(type.array_dimension_count() == 1u);
			CHECK(type.pointer_depth() == 0u);
			CHECK(type.has_concept_constraint());
			type.copy_indirection_from(source);
			CHECK(type.array_dimension_count() == 0u);
			CHECK(type.pointer_depth() == 1u);
			transaction.rollback();
		}
		REQUIRE(type.array_dimension_count() == 2u);
		CHECK(type.array_dimensions()[0] == 3u);
		CHECK(type.array_dimensions()[1] == 4u);
		CHECK_FALSE(type.has_pointee_array_declarator());
		CHECK(type.is_array());
		CHECK_FALSE(type.has_concept_constraint());
		CHECK(type.pointer_depth() == 0u);

		ASTNode ordered_node = ASTNode::emplace_node<TypeSpecifierNode>(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		TypeSpecifierNode& ordered = ordered_node.as<TypeSpecifierNode>();
		ordered.set_ordered_declarator({DeclaratorComponent::pointer(CVQualifier::None)});
		{
			auto transaction = context.beginScratchTransaction();
			ordered.prepend_ordered_declarator_component(DeclaratorComponent::lvalueReference());
			CHECK(ordered.declarator_components().size() == 2u);
			REQUIRE(ordered.remove_outermost_ordered_declarator_component());
			CHECK(ordered.declarator_components().size() == 1u);
			transaction.rollback();
		}
		CHECK(ordered.declarator_components().size() == 1u);
	}

	TEST_CASE("Frontend scratch rollback restores mutable type specifier accessors") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const auto make_expression = [] {
			return ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32));
		};
		ASTNode constructor_call_node = ASTNode::emplace_node<ConstructorCallNode>(int_type, ChunkedVector<ASTNode>{}, Token{});
		ConstructorCallNode& constructor_call = constructor_call_node.as<ConstructorCallNode>();
		const StringHandle parameter_name = StringTable::getOrInternStringHandle("frontend_tx_mutable_type_parameter");
		ASTNode parameter_node = ASTNode::emplace_node<TemplateParameterNode>(parameter_name, int_type, Token{});
		TemplateParameterNode& parameter = parameter_node.as<TemplateParameterNode>();
		ASTNode cast_node = ASTNode::emplace_node<StaticCastNode>(int_type, make_expression(), Token{}, StaticCastNode::Form::StaticCast);
		StaticCastNode& cast = cast_node.as<StaticCastNode>();
		ASTNode offsetof_node = ASTNode::emplace_node<OffsetofExprNode>(int_type, std::vector<Token>{}, Token{});
		OffsetofExprNode& offsetof_node_ref = offsetof_node.as<OffsetofExprNode>();
		{
			auto transaction = context.beginScratchTransaction();
			constructor_call.type_specifier_node().set_size_in_bits(64);
			parameter.type_specifier_node().set_size_in_bits(64);
			cast.target_type_node().set_size_in_bits(64);
			offsetof_node_ref.type_specifier_node().set_size_in_bits(64);
			CHECK(constructor_call.type_node().size_in_bits() == 64);
			CHECK(parameter.type_specifier_node().size_in_bits() == 64);
			CHECK(cast.target_type_node().size_in_bits() == 64);
			CHECK(offsetof_node_ref.type_specifier_node().size_in_bits() == 64);
			transaction.rollback();
		}
		CHECK(constructor_call.type_node().size_in_bits() == 32);
		CHECK(parameter.type_specifier_node().size_in_bits() == 32);
		CHECK(cast.target_type_node().size_in_bits() == 32);
		CHECK(offsetof_node_ref.type_specifier_node().size_in_bits() == 32);
	}

	TEST_CASE("Frontend scratch rollback restores in-place qualified identifier rewrites") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		Token identifier_token(Token::Type::Identifier, std::string_view("frontend_qid"), 1, 1, 0);
		ASTNode stored_node = ASTNode::emplace_node<ExpressionNode>(QualifiedIdentifierNode(NamespaceRegistry::GLOBAL_NAMESPACE, identifier_token));
		QualifiedIdentifierNode& qualified_identifier = std::get<QualifiedIdentifierNode>(stored_node.as<ExpressionNode>());
		const ASTNode template_argument = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));

		TypeInfo::DependentQualifiedNameRecord baseline_record{};
		baseline_record.owner_name = StringTable::getOrInternStringHandle("frontend_tx_baseline_owner");
		qualified_identifier.setDependentQualifiedName(baseline_record);
		const TypeInfo::DependentQualifiedNameRecord* baseline_record_pointer = qualified_identifier.dependentQualifiedName();
		REQUIRE(baseline_record_pointer != nullptr);
		REQUIRE_FALSE(qualified_identifier.has_template_arguments());
		{
			auto outer = context.beginScratchTransaction();
			TypeInfo::DependentQualifiedNameRecord outer_record{};
			outer_record.owner_name = StringTable::getOrInternStringHandle("frontend_tx_outer_owner");
			qualified_identifier.setDependentQualifiedName(outer_record);
			qualified_identifier.set_template_arguments(std::vector<ASTNode>{template_argument});
			const TypeInfo::DependentQualifiedNameRecord* outer_record_pointer = qualified_identifier.dependentQualifiedName();
			REQUIRE(outer_record_pointer != baseline_record_pointer);
			REQUIRE(qualified_identifier.has_template_arguments());
			{
				auto inner = context.beginScratchTransaction();
				TypeInfo::DependentQualifiedNameRecord inner_record{};
				inner_record.owner_name = StringTable::getOrInternStringHandle("frontend_tx_inner_owner");
				qualified_identifier.setDependentQualifiedName(inner_record);
				qualified_identifier.set_template_arguments(std::vector<ASTNode>{});
				inner.rollback();
			}
			CHECK(qualified_identifier.dependentQualifiedName() == outer_record_pointer);
			REQUIRE(qualified_identifier.has_template_arguments());
			CHECK(qualified_identifier.template_arguments()[0].raw_pointer() == template_argument.raw_pointer());
			outer.rollback();
		}
		CHECK(qualified_identifier.dependentQualifiedName() == baseline_record_pointer);
		CHECK_FALSE(qualified_identifier.has_template_arguments());

		TypeInfo::DependentQualifiedNameRecord committed_record{};
		committed_record.owner_name = StringTable::getOrInternStringHandle("frontend_tx_committed_owner");
		const TypeInfo::DependentQualifiedNameRecord* committed_record_pointer = nullptr;
		{
			auto transaction = context.beginScratchTransaction();
			qualified_identifier.setDependentQualifiedName(committed_record);
			committed_record_pointer = qualified_identifier.dependentQualifiedName();
			transaction.commit();
		}
		CHECK(qualified_identifier.dependentQualifiedName() == committed_record_pointer);
	}

	TEST_CASE("Frontend scratch rollback restores in-place outer template bindings") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		ScratchTransactionParserFixture fixture(context);
		const StringHandle struct_name = StringTable::getOrInternStringHandle("frontend_tx_binding_owner");
		ASTNode stored_node = ASTNode::emplace_node<StructDeclarationNode>(struct_name, false, false);
		StructDeclarationNode& owner = stored_node.as<StructDeclarationNode>();
		const StringHandle baseline_parameter = StringTable::getOrInternStringHandle("frontend_tx_baseline_param");
		const StringHandle outer_parameter = StringTable::getOrInternStringHandle("frontend_tx_outer_param");
		const StringHandle inner_parameter = StringTable::getOrInternStringHandle("frontend_tx_inner_param");
		const StringHandle committed_parameter = StringTable::getOrInternStringHandle("frontend_tx_committed_param");

		const auto make_argument = [](int64_t value) {
			TypeInfo::TemplateArgInfo argument;
			argument.is_value = true;
			argument.value = value;
			return argument;
		};
		const auto set_bindings = [&](StringHandle parameter, int64_t value) {
			TemplateParamNameVector names;
			names.push_back(parameter);
			TemplateArgInfoVector args;
			args.push_back(make_argument(value));
			owner.set_outer_template_bindings(names, args);
		};
		set_bindings(baseline_parameter, 3);
		REQUIRE(owner.outer_template_param_names().size() == 1u);
		REQUIRE(owner.outer_template_args().size() == 1u);
		REQUIRE(owner.outer_template_args()[0].intValue() == 3);

		{
			auto outer = context.beginScratchTransaction();
			set_bindings(outer_parameter, 7);
			CHECK(owner.outer_template_param_names()[0] == outer_parameter);
			CHECK(owner.outer_template_args()[0].intValue() == 7);
			{
				auto inner = context.beginScratchTransaction();
				set_bindings(inner_parameter, 11);
				CHECK(owner.outer_template_args()[0].intValue() == 11);
				inner.rollback();
			}
			CHECK(owner.outer_template_param_names()[0] == outer_parameter);
			CHECK(owner.outer_template_args()[0].intValue() == 7);
			outer.rollback();
		}
		CHECK(owner.outer_template_param_names()[0] == baseline_parameter);
		CHECK(owner.outer_template_args()[0].intValue() == 3);

		{
			auto transaction = context.beginScratchTransaction();
			set_bindings(committed_parameter, 13);
			transaction.commit();
		}
		CHECK(owner.outer_template_param_names()[0] == committed_parameter);
		CHECK(owner.outer_template_args()[0].intValue() == 13);
	}

	TEST_CASE("Frontend scratch rollback restores appended Parser root publication") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });

		FrontendContext context;
		CompileContext compile_context;
		const std::string code = "";
		Lexer lexer(code);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);

		const ASTNode survivor = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{3}, TypeCategory::Int, TypeQualifier::None, 32));
		parser.appendUserNode(survivor);
		const size_t root_baseline = parser.get_nodes().size();
		const size_t storage_baseline = gChunkedAnyStorage.size();
		{
			auto outer = context.beginScratchTransaction();
			const ASTNode user_root = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32));
			parser.appendUserNode(user_root);
			const ASTNode outer_late_root = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
			parser.registerLateMaterializedTopLevelNode(outer_late_root);
			{
				auto inner = context.beginScratchTransaction();
				const ASTNode inner_late_root = ASTNode::emplace_node<ExpressionNode>(
					NumericLiteralNode(Token{}, uint64_t{11}, TypeCategory::Int, TypeQualifier::None, 32));
				parser.registerLateMaterializedTopLevelNode(inner_late_root);
				CHECK(parser.get_nodes().size() == root_baseline + 3);
				inner.rollback();
			}
			CHECK(parser.get_nodes().size() == root_baseline + 2);
			CHECK(parser.instantiatedNodeCount() == 1u);
			outer.rollback();
		}
		CHECK(parser.get_nodes().size() == root_baseline);
		CHECK(parser.instantiatedNodeCount() == 0u);
		CHECK(gChunkedAnyStorage.size() == storage_baseline);
		CHECK(parser.takePendingSemanticRoots().empty());
		CHECK(parser.get_nodes()[0].raw_pointer() == survivor.raw_pointer());
	}

#if defined(_WIN32) && defined(_DEBUG)
	TEST_CASE("Frontend transaction admission rolls back each injected allocation failure") {
		initialize_native_types();
		bool admission_completed = false;
		size_t failed_admissions = 0;
		bool parser_journal_clean = true;
		bool namespace_journal_clean = true;
		for (size_t allocation_index = 1; allocation_index <= 1024 && !admission_completed; ++allocation_index) {
			FrontendContext context;
			CompileContext compile_context;
			const std::string code;
			Lexer lexer(code);
			SemanticAnalysis sema(compile_context, gSymbolTable);
			Parser parser(lexer, compile_context, sema);
			bool allocation_failed = false;
			try {
				auto transaction = [&]() {
					ScopedDebugAllocationFailure allocation_failure(allocation_index);
					return context.beginScratchTransaction();
				}();
				transaction.rollback();
				admission_completed = true;
			} catch (const std::bad_alloc&) {
				allocation_failed = true;
			}

			if (allocation_failed) {
				++failed_admissions;
				try {
					parser_journal_clean = parser.takePendingSemanticRoots().empty() && parser_journal_clean;
				} catch (const InternalError&) {
					parser_journal_clean = false;
				}
			} else {
				parser_journal_clean = parser.takePendingSemanticRoots().empty() && parser_journal_clean;
			}

			const size_t namespace_depth = gNamespaceRegistry.beginPublicationTransaction();
			namespace_journal_clean = (namespace_depth == 1) && namespace_journal_clean;
			for (size_t depth = namespace_depth; depth != 0; --depth) {
				gNamespaceRegistry.rollbackPublicationTransaction(depth);
			}
		}

		CHECK(failed_admissions >= 2);
		CHECK(admission_completed);
		CHECK(parser_journal_clean);
		CHECK(namespace_journal_clean);
	}

	TEST_CASE("Frontend nested admission failure preserves its outer transaction") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		bool admission_completed = false;
		size_t failed_admissions = 0;
		bool outer_state_survived = true;
		const StringHandle type_name = StringTable::getOrInternStringHandle("frontend_nested_fault_type");
		const StringHandle namespace_name = StringTable::getOrInternStringHandle("frontend_nested_fault_namespace");
		for (size_t allocation_index = 1; allocation_index <= 1024 && !admission_completed; ++allocation_index) {
			FrontendContext context;
			bindPersistentScopePublication(gSymbolTable);
			CompileContext compile_context;
			const std::string code;
			Lexer lexer(code);
			SemanticAnalysis sema(compile_context, gSymbolTable);
			Parser parser(lexer, compile_context, sema);
			const size_t original_types = getTypeInfoCount();
			const size_t original_type_names = getTypesByNameMap().size();
			const size_t original_native_types = getNativeTypesMap().size();
			const size_t original_namespaces = gNamespaceRegistry.currentSize();
			auto outer = context.beginScratchTransaction();
			const TypeCreationResult type = add_struct_type(type_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			gSymbolTable.insert_into_namespace(NamespaceRegistry::GLOBAL_NAMESPACE, type_name,
				ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{5}, TypeCategory::Int, TypeQualifier::None, 32)), false);
			const NamespaceHandle ns = gNamespaceRegistry.getOrCreateNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name);
			const ASTNode root = ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
			parser.appendUserNode(root);
			const size_t root_baseline = parser.get_nodes().size() - 1U;
			bool allocation_failed = false;
			try {
				auto inner = [&]() {
					ScopedDebugAllocationFailure allocation_failure(allocation_index);
					return context.beginScratchTransaction();
				}();
				inner.rollback();
				admission_completed = true;
			} catch (const std::bad_alloc&) {
				allocation_failed = true;
			}

			if (allocation_failed) {
				++failed_admissions;
				outer_state_survived = outer_state_survived && findTypeByName(type_name) == &type.info &&
					gSymbolTable.lookup_qualified(NamespaceRegistry::GLOBAL_NAMESPACE, type_name).has_value() &&
					gNamespaceRegistry.lookupNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name) == ns &&
					parser.get_nodes().size() == root_baseline + 1U;
				auto retry = context.beginScratchTransaction();
				retry.rollback();
			}

			outer.rollback();
			outer_state_survived = outer_state_survived && getTypeInfoCount() == original_types &&
				getTypesByNameMap().size() == original_type_names && getNativeTypesMap().size() == original_native_types &&
				!gSymbolTable.lookup_qualified(NamespaceRegistry::GLOBAL_NAMESPACE, type_name).has_value() &&
				gNamespaceRegistry.currentSize() == original_namespaces && parser.get_nodes().size() == root_baseline;
		}

		CHECK(failed_admissions >= 2);
		CHECK(admission_completed);
		CHECK(outer_state_survived);
	}

	TEST_CASE("Publication child commit preparation rolls back parameter keys after allocation failure") {
		bool preparation_completed = false;
		size_t failed_preparations = 0;
		for (size_t allocation_index = 1; allocation_index <= 32 && !preparation_completed; ++allocation_index) {
			FrontendContext context;
			DeclarationBuilder& builder = context.declarationBuilder();
			std::vector<ASTNode> parameters;
			parameters.reserve(32);
			for (size_t index = 0; index < 32; ++index) {
				const TypeCategory category = index % 2 == 0 ? TypeCategory::Int : TypeCategory::LongLong;
				const int size = category == TypeCategory::Int ? 32 : 64;
				const TypeSpecifierNode type(category, TypeQualifier::None, size, Token{}, CVQualifier::None);
				parameters.push_back(ASTNode::emplace_node<DeclarationNode>(type, Token{}));
			}

			const size_t original_parameter_lists = builder.telemetryParameterListInternCount();
			const size_t original_canonical_types = context.canonicalTypes().size();
			PublicationTransaction outer(builder);
			{
				PublicationTransaction child(builder);
				builder.internParameterListSignature(parameters, false, &child);
				bool allocation_failed = false;
				try {
					ScopedDebugAllocationFailure allocation_failure(allocation_index);
					child.prepareCommit();
					child.commit();
				} catch (const std::bad_alloc&) {
					allocation_failed = true;
				}

				if (allocation_failed) {
					++failed_preparations;
					child.rollback();
					CHECK(builder.telemetryParameterListInternCount() == original_parameter_lists);
					CHECK(context.canonicalTypes().size() == original_canonical_types);
				} else {
					preparation_completed = true;
					CHECK(builder.telemetryParameterListInternCount() == original_parameter_lists + 1);
				}
			}
			outer.rollback();
			CHECK(builder.telemetryParameterListInternCount() == original_parameter_lists);
			CHECK(context.canonicalTypes().size() == original_canonical_types);
		}

		CHECK(failed_preparations >= 1);
		CHECK(preparation_completed);
	}
#endif

	TEST_CASE("Frontend scratch transactions reject overlapping context journals") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		SymbolTable symbols;
		FrontendContext first;
		ScratchTransactionParserFixture parser_fixture_first(first);
		bindPersistentScopePublication(symbols);
		FrontendContext second;
		ScratchTransactionParserFixture parser_fixture_second(second);
		const size_t original_types = getTypeInfoCount();
		const size_t original_namespaces = gNamespaceRegistry.currentSize();
		const StringHandle type_name = StringTable::getOrInternStringHandle("frontend_tx_context_owner_type");
		const StringHandle namespace_name = StringTable::getOrInternStringHandle("frontend_tx_context_owner_namespace");
		const StringHandle nested_name = StringTable::getOrInternStringHandle("frontend_tx_context_owner_nested_type");
		const ASTNode literal = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{7}, TypeCategory::Int, TypeQualifier::None, 32));
		{
			auto outer = first.beginScratchTransaction();
			const TypeCreationResult type = add_struct_type(type_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			symbols.insert_into_namespace(NamespaceRegistry::GLOBAL_NAMESPACE, type_name, literal, false);
			const NamespaceHandle ns = gNamespaceRegistry.getOrCreateNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name);
			CHECK_THROWS_AS(second.beginScratchTransaction(), InternalError);
			CHECK(findTypeByName(type_name) == &type.info);
			CHECK(symbols.lookup_qualified(NamespaceRegistry::GLOBAL_NAMESPACE, type_name).has_value());
			CHECK(gNamespaceRegistry.lookupNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name) == ns);
			{
				auto inner = first.beginScratchTransaction();
				add_struct_type(nested_name, NamespaceRegistry::GLOBAL_NAMESPACE);
				inner.commit();
			}
			CHECK_THROWS_AS(second.beginScratchTransaction(), InternalError);
			outer.rollback();
		}
		CHECK(getTypeInfoCount() == original_types);
		CHECK_FALSE(symbols.lookup_qualified(NamespaceRegistry::GLOBAL_NAMESPACE, type_name).has_value());
		CHECK(gNamespaceRegistry.currentSize() == original_namespaces);
		CHECK(findTypeByName(type_name) == nullptr);
		CHECK(findTypeByName(nested_name) == nullptr);
		{
			auto owner = second.beginScratchTransaction();
			add_struct_type(type_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			CHECK_THROWS_AS(first.beginScratchTransaction(), InternalError);
			owner.commit();
		}
		CHECK(findTypeByName(type_name) != nullptr);
		{
			auto owner = first.beginScratchTransaction();
			add_struct_type(nested_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			owner.rollback();
		}
		CHECK(findTypeByName(type_name) != nullptr);
		CHECK(findTypeByName(nested_name) == nullptr);
		CHECK(getTypeInfoCount() == original_types + 1);
		try {
			auto owner = first.beginScratchTransaction();
			add_struct_type(nested_name, NamespaceRegistry::GLOBAL_NAMESPACE);
			throw InternalError("frontend transaction owner unwind probe");
		} catch (const InternalError&) {
		}
		CHECK(findTypeByName(nested_name) == nullptr);
		auto retry = second.beginScratchTransaction();
		retry.commit();
	}

	TEST_CASE("Frontend scratch transactions require a bound parser") {
		FrontendContext context;
		CHECK_THROWS_AS(context.beginScratchTransaction(), InternalError);
		ScratchTransactionParserFixture parser_fixture(context);
		{
			auto transaction = context.beginScratchTransaction();
			CHECK_THROWS_AS(context.unbindParserPublicationJournal(parser_fixture.parser), InternalError);
			transaction.rollback();
		}
		context.unbindParserPublicationJournal(parser_fixture.parser);
		CHECK_THROWS_AS(context.beginScratchTransaction(), InternalError);
	}

	TEST_CASE("Legacy type registry journal rejects out-of-order completion") {
		clearLegacyTypeTablesForTesting();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();
		const LegacyTypeRegistryJournalMark outer = beginLegacyTypeRegistryJournal();
		const LegacyTypeRegistryJournalMark inner = beginLegacyTypeRegistryJournal();
		CHECK_THROWS_AS(commitLegacyTypeRegistryJournal(outer), InternalError);
		commitLegacyTypeRegistryJournal(inner);
		rollbackLegacyTypeRegistryJournal(outer);
	}

	TEST_CASE("Frontend scratch rollback restores in-place symbol type normalization") {
		const std::string_view identifier = "frontend_tx_array_redeclaration";
		Token identifier_token(Token::Type::Identifier, identifier, 1, 1, 0);
		auto make_variable = [&](bool type_has_unsized_array) {
			TypeSpecifierNode type(
				TypeCategory::Int,
				TypeQualifier::None,
				32,
				identifier_token,
				CVQualifier::None);
			if (type_has_unsized_array) {
				type.set_unsized_outer_array_dimension(true);
			}
			DeclarationNode declaration(type, identifier_token);
			declaration.set_unsized_array(true);
			ASTNode declaration_node = ASTNode::emplace_node<DeclarationNode>(declaration);
			return ASTNode::emplace_node<VariableDeclarationNode>(
				declaration_node,
				std::nullopt,
				StorageClass::Extern);
		};

		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);
		const ASTNode existing_variable = make_variable(false);
		REQUIRE(table.insert(identifier, existing_variable));
		const auto& existing_type = existing_variable.as<VariableDeclarationNode>()
			.declaration().type_specifier_node();
		CHECK_FALSE(existing_type.is_array());

		{
			auto transaction = context.beginScratchTransaction();
			REQUIRE(table.insert(identifier, make_variable(true)));
			CHECK(existing_type.is_array());
			CHECK(existing_type.has_unsized_outer_array_dimension());
			{
				auto nested = context.beginScratchTransaction();
				Token nested_token(Token::Type::Literal, std::string_view("0"), 0, 0, 0);
				ASTNode nested_symbol = ASTNode::emplace_node<ExpressionNode>(
					NumericLiteralNode(nested_token, 7ULL, TypeCategory::Int, TypeQualifier::None, 32));
				REQUIRE(table.insert(
					std::string_view("frontend_tx_nested_type_journal_symbol"),
					nested_symbol));
				nested.commit();
			}
			CHECK(table.lookup("frontend_tx_nested_type_journal_symbol").has_value());
			transaction.rollback();
		}

		CHECK_FALSE(existing_type.is_array());
		CHECK_FALSE(existing_type.has_unsized_outer_array_dimension());
		const auto rolled_back_symbols = table.lookup_all(identifier);
		REQUIRE(rolled_back_symbols.size() == 1U);
		CHECK(rolled_back_symbols.front().raw_pointer() == existing_variable.raw_pointer());
		CHECK_FALSE(table.lookup("frontend_tx_nested_type_journal_symbol").has_value());

		{
			auto transaction = context.beginScratchTransaction();
			REQUIRE(table.insert(identifier, make_variable(true)));
			transaction.commit();
		}

		CHECK(existing_type.is_array());
		CHECK(existing_type.has_unsized_outer_array_dimension());
		const auto committed_symbols = table.lookup_all(identifier);
		REQUIRE(committed_symbols.size() == 1U);
		CHECK(committed_symbols.front().raw_pointer() == existing_variable.raw_pointer());
	}

	TEST_CASE("Destroying SymbolTable rolls back open nested type normalization journals") {
		const std::string_view identifier = "destroyed_table_array_redeclaration";
		Token identifier_token(Token::Type::Identifier, identifier, 1, 1, 0);
		auto make_variable = [&](bool type_has_unsized_array) {
			TypeSpecifierNode type(TypeCategory::Int, TypeQualifier::None, 32, identifier_token, CVQualifier::None);
			if (type_has_unsized_array) type.set_unsized_outer_array_dimension(true);
			DeclarationNode declaration(type, identifier_token);
			declaration.set_unsized_array(true);
			ASTNode declaration_node = ASTNode::emplace_node<DeclarationNode>(declaration);
			return ASTNode::emplace_node<VariableDeclarationNode>(declaration_node, std::nullopt, StorageClass::Extern);
		};
		auto run = [&](bool commit_outer) {
			std::optional<SymbolTable> slot;
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			slot.emplace();
			bindPersistentScopePublication(*slot);
			const ASTNode existing_variable = make_variable(false);
			REQUIRE(slot->insert(identifier, existing_variable));
			const auto& existing_type = existing_variable.as<VariableDeclarationNode>()
				.declaration().type_specifier_node();
			REQUIRE_FALSE(existing_type.is_array());

			auto outer = context.beginScratchTransaction();
			{
				auto inner = context.beginScratchTransaction();
				REQUIRE(slot->insert(identifier, make_variable(true)));
				CHECK(existing_type.is_array());
				CHECK(existing_type.has_unsized_outer_array_dimension());
				inner.commit();
			}
			slot.reset();
			CHECK_FALSE(existing_type.is_array());
			CHECK_FALSE(existing_type.has_unsized_outer_array_dimension());
			slot.emplace();
			if (commit_outer) outer.commit();
			else outer.rollback();
		};
		run(true);
		run(false);
	}

	TEST_CASE("Frontend scratch commit preserves symbol and namespace publication") {
		Token token(Token::Type::Literal, std::string_view("0"), 0, 0, 0);
		ASTNode symbol = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(token, 9ULL, TypeCategory::Int, TypeQualifier::None, 32));
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);
		const StringHandle namespace_name =
			StringTable::getOrInternStringHandle("frontend_tx_committed_namespace");
		const StringHandle symbol_name =
			StringTable::getOrInternStringHandle("frontend_tx_committed_symbol");

		auto transaction = context.beginScratchTransaction();
		const NamespaceHandle namespace_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name);
		table.enter_namespace(namespace_handle);
		REQUIRE(table.insert(StringTable::getStringView(symbol_name), symbol));
		table.exit_scope();
		transaction.commit();

		CHECK(gNamespaceRegistry.lookupNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, namespace_name) == namespace_handle);
		CHECK(gNamespaceRegistry.isDeclared(namespace_handle));
		CHECK(table.lookup_qualified(namespace_handle, symbol_name).has_value());
	}

	TEST_CASE("Scratch arena survives allocations larger than one block") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		const std::size_t first_size = 5000U;
		const std::size_t second_size = 16U;
		void* first = arena.allocate(first_size, alignof(std::max_align_t));
		void* second = arena.allocate(second_size, alignof(std::max_align_t));
		CHECK(first != nullptr);
		CHECK(second != nullptr);
		CHECK(arena.currentBytes() >= first_size + second_size);
		CHECK(arena.reservedBytes() >= 4096U);
		CHECK(arena.reservedBytes() >= arena.currentBytes());

		const ScratchArenaState checkpoint = arena.mark();
		arena.allocate(32U, alignof(std::max_align_t));
		arena.rollbackTo(checkpoint);
		CHECK(arena.currentBytes() >= first_size + second_size);
	}

	TEST_CASE("Scratch arena byte accounting includes alignment padding on rollback") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		CHECK(arena.allocate(1U, 1U) != nullptr);
		const uint64_t bytes_after_first = arena.currentBytes();
		CHECK(arena.allocate(1U, 8U) != nullptr);
		const uint64_t bytes_after_second = arena.currentBytes();
		CHECK(bytes_after_second > bytes_after_first);

		const ScratchArenaState checkpoint = arena.mark();
		arena.allocate(4U, 8U);
		arena.rollbackTo(checkpoint);
		CHECK(arena.currentBytes() == bytes_after_second);
	}

	TEST_CASE("Committed scratch objects are destroyed at arena teardown") {
		struct ScratchDestructionProbe {
			bool* destroyed_flag;
			explicit ScratchDestructionProbe(bool* destroyed_flag_in)
				: destroyed_flag(destroyed_flag_in) {
			}
			~ScratchDestructionProbe() {
				if (destroyed_flag != nullptr) {
					*destroyed_flag = true;
				}
			}
		};

		bool destroyed = false;
		{
			DiagnosticEngine diagnostics;
			MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
			ScratchProbeRegistry registry;
			ScratchTransaction probe(arena, registry);
			probe.arena().allocateObject<ScratchDestructionProbe>(&destroyed);
			probe.commit();
			CHECK(!destroyed);
		}
		CHECK(destroyed);
	}

	TEST_CASE("Scratch probe commit publishes registry entries") {
		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		ScratchProbeRegistry registry;

		{
			ScratchTransaction probe(arena, registry);
			CHECK(probe.registry().registerEntry() == 1);
			probe.commit();
		}

		CHECK(registry.committedCount() == 1);
		CHECK(registry.liveCount() == 1);
	}

	TEST_CASE("Scratch probe rollback runs destructors and discards bytes") {
		struct ScratchDestructionProbe {
			bool* destroyed_flag;
			explicit ScratchDestructionProbe(bool* destroyed_flag_in)
				: destroyed_flag(destroyed_flag_in) {
			}
			~ScratchDestructionProbe() {
				if (destroyed_flag != nullptr) {
					*destroyed_flag = true;
				}
			}
		};

		DiagnosticEngine diagnostics;
		MonotonicScratchArena arena(diagnostics, FrontendContext::kScratchByteLimit);
		ScratchProbeRegistry registry;
		bool destroyed = false;
		const uint64_t bytes_before = arena.currentBytes();

		{
			ScratchTransaction probe(arena, registry);
			probe.arena().allocateObject<ScratchDestructionProbe>(&destroyed);
			CHECK(arena.currentBytes() > bytes_before);
			probe.rollback();
		}

		CHECK(destroyed);
		CHECK(arena.currentBytes() == bytes_before);
		CHECK(arena.discardedBytes() > 0);
	}

	TEST_CASE("FrontendContext owns canonical type storage and accounts for its bytes") {
		FrontendContext context;
		CHECK(context.canonicalTypes().size() == 0);
		const TypeId integer = context.canonicalTypes().builtin(CanonicalBuiltinKind::Int);
		const TypeId pointer = context.canonicalTypes().pointer(integer);
		context.refreshSemanticDomainStats();
		const auto stats = context.canonicalTypes().arenaStats();
		CHECK(stats.used_bytes == 2 * sizeof(CanonicalTypeNode));
		CHECK(context.domainStats(AllocationDomain::Semantic).current_bytes == stats.used_bytes);
		CHECK(context.domainStats(AllocationDomain::Semantic).reserved_bytes == stats.reserved_bytes);
		{
			FrontendContext other;
			CHECK(other.canonicalTypes().size() == 0);
			other.canonicalTypes().builtin(CanonicalBuiltinKind::Double);
			CHECK(other.canonicalTypes().size() == 1);
		}
		CHECK(context.canonicalTypes().pointer(integer) == pointer);
		CHECK(context.canonicalTypes().size() == 2);
	}

	TEST_CASE("FrontendContext exposes active context and scratch telemetry") {
		FrontendContext outer;
		CHECK(FrontendContext::active() == &outer);
		{
			FrontendContext inner;
			CHECK(FrontendContext::active() == &inner);
		}
		CHECK(FrontendContext::active() == &outer);

		FrontendContext context;
		CHECK(&context.scratchArena() == &context.scratchArena());
		CHECK(context.scratchArena().byteLimit() == 64ULL * 1024 * 1024);
		CHECK_THROWS_AS(context.scratchArena().allocate(64ULL * 1024 * 1024 + 1, 1), CompileError);
		CHECK(context.diagnostics().count(DiagnosticSeverity::Fatal) == 1);
#if FLASHCPP_TRACK_INLINE_VECTOR_SPILLS
		const uint64_t spills_before = FlashCpp::inlineVectorSpillCount();
		const uint64_t overload_spills_before =
			FlashCpp::inlineVectorSpillCount(FlashCpp::InlineVectorSpillFamily::OverloadResolution);
		const uint64_t template_spills_before =
			FlashCpp::inlineVectorSpillCount(FlashCpp::InlineVectorSpillFamily::TemplateArgument);
		FlashCpp::OverloadVector<int, 2> overload_values;
		overload_values.push_back(1);
		overload_values.push_back(2);
		overload_values.push_back(3);
		FlashCpp::TemplateVector<TemplateTypeArg, 2>
			template_values;
		template_values.push_back(TemplateTypeArg{});
		template_values.push_back(TemplateTypeArg{});
		template_values.push_back(TemplateTypeArg{});
		CHECK(FlashCpp::inlineVectorSpillCount() == spills_before + 2);
		CHECK(context.inlineVectorSpillCount() == spills_before + 2);
		CHECK(FlashCpp::inlineVectorSpillCount(FlashCpp::InlineVectorSpillFamily::OverloadResolution) ==
			  overload_spills_before + 1);
		CHECK(FlashCpp::inlineVectorSpillCount(FlashCpp::InlineVectorSpillFamily::TemplateArgument) ==
			  template_spills_before + 1);
#endif
		context.refreshScratchDomainStats();
		const DomainByteStats scratch_stats = context.domainStats(AllocationDomain::Scratch);
		CHECK(scratch_stats.current_bytes == context.scratchArena().currentBytes());
		CHECK(scratch_stats.peak_bytes == context.scratchArena().peakBytes());
		CHECK(scratch_stats.reserved_bytes == context.scratchArena().reservedBytes());
		CHECK(scratch_stats.peak_reserved_bytes == context.scratchArena().peakReservedBytes());
	}

	TEST_CASE("FrontendContext telemetry snapshot reports a parsed translation unit") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto legacy_types = ScopeGuard([] { clearLegacyTypeTablesForTesting(); });
		initialize_native_types();

		const std::string code =
			"struct FrontendTelemetryBox { int value; };\n"
			"template<typename T> T frontend_telemetry_twice(T value) { return value + value; }\n"
			"int frontend_telemetry_entry() { FrontendTelemetryBox box{7}; return frontend_telemetry_twice(box.value); }\n";
		CompileContext compile_context;
		compile_context.setInputFile("frontend_telemetry_snapshot_test.cpp");
		Lexer lexer(code);
		FrontendContext context;
		bindPersistentScopePublication(gSymbolTable);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());

		FlashCpp::OverloadVector<int, 2> spill_probe;
		spill_probe.push_back(1);
		spill_probe.push_back(2);
		spill_probe.push_back(3);
		const FrontendTelemetrySnapshot telemetry = context.telemetrySnapshot();
		const std::size_t syntax_index = static_cast<std::size_t>(AllocationDomain::Syntax);
		CHECK(telemetry.domain_bytes[syntax_index].current_bytes > 0);
		CHECK(telemetry.domain_bytes[syntax_index].current_bytes == gChunkedAnyStorage.usedBytes());
		CHECK(telemetry.scope_records == context.scopeRecordCount());
		CHECK(telemetry.scope_records > 1);
		CHECK(telemetry.scope_arena_used_bytes == context.scopeArenaUsedBytes());
		CHECK(telemetry.scope_arena_reserved_bytes == context.scopeArenaReservedBytes());
		CHECK(telemetry.declaration_records == context.declarationCount());
		CHECK(telemetry.entity_records == context.entityCount());
		CHECK(telemetry.syntax_objects == gChunkedAnyStorage.size());
		CHECK(telemetry.canonical_type_records == context.canonicalTypes().size());
		CHECK(telemetry.dependent_expression_records == context.dependentExpressions().size());
		CHECK(telemetry.template_declaration_records == context.templateDecls().size());
		CHECK(telemetry.string_table_entries == FrontendContext::stringTableEntryCount());
		CHECK(telemetry.string_table_spelling_bytes == FrontendContext::stringTableSpellingBytes());
		CHECK(telemetry.inline_vector_spills == FlashCpp::inlineVectorSpillCount());
		for (std::size_t index = 0; index < telemetry.inline_vector_family_spills.size(); ++index) {
			CHECK(telemetry.inline_vector_family_spills[index] ==
				  FlashCpp::inlineVectorSpillCount(static_cast<FlashCpp::InlineVectorSpillFamily>(index)));
		}
#if FLASHCPP_TRACK_INLINE_VECTOR_SPILLS
		const std::size_t overload_index =
			static_cast<std::size_t>(FlashCpp::InlineVectorSpillFamily::OverloadResolution);
		CHECK(telemetry.inline_vector_spills > 0);
		CHECK(telemetry.inline_vector_family_spills[overload_index] > 0);
#endif
	}

	template<typename T>
	concept StoresDuplicateScopeId = requires(T scope) { scope.scope_id; };
	static_assert(!StoresDuplicateScopeId<Scope>);

	TEST_CASE("Scope publication rollback restores cursor topology and reuses provisional IDs") {
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);
		table.enter_scope(ScopeType::Block);
		const ScopeId retained_scope = table.currentScopeId();
		const ScopeRecord retained_record = context.scopeRecord(retained_scope);
		const size_t retained_count = table.scopeCount();
		(void)table.lookup("scope_rollback_retained");
		const ASTNode retained_node = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{1}, TypeCategory::Int, TypeQualifier::None, 32));
		REQUIRE(table.insert(std::string_view("scope_rollback_retained"), retained_node));

		ScopeId provisional_scope{};
		ScopeId provisional_namespace{};
		ScopeId nested_scope{};
		{
			auto outer = context.beginScratchTransaction();
			table.exit_scope();
			table.enter_scope(ScopeType::Block);
			provisional_scope = table.currentScopeId();
			REQUIRE(provisional_scope.value == retained_count + 1);
			table.enter_namespace("scope_rollback_namespace");
			provisional_namespace = table.currentScopeId();
			table.insert(std::string_view("scope_rollback_provisional"), retained_node);
			(void)table.lookup("scope_rollback_missing");
			const ScopeId speculative_lookup = table.lastLookupScopeId();
			{
				auto inner = context.beginScratchTransaction();
				table.enter_scope(ScopeType::Block);
				nested_scope = table.currentScopeId();
				table.insert(std::string_view("scope_rollback_nested"), retained_node);
				inner.commit();
			}
			table.exit_scope();
			table.exit_scope();
			table.exit_scope();
			CHECK(table.currentScopeId() == ScopeId{1});
			CHECK(table.lastLookupScopeId() == speculative_lookup);
			outer.rollback();
		}

		CHECK(table.scopeCount() == retained_count);
		CHECK(context.scopeRecordCount() == retained_count);
		CHECK(table.currentScopeId() == retained_scope);
		CHECK(context.currentScopeId() == retained_scope);
		CHECK(table.lastLookupScopeId() == retained_scope);
		CHECK(table.lastDeclaringScopeId() == retained_scope);
		CHECK(context.scopeRecord(retained_scope).parent_id == retained_record.parent_id);
		CHECK(context.scopeRecord(retained_scope).depth == retained_record.depth);
		CHECK(context.findScopeRecord(provisional_scope) == nullptr);
		CHECK(context.findScopeRecord(provisional_namespace) == nullptr);
		CHECK(context.findScopeRecord(nested_scope) == nullptr);
		CHECK(table.findScopeById(provisional_scope) == nullptr);
		CHECK(table.findScopeById(provisional_namespace) == nullptr);
		CHECK(table.findScopeById(nested_scope) == nullptr);
		CHECK(table.lookup("scope_rollback_retained").has_value());
		CHECK_FALSE(table.lookup("scope_rollback_provisional").has_value());
		CHECK_FALSE(table.lookup("scope_rollback_nested").has_value());

		{
			auto retry = context.beginScratchTransaction();
			table.exit_scope();
			table.enter_scope(ScopeType::Function);
			CHECK(table.currentScopeId() == provisional_scope);
			CHECK(context.scopeRecord(provisional_scope).parent_id == ScopeId{1});
			CHECK(context.scopeRecord(provisional_scope).depth == 2);
			retry.commit();
		}
		CHECK(table.scopeCount() == retained_count + 1);
		CHECK(context.scopeRecordCount() == retained_count + 1);
		{
			auto transaction = context.beginScratchTransaction();
			CHECK_THROWS_AS(context.resetPersistentScopes(), InternalError);
			CHECK(table.scopeCount() == retained_count + 1);
			CHECK(context.scopeRecordCount() == retained_count + 1);
			transaction.rollback();
		}
	}

	TEST_CASE("Nested scope transaction rollback restores parent while outer commit survives") {
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);
		table.enter_scope(ScopeType::Block);
		const ScopeId parent_scope = table.currentScopeId();
		const size_t parent_count = table.scopeCount();
		auto outer = context.beginScratchTransaction();
		table.enter_scope(ScopeType::Namespace);
		const ScopeId outer_scope = table.currentScopeId();
		{
			auto inner = context.beginScratchTransaction();
			table.enter_scope(ScopeType::Block);
			const ScopeId rolled_back_scope = table.currentScopeId();
			table.exit_scope();
			inner.rollback();
			CHECK(table.currentScopeId() == outer_scope);
			CHECK(context.currentScopeId() == outer_scope);
			CHECK(table.scopeCount() == parent_count + 1);
			CHECK(context.findScopeRecord(rolled_back_scope) == nullptr);
		}
		outer.commit();
		CHECK(table.currentScopeId() == outer_scope);
		CHECK(context.scopeRecord(outer_scope).parent_id == parent_scope);
		CHECK(table.scopeCount() == parent_count + 1);
		CHECK(context.scopeRecordCount() == parent_count + 1);
	}

	TEST_CASE("Deep scope transaction rollback truncates iterative scope publication") {
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(table);
		constexpr uint32_t depth = 1024;
		{
			auto transaction = context.beginScratchTransaction();
			for (uint32_t index = 0; index < depth; ++index) table.enter_scope(ScopeType::Block);
			REQUIRE(table.currentScopeId().value == depth + 1);
			REQUIRE(context.scopeRecordCount() == depth + 1);
			for (uint32_t index = 0; index < depth; ++index) table.exit_scope();
			CHECK(table.currentScopeId() == ScopeId{1});
			transaction.rollback();
		}
		CHECK(table.scopeCount() == 1);
		CHECK(context.scopeRecordCount() == 1);
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK(context.currentScopeId() == ScopeId{1});
		CHECK(table.findScopeById(ScopeId{2}) == nullptr);
		CHECK(context.findScopeRecord(ScopeId{2}) == nullptr);
	}

	TEST_CASE("Unbound symbol table publication rollback truncates legacy scope metadata") {
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		table.exit_scope();
		const size_t original_count = table.scopeCount();
		const ScopeId original_lookup = table.lastLookupScopeId();
		const size_t transaction_depth = table.beginPublicationTransaction();
		table.enter_scope(ScopeType::Namespace);
		const ScopeId provisional_scope = table.currentScopeId();
		CHECK(table.legacyScopeMetadata(provisional_scope).parent_id == ScopeId{1});
		(void)table.lookup("unbound_scope_rollback_missing");
		table.exit_scope();
		table.rollbackPublicationTransaction(transaction_depth);
		CHECK(table.scopeCount() == original_count);
		CHECK(table.findScopeById(provisional_scope) == nullptr);
		CHECK(table.lastLookupScopeId() == original_lookup);
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK_THROWS_AS(table.legacyScopeMetadata(provisional_scope), InternalError);
	}

	TEST_CASE("Late persistent scope binding rolls back with its frontend transaction") {
		SymbolTable table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		{
			auto transaction = context.beginScratchTransaction();
			bindPersistentScopePublication(table);
			table.enter_scope(ScopeType::Block);
			const ASTNode node = ASTNode::emplace_node<ExpressionNode>(NumericLiteralNode(Token{}, uint64_t{2}, TypeCategory::Int, TypeQualifier::None, 32));
			REQUIRE(table.insert(std::string_view("late_scope_binding"), node));
			transaction.rollback();
		}
		CHECK(table.scopeCount() == 1);
		CHECK(context.scopeRecordCount() == 1);
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK(context.currentScopeId() == ScopeId{1});
		CHECK_FALSE(table.lookup("late_scope_binding").has_value());
		{
			auto retry = context.beginScratchTransaction();
			table.enter_scope(ScopeType::Function);
			CHECK(table.currentScopeId() == ScopeId{2});
			retry.commit();
		}
		CHECK(table.scopeCount() == 2);
		CHECK(context.scopeRecord(ScopeId{2}).scope_type == ScopeType::Function);
	}

	TEST_CASE("Frontend rollback restores cursors of every bound symbol table") {
		SymbolTable first_table;
		SymbolTable second_table;
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		bindPersistentScopePublication(first_table);
		bindPersistentScopePublication(second_table);
		{
			auto transaction = context.beginScratchTransaction();
			first_table.enter_scope(ScopeType::Block);
			CHECK(second_table.currentScopeId() == ScopeId{1});
			transaction.rollback();
		}
		CHECK(first_table.scopeCount() == 1);
		CHECK(second_table.scopeCount() == 1);
		CHECK(first_table.currentScopeId() == ScopeId{1});
		CHECK(second_table.currentScopeId() == ScopeId{1});
		CHECK(context.currentScopeId() == ScopeId{1});
	}

	TEST_CASE("Scope slot identities survive deep exit and sibling publication") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();
		constexpr uint32_t depth = 4096;
		for (uint32_t index = 0; index < depth; ++index) {
			table.enter_scope(ScopeType::Block);
			REQUIRE(table.currentScopeId().value == index + 2);
			CHECK(context.currentScopeId() == table.currentScopeId());
		}
		for (uint32_t index = depth; index > 0; --index) {
			table.exit_scope();
			CHECK(table.currentScopeId().value == index);
		}
		table.enter_scope(ScopeType::Function);
		const ScopeId sibling_id = table.currentScopeId();
		CHECK(sibling_id.value == depth + 2);
		CHECK(context.scopeRecord(sibling_id).parent_id == ScopeId{1});
		CHECK(readScopeMetadata(table, ScopeId{2}).scope_type == ScopeType::Block);
		CHECK(readScopeMetadata(table, sibling_id).scope_type == ScopeType::Function);
		CHECK(table.findScopeById(ScopeId{}) == nullptr);
		CHECK(table.findScopeById(ScopeId{depth + 3}) == nullptr);
		CHECK_THROWS_AS(table.scopeById(ScopeId{}), InternalError);
		CHECK_THROWS_AS(table.scopeById(ScopeId{depth + 3}), InternalError);
		table.clear();
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK(context.currentScopeId() == ScopeId{1});
		CHECK(table.findScopeById(sibling_id) == nullptr);
		CHECK(table.scopeCount() == 1);
		CHECK(context.scopeCount() == 1);
	}

	TEST_CASE("SymbolTable scope exit moves cursor without destroying scope records") {
		SymbolTable table;
		const ScopeId global_id = table.currentScopeId();
		REQUIRE(global_id.value == 1u);
		REQUIRE(table.scopeCount() == 1u);
		REQUIRE(table.activeScopeDepth() == 1u);

		table.enter_scope(ScopeType::Block);
		const ScopeId block_id = table.currentScopeId();
		REQUIRE(block_id.value == 2u);
		REQUIRE(table.scopeCount() == 2u);
		REQUIRE(table.activeScopeDepth() == 2u);

		table.exit_scope();
		CHECK(table.currentScopeId() == global_id);
		CHECK(table.scopeCount() == 2u);
		CHECK(table.activeScopeDepth() == 1u);
	}

	TEST_CASE("SymbolTable records ScopeId on lookup sites") {
		SymbolTable table;
		table.enter_scope(ScopeType::Namespace);
		const ScopeId namespace_scope_id = table.currentScopeId();
		(void)table.lookup("missing_identifier");
		CHECK(table.lastLookupScopeId() == namespace_scope_id);
		table.exit_scope();
		CHECK(table.lastLookupScopeId() == namespace_scope_id);
	}

	TEST_CASE("get_current_using_declaration_handles prefers inner using-declarations") {
		SymbolTable table;
		const StringHandle ns_a_name = StringTable::getOrInternStringHandle("ReviewUsingA");
		const StringHandle ns_b_name = StringTable::getOrInternStringHandle("ReviewUsingB");
		NamespaceHandle ns_a = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_a_name);
		NamespaceHandle ns_b = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_b_name);

		table.enter_scope(ScopeType::Function);
		table.add_using_declaration("value", ns_a, "value");
		table.enter_scope(ScopeType::Block);
		table.add_using_declaration("value", ns_b, "value");

		const auto handles = table.get_current_using_declaration_handles();
		const auto it = handles.find("value");
		REQUIRE(it != handles.end());
		CHECK(it->second.first == ns_b);
	}

	TEST_CASE("insertGlobal records global ScopeId as declaring scope") {
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		Token token(Token::Type::Literal, std::string_view("0"), 0, 0, 0);
		ASTNode node = ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(token, 0ULL, TypeCategory::Int, TypeQualifier::None, 32));
		REQUIRE(table.insertGlobal("global_var", node));
		CHECK(table.lastDeclaringScopeId().value == 1u);
	}

	TEST_CASE("ASTNode get_if returns active node type or nullptr") {
		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token id_token(Token::Type::Identifier, std::string_view("get_if_probe"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode decl = ASTNode::emplace_node<DeclarationNode>(int_type, id_token);
		CHECK(decl.get_if<DeclarationNode>() != nullptr);
		CHECK(decl.get_if<FunctionDeclarationNode>() == nullptr);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on DeclarationNode") {
		SymbolTable table;
		table.enter_scope(ScopeType::Function);
		const ScopeId function_scope = table.currentScopeId();
		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token id_token(Token::Type::Identifier, std::string_view("scope_stamp_var"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode node = ASTNode::emplace_node<DeclarationNode>(int_type, id_token);
		REQUIRE(table.insert(std::string_view("scope_stamp_var"), node));
		const std::vector<ASTNode> symbols = table.lookup_all("scope_stamp_var");
		REQUIRE(symbols.size() == 1u);
		CHECK(symbols[0].as<DeclarationNode>().lexical_scope_id() == function_scope);
	}

	TEST_CASE("SymbolTable insert stamps distinct lexical ScopeIds across nested scopes") {
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();

		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token global_id(Token::Type::Identifier, std::string_view("scope_stamp_global_var"), 1, 1, 0);
		Token block_id(Token::Type::Identifier, std::string_view("scope_stamp_block_var"), 2, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);

		ASTNode global_node = ASTNode::emplace_node<DeclarationNode>(int_type, global_id);
		REQUIRE(table.insert(std::string_view("scope_stamp_global_var"), global_node));
		CHECK(table.lookup_all(std::string_view("scope_stamp_global_var"))[0]
				  .as<DeclarationNode>()
				  .lexical_scope_id() == global_scope);

		table.enter_scope(ScopeType::Block);
		const ScopeId block_scope = table.currentScopeId();
		REQUIRE(global_scope != block_scope);

		ASTNode block_node = ASTNode::emplace_node<DeclarationNode>(int_type, block_id);
		REQUIRE(table.insert(std::string_view("scope_stamp_block_var"), block_node));
		CHECK(table.lookup_all(std::string_view("scope_stamp_block_var"))[0]
				  .as<DeclarationNode>()
				  .lexical_scope_id() == block_scope);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on parsed FunctionDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "void scope_stamp_parsed_fn();";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_fn_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle fn_name = StringTable::getOrInternStringHandle("scope_stamp_parsed_fn");
		const std::vector<ASTNode> overloads =
			gSymbolTable.lookup_all(StringTable::getStringView(fn_name));
		REQUIRE(overloads.size() == 1u);
		CHECK(overloads[0]
				  .as<FunctionDeclarationNode>()
				  .decl_node()
				  .lexical_scope_id()
				  .value != 0u);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on parsed TemplateFunctionDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "template<class T> void scope_stamp_tmpl_fn(T);";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_tmpl_fn_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle fn_name = StringTable::getOrInternStringHandle("scope_stamp_tmpl_fn");
		const std::vector<ASTNode> overloads =
			gSymbolTable.lookup_all(StringTable::getStringView(fn_name));
		REQUIRE(overloads.size() == 1u);
		REQUIRE(overloads[0].is<TemplateFunctionDeclarationNode>());
		CHECK(overloads[0]
				  .as<TemplateFunctionDeclarationNode>()
				  .function_decl_node()
				  .decl_node()
				  .lexical_scope_id()
				  .value != 0u);
	}

	TEST_CASE("Member class template under published class publishes TemplateDeclId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct Outer {\n"
			"  template<typename T> struct Box;\n"
			"  template<typename T> struct Box { T value; };\n"
			"};\n"
			"template<typename T> struct FreeBox { T value; };\n";
		CompileContext test_context;
		test_context.setInputFile("member_class_template_decl_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle qualified_box =
			StringTable::getOrInternStringHandle("Outer::Box");
		const auto member_opt = gTemplateRegistry.lookupTemplate(qualified_box);
		REQUIRE(member_opt.has_value());
		REQUIRE(member_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& member =
			member_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(member.has_template_decl_id());
		REQUIRE(member.class_decl_node().has_template_decl_id());
		CHECK(member.template_decl_id() == member.class_decl_node().template_decl_id());

		const auto& box_members = member.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& value_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_type.has_template_parameter_decl());
		CHECK(value_type.template_decl_id() == member.template_decl_id());
		CHECK(value_type.template_parameter_index() == 0u);

		const StringHandle free_box = StringTable::getOrInternStringHandle("FreeBox");
		const auto free_opt = gTemplateRegistry.lookupTemplate(free_box);
		REQUIRE(free_opt.has_value());
		REQUIRE(free_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& free_box_tmpl =
			free_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(free_box_tmpl.has_template_decl_id());
		CHECK(free_box_tmpl.template_decl_id() != member.template_decl_id());
	}

	TEST_CASE("Member class template under published class template publishes TemplateDeclId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Outer> struct TemplateOwner {\n"
			"  template<typename Inner> struct Box;\n"
			"  template<typename Inner> struct Box { Inner value; };\n"
			"  template<typename Left, typename Right> struct Pair { Right value; };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("class_template_member_primary_decl_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		const auto box_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner::Box"));
		REQUIRE(box_opt.has_value());
		REQUIRE(box_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& box = box_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(box.has_template_decl_id());
		REQUIRE(box.class_decl_node().has_template_decl_id());
		CHECK(box.template_decl_id() == box.class_decl_node().template_decl_id());
		CHECK(box.template_decl_id() != owner.template_decl_id());

		const auto& box_members = box.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& value_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_type.has_template_parameter_decl());
		CHECK(value_type.template_decl_id() == box.template_decl_id());
		CHECK(value_type.template_parameter_index() == 0u);

		const auto pair_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner::Pair"));
		REQUIRE(pair_opt.has_value());
		REQUIRE(pair_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& pair = pair_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(pair.has_template_decl_id());
		CHECK(pair.template_decl_id() != box.template_decl_id());
		CHECK(pair.template_decl_id() != owner.template_decl_id());

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport value_import = importCanonicalType(table, value_type);
		REQUIRE(value_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(value_import.type == table.templateParameter(box.template_decl_id(), 0u));
	}

	TEST_CASE("Nested class in a class template publishes under template identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename OwnerValue> struct TemplateOwner {\n"
			"  struct Inner {\n"
			"    template<typename Value> struct Box { Value value; };\n"
			"  };\n"
			"};\n"
			"template<typename OwnerValue> struct OtherTemplateOwner {\n"
			"  struct Inner { int other; };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_class_in_class_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());
		REQUIRE(owner.class_decl_node().nested_classes().size() == 1u);
		REQUIRE(owner.class_decl_node().nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& inner =
			owner.class_decl_node().nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(inner.has_entity_id());

		const auto other_owner_opt = gTemplateRegistry.lookupTemplate(
			StringTable::getOrInternStringHandle("OtherTemplateOwner"));
		REQUIRE(other_owner_opt.has_value());
		REQUIRE(other_owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& other_owner =
			other_owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(other_owner.has_template_decl_id());
		REQUIRE(other_owner.class_decl_node().nested_classes().size() == 1u);
		REQUIRE(other_owner.class_decl_node().nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& other_inner =
			other_owner.class_decl_node().nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(other_inner.has_entity_id());
		CHECK(inner.entity_id() != other_inner.entity_id());

		const EntityRecord& inner_record = context.declarationBuilder().entity(inner.entity_id());
		CHECK(inner_record.owner_id == ownerIdFromTemplateDecl(owner.template_decl_id()));

		const auto box_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Inner::Box"));
		REQUIRE(box_opt.has_value());
		REQUIRE(box_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& box = box_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(box.has_template_decl_id());
		const auto published_box = context.templateDecls().findPrimaryClassTemplate(
			ownerIdFromClassEntity(inner.entity_id()),
			StringTable::getOrInternStringHandle("Box"));
		REQUIRE(published_box.has_value());
		CHECK(*published_box == box.template_decl_id());

		const auto& box_members = box.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& value_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_type.has_template_parameter_decl());
		CHECK(value_type.template_decl_id() == box.template_decl_id());
		CHECK(value_type.template_parameter_index() == 0u);
	}

	TEST_CASE("Nested member class template stamps Spec-rooted dependent members by owner") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename RootValue> struct Root {\n"
			"  template<typename Value> struct Rebind { using type = Value; };\n"
			"};\n"
			"template<typename Outer> struct TemplateOwner {\n"
			"  template<typename Inner> struct Box {\n"
			"    typename Root<Inner>::template Rebind<Inner>::type inner_value;\n"
			"  };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_member_template_spec_root_stamp_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		const auto box_opt = gTemplateRegistry.lookupTemplate(
			StringTable::getOrInternStringHandle("TemplateOwner::Box"));
		REQUIRE(box_opt.has_value());
		REQUIRE(box_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& box = box_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(box.has_template_decl_id());

		const auto& box_members = box.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& inner_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(inner_type.has_dependent_name_type());

		CanonicalTypeTable& table = context.canonicalTypes();
		const auto root_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Root"));
		REQUIRE(root_opt.has_value());
		REQUIRE(root_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& root = root_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(root.has_template_decl_id());
		const TypeId inner_parameter = table.templateParameter(box.template_decl_id(), 0u);
		const std::array<TypeId, 1> owner_args = {inner_parameter};
		const TypeId owner_spec = table.templateSpecialization(
			root.template_decl_id(), std::span<const TypeId>(owner_args));
		const std::array<TypeId, 1> inner_rebind_args = {inner_parameter};
		const TypeId inner_rebind = table.dependentTemplateMember(
			owner_spec, "Rebind", std::span<const TypeId>(inner_rebind_args));
		const TypeId inner_tip = inner_type.dependent_name_type();
		CHECK(table.node(inner_tip).kind == CanonicalTypeKind::DependentName);
		CHECK(table.node(table.node(inner_tip).child).kind == CanonicalTypeKind::DependentTemplateMember);
		CHECK(table.dependentNameIdentifier(table.node(inner_tip).child) == "Rebind");
		const TypeId inner_actual_owner = table.node(table.node(inner_tip).child).child;
		CHECK(table.node(inner_actual_owner).kind == CanonicalTypeKind::TemplateSpecialization);
		CHECK(table.node(inner_actual_owner).array_extent == table.node(owner_spec).array_extent);
		CHECK(table.templateArgumentType(table.templateSpecializationArguments(inner_actual_owner)) == inner_parameter);
		CHECK(table.node(table.node(inner_tip).child).child == owner_spec);
		CHECK(table.node(inner_tip).child == inner_rebind);
		CHECK(inner_type.dependent_name_type() == table.dependentName(inner_rebind, "type"));
	}

	TEST_CASE("Nested-class member template stamps Spec-rooted dependent members") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename RootValue> struct Root {\n"
			"  template<typename Value> struct Rebind { using type = Value; };\n"
			"};\n"
			"template<typename Owner> struct TemplateOwner {\n"
			"  struct Inner {\n"
			"    template<typename Value> struct Box {\n"
			"      typename Root<Value>::template Rebind<Value>::type value;\n"
			"    };\n"
			"  };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_class_member_template_spec_root_stamp_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TemplateOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());
		REQUIRE(owner.class_decl_node().nested_classes().size() == 1u);
		REQUIRE(owner.class_decl_node().nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& inner =
			owner.class_decl_node().nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(inner.has_entity_id());
		CHECK(context.declarationBuilder().entity(inner.entity_id()).owner_id ==
			  ownerIdFromTemplateDecl(owner.template_decl_id()));

		const auto box_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Inner::Box"));
		REQUIRE(box_opt.has_value());
		REQUIRE(box_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& box = box_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(box.has_template_decl_id());
		CHECK(context.templateDecls().findPrimaryClassTemplate(
			  ownerIdFromClassEntity(inner.entity_id()),
			  StringTable::getOrInternStringHandle("Box")) == box.template_decl_id());

		const auto& box_members = box.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& value_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_type.has_dependent_name_type());

		const auto root_opt = gTemplateRegistry.lookupTemplate(
			StringTable::getOrInternStringHandle("Root"));
		REQUIRE(root_opt.has_value());
		REQUIRE(root_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& root = root_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(root.has_template_decl_id());

		CanonicalTypeTable& table = context.canonicalTypes();
		const TypeId value_parameter = table.templateParameter(box.template_decl_id(), 0u);
		const std::array<TypeId, 1> root_args = {value_parameter};
		const TypeId root_spec = table.templateSpecialization(
			root.template_decl_id(), std::span<const TypeId>(root_args));
		const std::array<TypeId, 1> rebind_args = {value_parameter};
		const TypeId rebind = table.dependentTemplateMember(
			root_spec, "Rebind", std::span<const TypeId>(rebind_args));
		const TypeId value_type_id = value_type.dependent_name_type();
		REQUIRE(table.node(value_type_id).kind == CanonicalTypeKind::DependentName);
		const TypeId member_template_id = table.node(value_type_id).child;
		REQUIRE(table.node(member_template_id).kind == CanonicalTypeKind::DependentTemplateMember);
		CHECK(table.dependentNameIdentifier(member_template_id) == "Rebind");
		CHECK(table.node(member_template_id).child == root_spec);
		CHECK(member_template_id == rebind);
		CHECK(value_type_id == table.dependentName(rebind, "type"));
	}

	TEST_CASE("Member function template under published class template publishes TemplateDeclId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Outer> struct TemplateFunctionOwner {\n"
			"  template<typename Left, typename Right> Right select(Left left, Right right);\n"
			"  template<typename Left, typename Right> Right select(Left left, Right right) { return right; }\n"
			"  template<typename T> T* address(T* value) { return value; }\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("class_template_member_function_decl_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt = gTemplateRegistry.lookupTemplate(
			StringTable::getOrInternStringHandle("TemplateFunctionOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		const TemplateFunctionDeclarationNode* declaration = nullptr;
		const TemplateFunctionDeclarationNode* definition = nullptr;
		const TemplateFunctionDeclarationNode* address = nullptr;
		for (const StructMemberFunctionDecl& member : owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const StringHandle name =
				candidate.function_decl_node().decl_node().identifier_token().handle();
			if (StringTable::getStringView(name) == "select"sv) {
				if (candidate.function_decl_node().has_template_body_position()) {
					definition = &candidate;
				} else {
					declaration = &candidate;
				}
			} else if (StringTable::getStringView(name) == "address"sv) {
				address = &candidate;
			}
		}
		REQUIRE(declaration != nullptr);
		REQUIRE(definition != nullptr);
		REQUIRE(address != nullptr);
		REQUIRE(declaration->has_template_decl_id());
		REQUIRE(definition->has_template_decl_id());
		REQUIRE(address->has_template_decl_id());
		CHECK(declaration->template_decl_id() == definition->template_decl_id());
		CHECK(address->template_decl_id() != definition->template_decl_id());
		CHECK(definition->template_decl_id() != owner.template_decl_id());

		const FunctionDeclarationNode& selected = definition->function_decl_node();
		const TypeSpecifierNode& return_type = selected.decl_node().type_specifier_node();
		REQUIRE(return_type.has_template_parameter_decl());
		CHECK(return_type.template_decl_id() == definition->template_decl_id());
		CHECK(return_type.template_parameter_index() == 1u);
		REQUIRE(selected.parameter_nodes().size() == 2u);
		const TypeSpecifierNode& first_param =
			selected.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		const TypeSpecifierNode& second_param =
			selected.parameter_nodes()[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(first_param.has_template_parameter_decl());
		REQUIRE(second_param.has_template_parameter_decl());
		CHECK(first_param.template_decl_id() == definition->template_decl_id());
		CHECK(first_param.template_parameter_index() == 0u);
		CHECK(second_param.template_decl_id() == definition->template_decl_id());
		CHECK(second_param.template_parameter_index() == 1u);

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport return_import = importCanonicalType(table, return_type);
		REQUIRE(return_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(return_import.type == table.templateParameter(definition->template_decl_id(), 1u));
		const CanonicalTypeImport first_import = importCanonicalType(table, first_param);
		REQUIRE(first_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(first_import.type == table.templateParameter(definition->template_decl_id(), 0u));
	}

	TEST_CASE("Member function template declarations merge only matching signatures") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Outer> struct MergeOwner {\n"
			"  template<typename Left, typename Right> Right pick(Left left, Right right);\n"
			"  template<typename A, typename B> B pick(A left, B right) { return right; }\n"
			"  template<typename Value> Value pick(Value value) { return value; }\n"
			"  template<typename T> T* address(T* value) { return value; }\n"
			"  template<typename T> T* address(T value);\n"
			"};\n"
			"template<typename Outer> struct SecondMergeOwner {\n"
			"  template<typename Left, typename Right> Right pick(Left left, Right right) { return right; }\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_function_template_merge_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto merge_owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("MergeOwner"));
		REQUIRE(merge_owner_opt.has_value());
		REQUIRE(merge_owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& merge_owner =
			merge_owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(merge_owner.has_template_decl_id());

		const TemplateFunctionDeclarationNode* pick_pair_declaration = nullptr;
		const TemplateFunctionDeclarationNode* pick_pair_definition = nullptr;
		const TemplateFunctionDeclarationNode* pick_single = nullptr;
		const TemplateFunctionDeclarationNode* address_pointer = nullptr;
		const TemplateFunctionDeclarationNode* address_value = nullptr;
		for (const StructMemberFunctionDecl& member : merge_owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const std::string_view name =
				StringTable::getStringView(candidate.function_decl_node().decl_node().identifier_token().handle());
			const bool has_body = candidate.function_decl_node().has_template_body_position();
			if (name == "pick"sv) {
				if (candidate.template_parameters().size() == 2u) {
					if (has_body) {
						pick_pair_definition = &candidate;
					} else {
						pick_pair_declaration = &candidate;
					}
				} else {
					pick_single = &candidate;
				}
			} else if (name == "address"sv) {
				const TypeSpecifierNode& parameter_type =
					candidate.function_decl_node().parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
				if (candidate.template_parameters().size() == 1u && parameter_type.runtime_pointer_depth() > 0u) {
					address_pointer = &candidate;
				} else {
					address_value = &candidate;
				}
			}
		}
		REQUIRE(pick_pair_declaration != nullptr);
		REQUIRE(pick_pair_definition != nullptr);
		REQUIRE(pick_single != nullptr);
		REQUIRE(address_pointer != nullptr);
		REQUIRE(address_value != nullptr);
		REQUIRE(pick_pair_declaration->has_template_decl_id());
		REQUIRE(pick_pair_definition->has_template_decl_id());
		REQUIRE(pick_single->has_template_decl_id());
		REQUIRE(address_pointer->has_template_decl_id());
		REQUIRE(address_value->has_template_decl_id());

		// Renaming a template parameter does not make a new template.
		CHECK(pick_pair_declaration->template_decl_id() == pick_pair_definition->template_decl_id());
		// Different template arity and different function parameter types stay distinct.
		CHECK(pick_single->template_decl_id() != pick_pair_definition->template_decl_id());
		CHECK(address_pointer->template_decl_id() != address_value->template_decl_id());
		CHECK(address_pointer->template_decl_id() != pick_pair_definition->template_decl_id());

		const auto second_owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("SecondMergeOwner"));
		REQUIRE(second_owner_opt.has_value());
		REQUIRE(second_owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& second_owner =
			second_owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(second_owner.has_template_decl_id());
		const TemplateFunctionDeclarationNode* second_pick = nullptr;
		for (const StructMemberFunctionDecl& member : second_owner.class_decl_node().member_functions()) {
			if (member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				second_pick = &member.function_declaration.as<TemplateFunctionDeclarationNode>();
			}
		}
		REQUIRE(second_pick != nullptr);
		REQUIRE(second_pick->has_template_decl_id());
		// The same spelling and signature under a different owner is a different template.
		CHECK(second_pick->template_decl_id() != pick_pair_definition->template_decl_id());
		CHECK(second_pick->template_decl_id() != merge_owner.template_decl_id());
	}

	TEST_CASE("Member function template merge requires equivalent constraints") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T> concept MergeConstraint = sizeof(T) > 0;\n"
			"template<typename T> concept OtherMergeConstraint = sizeof(T) > 0;\n"
			"template<typename Outer> struct ConstrainedMergeOwner {\n"
			"  template<typename T> requires MergeConstraint<T> T convert(T value);\n"
			"  template<typename T> requires MergeConstraint<T> T convert(T value) { return value; }\n"
			"  template<typename T> requires OtherMergeConstraint<T> T convert(T value) { return value; }\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_function_template_constraint_merge_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("ConstrainedMergeOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		std::vector<const TemplateFunctionDeclarationNode*> constrained;
		for (const StructMemberFunctionDecl& member : owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			if (candidate.has_requires_clause()) {
				constrained.push_back(&candidate);
			}
		}
		REQUIRE(constrained.size() == 3u);
		const TemplateFunctionDeclarationNode* declaration = constrained[0];
		const TemplateFunctionDeclarationNode* definition = constrained[1];
		const TemplateFunctionDeclarationNode* other_constraint = constrained[2];
		REQUIRE(declaration->has_template_decl_id());
		REQUIRE(definition->has_template_decl_id());
		REQUIRE(other_constraint->has_template_decl_id());
		CHECK(declaration->template_decl_id() == definition->template_decl_id());
		CHECK(other_constraint->template_decl_id() != definition->template_decl_id());
	}

	TEST_CASE("Member function template merge accepts omitted and matching type defaults") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Outer> struct DefaultMergeOwner {\n"
			"  template<typename T = int> T repeat(T value);\n"
			"  template<typename T = int> T repeat(T value) { return value; }\n"
			"  template<typename T = long long> T widen(T value);\n"
			"  template<typename T> T widen(T value) { return value; }\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_function_template_default_merge_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("DefaultMergeOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		std::vector<const TemplateFunctionDeclarationNode*> repeats;
		std::vector<const TemplateFunctionDeclarationNode*> widens;
		for (const StructMemberFunctionDecl& member : owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const std::string_view name =
				StringTable::getStringView(candidate.function_decl_node().decl_node().identifier_token().handle());
			if (name == "repeat"sv) {
				repeats.push_back(&candidate);
			} else if (name == "widen"sv) {
				widens.push_back(&candidate);
			}
		}
		REQUIRE(repeats.size() == 2u);
		REQUIRE(widens.size() == 2u);
		const TemplateFunctionDeclarationNode* repeat_declaration = nullptr;
		const TemplateFunctionDeclarationNode* repeat_definition = nullptr;
		for (const TemplateFunctionDeclarationNode* candidate : repeats) {
			if (candidate->function_decl_node().has_template_body_position()) {
				repeat_definition = candidate;
			} else {
				repeat_declaration = candidate;
			}
		}
		const TemplateFunctionDeclarationNode* widen_declaration = nullptr;
		const TemplateFunctionDeclarationNode* widen_definition = nullptr;
		for (const TemplateFunctionDeclarationNode* candidate : widens) {
			if (candidate->function_decl_node().has_template_body_position()) {
				widen_definition = candidate;
			} else {
				widen_declaration = candidate;
			}
		}
		REQUIRE(repeat_declaration != nullptr);
		REQUIRE(repeat_definition != nullptr);
		REQUIRE(widen_declaration != nullptr);
		REQUIRE(widen_definition != nullptr);
		REQUIRE(repeat_declaration->has_template_decl_id());
		REQUIRE(repeat_definition->has_template_decl_id());
		REQUIRE(widen_declaration->has_template_decl_id());
		REQUIRE(widen_definition->has_template_decl_id());
		CHECK(repeat_declaration->template_decl_id() == repeat_definition->template_decl_id());
		CHECK(widen_declaration->template_decl_id() == widen_definition->template_decl_id());
		CHECK(repeat_definition->template_decl_id() != widen_definition->template_decl_id());
	}

	TEST_CASE("Out-of-line member function template definitions adopt their declaration identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Outer> struct OutOfLineOwner {\n"
			"  template<typename Value> Value convert(Value value);\n"
			"  template<typename Left, typename Right> Right combine(Left left, Right right);\n"
			"  template<typename Value> Value convert(Value value, int offset);\n"
			"  template<typename Value> Value address(Value value);\n"
			"  template<typename Value> Value* address(Value* value);\n"
			"};\n"
			"template<typename Outer> template<typename Value> Value OutOfLineOwner<Outer>::convert(Value value) { return value; }\n"
			"template<typename Outer> template<typename Left, typename Right> Right OutOfLineOwner<Outer>::combine(Left left, Right right) { return right; }\n"
			"template<typename Outer> template<typename Value> Value OutOfLineOwner<Outer>::convert(Value value, int offset) { return value; }\n"
			"template<typename Outer> template<typename Value> Value OutOfLineOwner<Outer>::address(Value value) { return value; }\n"
			"template<typename Outer> template<typename Value> Value* OutOfLineOwner<Outer>::address(Value* value) { return value; }\n"
			"template<typename OtherOuter> struct SecondOutOfLineOwner {\n"
			"  template<typename Value> Value convert(Value value);\n"
			"};\n"
			"template<typename OtherOuter> template<typename Value> Value SecondOutOfLineOwner<OtherOuter>::convert(Value value) { return value; }\n"
			"template<typename PartialOuter> struct PartialOutOfLineOwner {\n"
			"  template<typename Value> Value convert(Value value);\n"
			"};\n"
			"template<typename PartialOuter> struct PartialOutOfLineOwner<PartialOuter*> {\n"
			"  template<typename Value> Value convert(Value value);\n"
			"};\n"
			"template<typename PartialOuter> template<typename Value> Value PartialOutOfLineOwner<PartialOuter*>::convert(Value value) { return value; }\n"
			"template<typename Outer> struct PlainOutOfLineOwner {\n"
			"  int paired(Outer value);\n"
			"  static int storage;\n"
			"};\n"
			"template<typename Outer> int PlainOutOfLineOwner<Outer>::paired(Outer value) { return static_cast<int>(value); }\n"
			"template<typename Outer> int PlainOutOfLineOwner<Outer>::storage = 7;\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("out_of_line_member_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("OutOfLineOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(owner.has_template_decl_id());

		const TemplateFunctionDeclarationNode* convert_single_declaration = nullptr;
		const TemplateFunctionDeclarationNode* combine_declaration = nullptr;
		const TemplateFunctionDeclarationNode* convert_offset_declaration = nullptr;
		const TemplateFunctionDeclarationNode* address_value_declaration = nullptr;
		const TemplateFunctionDeclarationNode* address_pointer_declaration = nullptr;
		for (const StructMemberFunctionDecl& member : owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const std::string_view name =
				StringTable::getStringView(candidate.function_decl_node().decl_node().identifier_token().handle());
			const size_t parameter_count = candidate.function_decl_node().parameter_nodes().size();
			if (name == "convert"sv && parameter_count == 1u) {
				convert_single_declaration = &candidate;
			} else if (name == "convert"sv && parameter_count == 2u) {
				convert_offset_declaration = &candidate;
			} else if (name == "combine"sv) {
				combine_declaration = &candidate;
			} else if (name == "address"sv) {
				const TypeSpecifierNode& parameter_type =
					candidate.function_decl_node().parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
				if (parameter_type.runtime_pointer_depth() > 0u) {
					address_pointer_declaration = &candidate;
				} else {
					address_value_declaration = &candidate;
				}
			}
		}
		REQUIRE(convert_single_declaration != nullptr);
		REQUIRE(convert_offset_declaration != nullptr);
		REQUIRE(combine_declaration != nullptr);
		REQUIRE(address_value_declaration != nullptr);
		REQUIRE(address_pointer_declaration != nullptr);
		REQUIRE(convert_single_declaration->has_template_decl_id());
		REQUIRE(convert_offset_declaration->has_template_decl_id());
		REQUIRE(combine_declaration->has_template_decl_id());
		REQUIRE(address_value_declaration->has_template_decl_id());
		REQUIRE(address_pointer_declaration->has_template_decl_id());
		CHECK(address_value_declaration->template_decl_id() != address_pointer_declaration->template_decl_id());

		const std::vector<OutOfLineMemberFunction> definitions =
			gTemplateRegistry.getOutOfLineMemberFunctions("OutOfLineOwner");
		REQUIRE(definitions.size() == 5u);
		const OutOfLineMemberFunction* convert_single_definition = nullptr;
		const OutOfLineMemberFunction* combine_definition = nullptr;
		const OutOfLineMemberFunction* convert_offset_definition = nullptr;
		const OutOfLineMemberFunction* address_value_definition = nullptr;
		const OutOfLineMemberFunction* address_pointer_definition = nullptr;
		for (const OutOfLineMemberFunction& definition : definitions) {
			REQUIRE(definition.function_node.is<FunctionDeclarationNode>());
			const FunctionDeclarationNode& function =
				definition.function_node.as<FunctionDeclarationNode>();
			const std::string_view name = function.decl_node().identifier_token().value();
			const size_t parameter_count = function.parameter_nodes().size();
			if (name == "convert" && parameter_count == 1u) {
				convert_single_definition = &definition;
			} else if (name == "convert" && parameter_count == 2u) {
				convert_offset_definition = &definition;
			} else if (name == "combine") {
				combine_definition = &definition;
			} else if (name == "address") {
				const TypeSpecifierNode& parameter_type =
					function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
				if (parameter_type.runtime_pointer_depth() > 0u) {
					address_pointer_definition = &definition;
				} else {
					address_value_definition = &definition;
				}
			}
		}
		REQUIRE(convert_single_definition != nullptr);
		REQUIRE(convert_offset_definition != nullptr);
		REQUIRE(combine_definition != nullptr);
		REQUIRE(address_value_definition != nullptr);
		REQUIRE(address_pointer_definition != nullptr);

		// The out-of-line definition reuses the in-class declaration's identity,
		// and distinct overloads stay distinct.
		REQUIRE(static_cast<bool>(convert_single_definition->template_decl_id));
		REQUIRE(static_cast<bool>(convert_offset_definition->template_decl_id));
		REQUIRE(static_cast<bool>(combine_definition->template_decl_id));
		REQUIRE(static_cast<bool>(address_value_definition->template_decl_id));
		REQUIRE(static_cast<bool>(address_pointer_definition->template_decl_id));
		CHECK(convert_single_definition->template_decl_id == convert_single_declaration->template_decl_id());
		CHECK(convert_offset_definition->template_decl_id == convert_offset_declaration->template_decl_id());
		CHECK(combine_definition->template_decl_id == combine_declaration->template_decl_id());
		CHECK(address_value_definition->template_decl_id == address_value_declaration->template_decl_id());
		CHECK(address_pointer_definition->template_decl_id == address_pointer_declaration->template_decl_id());
		CHECK(convert_single_definition->template_decl_id != convert_offset_definition->template_decl_id);
		CHECK(convert_single_definition->template_decl_id != combine_definition->template_decl_id);
		// Same name and arity but different parameter types stay distinct.
		CHECK(address_value_definition->template_decl_id != address_pointer_definition->template_decl_id);
		CHECK(combine_definition->template_decl_id != owner.template_decl_id());

		// The definition's own type-parameter references carry the same
		// declaration-relative positions as the in-class declaration.
		const FunctionDeclarationNode& convert_function =
			convert_single_definition->function_node.as<FunctionDeclarationNode>();
		REQUIRE(convert_function.parameter_nodes().size() == 1u);
		const TypeSpecifierNode& value_parameter =
			convert_function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_parameter.has_template_parameter_decl());
		CHECK(value_parameter.template_decl_id() == convert_single_declaration->template_decl_id());
		CHECK(value_parameter.template_parameter_index() == 0u);

		const FunctionDeclarationNode& combine_function =
			combine_definition->function_node.as<FunctionDeclarationNode>();
		REQUIRE(combine_function.parameter_nodes().size() == 2u);
		const TypeSpecifierNode& left_parameter =
			combine_function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		const TypeSpecifierNode& right_parameter =
			combine_function.parameter_nodes()[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(left_parameter.has_template_parameter_decl());
		REQUIRE(right_parameter.has_template_parameter_decl());
		CHECK(left_parameter.template_decl_id() == combine_declaration->template_decl_id());
		CHECK(left_parameter.template_parameter_index() == 0u);
		CHECK(right_parameter.template_decl_id() == combine_declaration->template_decl_id());
		CHECK(right_parameter.template_parameter_index() == 1u);

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport value_import = importCanonicalType(table, value_parameter);
		REQUIRE(value_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(value_import.type == table.templateParameter(convert_single_declaration->template_decl_id(), 0u));
		const CanonicalTypeImport right_import = importCanonicalType(table, right_parameter);
		REQUIRE(right_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(right_import.type == table.templateParameter(combine_declaration->template_decl_id(), 1u));

		// A return type that uses the definition's own parameter carries the same
		// identity: `Value* address(Value*)` stamps both sides with position 0.
		const FunctionDeclarationNode& address_pointer_function =
			address_pointer_definition->function_node.as<FunctionDeclarationNode>();
		const TypeSpecifierNode& pointer_return_type =
			address_pointer_function.decl_node().type_specifier_node();
		REQUIRE(pointer_return_type.has_template_parameter_decl());
		CHECK(pointer_return_type.template_decl_id() == address_pointer_declaration->template_decl_id());
		CHECK(pointer_return_type.template_parameter_index() == 0u);
		REQUIRE(address_pointer_function.parameter_nodes().size() == 1u);
		const TypeSpecifierNode& pointer_parameter =
			address_pointer_function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		REQUIRE(pointer_parameter.has_template_parameter_decl());
		CHECK(pointer_parameter.template_decl_id() == address_pointer_declaration->template_decl_id());
		CHECK(pointer_parameter.template_parameter_index() == 0u);

		// Non-template member functions and static data members keep their
		// existing out-of-line registration without a function-template identity.
		const std::vector<OutOfLineMemberFunction> plain_definitions =
			gTemplateRegistry.getOutOfLineMemberFunctions("PlainOutOfLineOwner");
		REQUIRE(plain_definitions.size() == 1u);
		CHECK_FALSE(static_cast<bool>(plain_definitions[0].template_decl_id));
		CHECK(gTemplateRegistry.getOutOfLineMemberVariables("PlainOutOfLineOwner").size() == 1u);

		// The same spelling and signature under a different owner is a different
		// template, so its out-of-line definition cannot adopt the first one's id.
		const std::vector<OutOfLineMemberFunction> second_definitions =
			gTemplateRegistry.getOutOfLineMemberFunctions("SecondOutOfLineOwner");
		REQUIRE(second_definitions.size() == 1u);
		REQUIRE(static_cast<bool>(second_definitions[0].template_decl_id));
		CHECK(second_definitions[0].template_decl_id != convert_single_definition->template_decl_id);
		CHECK(second_definitions[0].template_decl_id != convert_single_declaration->template_decl_id());

		// A partial specialization class head names the same primary template
		// family but redeclares a different owner's member. It must not adopt the
		// primary declaration's identity.
		const std::vector<OutOfLineMemberFunction> partial_definitions =
			gTemplateRegistry.getOutOfLineMemberFunctions("PartialOutOfLineOwner");
		REQUIRE(partial_definitions.size() == 1u);
		CHECK_FALSE(static_cast<bool>(partial_definitions[0].template_decl_id));
	}

	TEST_CASE("Out-of-line member templates of member class templates adopt their declaration identities") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class T> struct ThreeHeadOwner {\n"
			"  template<class U> struct Box {\n"
			"    template<class V> V convert(V value);\n"
			"    template<class V, class W> V convert(V value);\n"
			"    template<class V> V select(T, V value);\n"
			"    template<class V> V select(U, V value);\n"
			"  };\n"
			"  template<class U> struct Box<U*> {\n"
			"    template<class V> V convert(V value);\n"
			"  };\n"
			"};\n"
			"template<class T> template<class U> template<class V, class W>\n"
			"V ThreeHeadOwner<T>::Box<U>::convert(V value) { return value; }\n"
			"template<class T> template<class U> template<class R>\n"
			"R ThreeHeadOwner<T>::Box<U>::convert(R value) { return value; }\n"
			"template<class T> template<class U> template<class V>\n"
			"V ThreeHeadOwner<T>::Box<U*>::convert(V value) { return value; }\n"
			"namespace second_owner {\n"
			"  template<class T> struct ThreeHeadOwner {\n"
			"    template<class U> struct Box { template<class V> V convert(V value); };\n"
			"  };\n"
			"template<class T> template<class U> template<class V>\n"
			"V ThreeHeadOwner<T>::Box<U>::convert(V value) { return value; }\n"
			"}\n"
			"template<class U> template<class T> template<class V>\n"
			"V ThreeHeadOwner<U>::Box<T>::select(U, V value) { return value; }\n"
			"template<class U> template<class T> template<class V>\n"
			"V ThreeHeadOwner<U>::Box<T>::select(T, V value) { return value; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("three_head_member_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto definitions = gTemplateRegistry.getOutOfLineMemberFunctions("ThreeHeadOwner::Box");
		REQUIRE(definitions.size() == 6u);
		const StructDeclarationNode* owner = definitions[0].pattern_owner_struct_node;
		REQUIRE(owner != nullptr);
		REQUIRE(definitions[1].pattern_owner_struct_node == owner);
		REQUIRE(owner->member_functions().size() == 4u);
		const auto& unary = owner->member_functions()[0].function_declaration.as<TemplateFunctionDeclarationNode>();
		const auto& binary = owner->member_functions()[1].function_declaration.as<TemplateFunctionDeclarationNode>();
		REQUIRE(unary.has_template_decl_id());
		REQUIRE(binary.has_template_decl_id());
		CHECK(unary.template_decl_id() != binary.template_decl_id());
		CHECK(definitions[0].template_decl_id == binary.template_decl_id());
		CHECK(definitions[1].template_decl_id == unary.template_decl_id());
		CHECK_FALSE(static_cast<bool>(definitions[2].template_decl_id));
		CHECK(definitions[0].template_params.size() == 2u);
		CHECK(definitions[0].inner_template_params.size() == 2u);
		const auto& definition = definitions[1].function_node.as<FunctionDeclarationNode>();
		const auto& type = definition.decl_node().type_specifier_node();
		REQUIRE(type.has_template_parameter_decl());
		CHECK(type.template_decl_id() == unary.template_decl_id());
		CHECK(type.template_parameter_index() == 0u);

		const auto second_owner_definitions = gTemplateRegistry.getOutOfLineMemberFunctions("second_owner::ThreeHeadOwner::Box");
		REQUIRE(second_owner_definitions.size() == 1u);
		REQUIRE(second_owner_definitions[0].pattern_owner_struct_node != nullptr);
		CHECK(second_owner_definitions[0].pattern_owner_struct_node != owner);
		REQUIRE(static_cast<bool>(second_owner_definitions[0].template_decl_id));
		CHECK(second_owner_definitions[0].template_decl_id != unary.template_decl_id());
		CHECK(definitions[3].template_decl_id == second_owner_definitions[0].template_decl_id);

		const auto& selects_outer = owner->member_functions()[2].function_declaration.as<TemplateFunctionDeclarationNode>();
		const auto& selects_inner = owner->member_functions()[3].function_declaration.as<TemplateFunctionDeclarationNode>();
		REQUIRE(selects_outer.has_template_decl_id());
		REQUIRE(selects_inner.has_template_decl_id());
		CHECK(selects_outer.template_decl_id() != selects_inner.template_decl_id());
		CHECK(definitions[4].template_decl_id == selects_outer.template_decl_id());
		CHECK(definitions[5].template_decl_id == selects_inner.template_decl_id());
	}

	TEST_CASE("Constrained out-of-line overload bodies attach to their declarations") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class T> concept Small = sizeof(T) <= 4;\n"
			"template<class T> concept Large = sizeof(T) > 4;\n"
			"template<class Tag> struct ConstrainedReplayOwner {\n"
			"  template<class T> int pick(T value) requires Small<T>;\n"
			"  template<class T> int pick(T value) requires Large<T>;\n"
			"};\n"
			"template<class Tag> template<class V>\n"
			"int ConstrainedReplayOwner<Tag>::pick(V value) requires Large<V> { return static_cast<int>(value) + 40; }\n"
			"template<class Tag> template<class V>\n"
			"int ConstrainedReplayOwner<Tag>::pick(V value) requires Small<V> { return static_cast<int>(value) + 10; }\n"
			"int main() { ConstrainedReplayOwner<char> owner; return owner.pick(static_cast<short>(2)); }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("out_of_line_constrained_attachment_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto definitions = gTemplateRegistry.getOutOfLineMemberFunctions("ConstrainedReplayOwner");
		REQUIRE(definitions.size() == 2u);
		REQUIRE(static_cast<bool>(definitions[0].template_decl_id));
		REQUIRE(static_cast<bool>(definitions[1].template_decl_id));
		CHECK(definitions[0].template_decl_id != definitions[1].template_decl_id);

		const StructTypeInfo* instantiated = nullptr;
		for (const auto& [name, type_info] : getTypesByNameMap()) {
			(void)name;
			if (type_info != nullptr && type_info->isTemplateInstantiation() && type_info->baseTemplateName().view() == "ConstrainedReplayOwner"sv) {
				instantiated = type_info->getStructInfo();
				if (instantiated != nullptr) {
					break;
				}
			}
		}
		REQUIRE(instantiated != nullptr);
		size_t matched = 0;
		for (const auto& member : instantiated->member_functions) {
			const auto* function_template = member.function_decl.get_if<TemplateFunctionDeclarationNode>();
			if (function_template == nullptr || function_template->function_decl_node().decl_node().identifier_token().value() != "pick"sv) {
				continue;
			}
			const auto definition = std::ranges::find(definitions, function_template->template_decl_id(), &OutOfLineMemberFunction::template_decl_id);
			REQUIRE(definition != definitions.end());
			REQUIRE(function_template->function_decl_node().has_template_body_position());
			CHECK(function_template->function_decl_node().template_body_position() == definition->body_start);
			++matched;
		}
		CHECK(matched == 2u);
	}

	TEST_CASE("Pack-expanded class heads adopt out-of-line declaration identities") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class... Ts> struct PackHeadOwner {\n"
			"  template<class V> V convert(V value);\n"
			"  template<class V, class W> V convert(V value);\n"
			"};\n"
			"template<class... Ts> template<class V> V PackHeadOwner<Ts...>::convert(V value) { return value; }\n"
			"template<class... Ts> template<class V, class W> V PackHeadOwner<Ts...>::convert(V value) { return value; }\n"
			"template<class... Ts> struct NestedPackOwner {\n"
			"  template<class U> struct Box {\n"
			"    template<class V> V convert(V value);\n"
			"  };\n"
			"};\n"
			"template<class... Ts> template<class U> template<class V>\n"
			"V NestedPackOwner<Ts...>::Box<U>::convert(V value) { return value; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("pack_head_out_of_line_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto two_head_definitions = gTemplateRegistry.getOutOfLineMemberFunctions("PackHeadOwner");
		REQUIRE(two_head_definitions.size() == 2u);
		const auto owner_pattern = gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("PackHeadOwner"sv));
		REQUIRE(owner_pattern.has_value());
		REQUIRE(owner_pattern->is<TemplateClassDeclarationNode>());
		const StructDeclarationNode& owner = owner_pattern->as<TemplateClassDeclarationNode>().class_decl_node();
		REQUIRE(owner.member_functions().size() == 2u);
		for (size_t index = 0; index < two_head_definitions.size(); ++index) {
			REQUIRE(static_cast<bool>(two_head_definitions[index].template_decl_id));
			CHECK(two_head_definitions[index].template_decl_id ==
				owner.member_functions()[index].function_declaration.as<TemplateFunctionDeclarationNode>().template_decl_id());
		}
		CHECK(two_head_definitions[0].template_decl_id != two_head_definitions[1].template_decl_id);

		const auto three_head_definitions = gTemplateRegistry.getOutOfLineMemberFunctions("NestedPackOwner::Box");
		REQUIRE(three_head_definitions.size() == 1u);
		REQUIRE(static_cast<bool>(three_head_definitions[0].template_decl_id));
		REQUIRE(three_head_definitions[0].pattern_owner_struct_node != nullptr);
		CHECK_FALSE(three_head_definitions[0].pattern_owner_struct_node->member_functions().empty());
	}

	TEST_CASE("Non-primary class heads do not adopt out-of-line declaration identities") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct HasType { using type = int; };\n"
			"template<class T> struct RefHeadOwner { template<class V> V pick(V value); };\n"
			"template<class T> struct ConstHeadOwner { template<class V> V pick(V value); };\n"
			"template<class T> struct QualifiedHeadOwner { template<class V> V pick(V value); };\n"
			"template<class T> template<class V> V RefHeadOwner<T&>::pick(V value) { return value; }\n"
			"template<class T> template<class V> V ConstHeadOwner<const T>::pick(V value) { return value; }\n"
			"template<class T> template<class V> V QualifiedHeadOwner<typename T::type>::pick(V value) { return value; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("non_primary_head_out_of_line_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		for (const std::string_view owner_name : {"RefHeadOwner"sv, "ConstHeadOwner"sv, "QualifiedHeadOwner"sv}) {
			const auto definitions = gTemplateRegistry.getOutOfLineMemberFunctions(owner_name);
			REQUIRE(definitions.size() == 1u);
			CHECK_FALSE(static_cast<bool>(definitions[0].template_decl_id));
		}
	}

	TEST_CASE("Plain-class out-of-line member templates adopt declaration identities") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class T> concept Small = sizeof(T) <= 4;\n"
			"template<class T> concept Large = sizeof(T) > 4;\n"
			"struct PlainReplayOwner {\n"
			"  template<class T> int pick(T value) requires Small<T>;\n"
			"  template<class T> int pick(T value) requires Large<T>;\n"
			"  template<class T> T* address(T* value);\n"
			"};\n"
			"template<class V> int PlainReplayOwner::pick(V value) requires Large<V> { return static_cast<int>(value) + 40; }\n"
			"template<class V> int PlainReplayOwner::pick(V value) requires Small<V> { return static_cast<int>(value) + 10; }\n"
			"template<class V> V* PlainReplayOwner::address(V* value) { return value; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("plain_class_out_of_line_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto definitions = gTemplateRegistry.getOutOfLineMemberFunctions("PlainReplayOwner");
		REQUIRE(definitions.size() == 3u);
		for (const auto& definition : definitions) {
			REQUIRE(static_cast<bool>(definition.template_decl_id));
		}
		CHECK(definitions[0].template_decl_id != definitions[1].template_decl_id);
		CHECK(definitions[2].template_decl_id != definitions[0].template_decl_id);

		const TypeInfo* owner_type = findTypeByName(StringTable::getOrInternStringHandle("PlainReplayOwner"sv));
		REQUIRE(owner_type != nullptr);
		REQUIRE(owner_type->getStructInfo() != nullptr);
		REQUIRE(owner_type->getStructInfo()->declaration_node != nullptr);
		const StructDeclarationNode& owner = *owner_type->getStructInfo()->declaration_node;
		size_t matched = 0;
		for (const StructMemberFunctionDecl& member : owner.member_functions()) {
			const auto* function_template = member.function_declaration.get_if<TemplateFunctionDeclarationNode>();
			if (function_template == nullptr) {
				continue;
			}
			const auto definition = std::ranges::find(definitions, function_template->template_decl_id(), &OutOfLineMemberFunction::template_decl_id);
			REQUIRE(definition != definitions.end());
			REQUIRE(function_template->function_decl_node().has_template_body_position());
			CHECK(function_template->function_decl_node().template_body_position() == definition->body_start);
			++matched;
		}
		CHECK(matched == 3u);
	}

	TEST_CASE("Out-of-line member function templates compare trailing requires clauses") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T> concept TrailingMergeConcept = sizeof(T) > 0;\n"
			"template<typename T> concept OtherTrailingConcept = sizeof(T) > 0;\n"
			"template<typename Outer> struct TrailingRequiresOwner {\n"
			"  template<typename T> requires TrailingMergeConcept<T> T convert(T value);\n"
			"  template<typename T> requires TrailingMergeConcept<T> T mismatch(T value);\n"
			"  template<typename T> T unconstrained(T value);\n"
			"  template<TrailingMergeConcept T> T head_constrained(T value);\n"
			"};\n"
			"template<typename Outer> template<typename T> requires TrailingMergeConcept<T> T TrailingRequiresOwner<Outer>::convert(T value) { return value; }\n"
			"template<typename Outer> template<typename T> requires OtherTrailingConcept<T> T TrailingRequiresOwner<Outer>::mismatch(T value) { return value; }\n"
			"template<typename Outer> template<typename T> requires TrailingMergeConcept<T> T TrailingRequiresOwner<Outer>::unconstrained(T value) { return value; }\n"
			"template<typename Outer> template<TrailingMergeConcept T> T TrailingRequiresOwner<Outer>::head_constrained(T value) { return value; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("out_of_line_trailing_requires_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt = gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("TrailingRequiresOwner"));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>();

		std::map<std::string_view, const TemplateFunctionDeclarationNode*> declarations;
		for (const StructMemberFunctionDecl& member : owner.class_decl_node().member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate = member.function_declaration.as<TemplateFunctionDeclarationNode>();
			declarations[candidate.function_decl_node().decl_node().identifier_token().value()] = &candidate;
		}
		REQUIRE(declarations.size() == 4u);
		for (const auto& entry : declarations) {
			REQUIRE(entry.second->has_template_decl_id());
		}

		const std::vector<OutOfLineMemberFunction> definitions =
			gTemplateRegistry.getOutOfLineMemberFunctions("TrailingRequiresOwner");
		REQUIRE(definitions.size() == 4u);
		std::map<std::string_view, const OutOfLineMemberFunction*> out_of_line;
		for (const OutOfLineMemberFunction& definition : definitions) {
			REQUIRE(definition.function_node.is<FunctionDeclarationNode>());
			out_of_line[definition.function_node.as<FunctionDeclarationNode>().decl_node().identifier_token().value()] = &definition;
		}
		REQUIRE(out_of_line.size() == 4u);

		const OutOfLineMemberFunction* convert = out_of_line["convert"sv];
		const OutOfLineMemberFunction* mismatch = out_of_line["mismatch"sv];
		const OutOfLineMemberFunction* unconstrained = out_of_line["unconstrained"sv];
		const OutOfLineMemberFunction* head_constrained = out_of_line["head_constrained"sv];
		REQUIRE(convert != nullptr);
		REQUIRE(mismatch != nullptr);
		REQUIRE(unconstrained != nullptr);
		REQUIRE(head_constrained != nullptr);

		// An equivalent trailing requires-clause merges with the declaration.
		REQUIRE(static_cast<bool>(convert->template_decl_id));
		CHECK(convert->template_decl_id == declarations["convert"sv]->template_decl_id());
		// A different concept, or a constraint added only on the definition,
		// cannot prove equivalence and stays distinct.
		CHECK_FALSE(static_cast<bool>(mismatch->template_decl_id));
		CHECK_FALSE(static_cast<bool>(unconstrained->template_decl_id));
		// Concept constraints on the template parameters themselves still merge.
		REQUIRE(static_cast<bool>(head_constrained->template_decl_id));
		CHECK(head_constrained->template_decl_id == declarations["head_constrained"sv]->template_decl_id());
	}

	TEST_CASE("Merged requires clauses identify out-of-line member template declarations") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class T> concept PositiveSize = sizeof(T) > 0;\n"
			"template<class T> concept SmallType = sizeof(T) <= 4;\n"
			"template<class T> concept WideType = sizeof(T) > 4;\n"
			"template<class Tag> struct MergedPicker {\n"
			"  template<class T> requires PositiveSize<T> int pick(T) requires SmallType<T>;\n"
			"  template<class T> requires PositiveSize<T> int pick(T) requires WideType<T>;\n"
			"};\n"
			"template<class Tag> template<class V> requires PositiveSize<V>\n"
			"int MergedPicker<Tag>::pick(V value) requires WideType<V> { return 1; }\n"
			"template<class Tag> template<class V> requires PositiveSize<V>\n"
			"int MergedPicker<Tag>::pick(V value) requires SmallType<V> { return 2; }\n"
			"template<class U> concept BoxAllowed = sizeof(U) <= 8;\n"
			"template<class T> struct ClassHeadOwner {\n"
			"  template<class U> requires BoxAllowed<U> struct Box {\n"
			"    template<class V> V convert(V);\n"
			"  };\n"
			"};\n"
			"template<class T> template<class U> requires BoxAllowed<U> template<class V>\n"
			"V ClassHeadOwner<T>::Box<U>::convert(V value) { return value; }\n"
			"template<class V> concept FunctionHeadOk = sizeof(V) > 0;\n"
			"template<class V> concept FunctionTailOk = sizeof(V) <= 8;\n"
			"template<class T> struct FunctionRequiresOwner {\n"
			"  template<class U> struct Box {\n"
			"    template<class V> requires FunctionHeadOk<V> V convert(V) requires FunctionTailOk<V>;\n"
			"  };\n"
			"};\n"
			"template<class T> template<class U> template<class V> requires FunctionHeadOk<V>\n"
			"V FunctionRequiresOwner<T>::Box<U>::convert(V value) requires FunctionTailOk<V> { return value; }\n"
			"template<class T> struct OperatorOwner {\n"
			"  template<class U> struct Box { template<class V> V operator()(V); };\n"
			"};\n"
			"template<class T> template<class U> template<class V>\n"
			"V OperatorOwner<T>::Box<U>::operator()(V value) { return value; }\n"
			"template<class T> concept HasFirst = requires(T value) { value.first(); };\n"
			"template<class T> concept HasSecond = requires(T value) { value.second(); };\n"
			"template<class Tag> struct RequiresExpressionOwner {\n"
			"  template<class V> requires HasFirst<V> int dispatch(V);\n"
			"  template<class V> requires HasSecond<V> int dispatch(V);\n"
			"};\n"
			"template<class Tag> template<class V> requires HasFirst<V>\n"
			"int RequiresExpressionOwner<Tag>::dispatch(V value) { return 1; }\n"
			"template<class Tag> template<class V> requires HasSecond<V>\n"
			"int RequiresExpressionOwner<Tag>::dispatch(V value) { return 2; }\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("merged_requires_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto owner_opt = gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("MergedPicker"sv));
		REQUIRE(owner_opt.has_value());
		REQUIRE(owner_opt->is<TemplateClassDeclarationNode>());
		const StructDeclarationNode& owner = owner_opt->as<TemplateClassDeclarationNode>().class_decl_node();
		REQUIRE(owner.member_functions().size() == 2u);
		const auto& small = owner.member_functions()[0].function_declaration.as<TemplateFunctionDeclarationNode>();
		const auto& wide = owner.member_functions()[1].function_declaration.as<TemplateFunctionDeclarationNode>();
		CHECK(small.has_merged_requires_clauses());
		CHECK(wide.has_merged_requires_clauses());
		const auto merged_definitions = gTemplateRegistry.getOutOfLineMemberFunctions("MergedPicker");
		REQUIRE(merged_definitions.size() == 2u);
		for (const OutOfLineMemberFunction& definition : merged_definitions) {
			REQUIRE(static_cast<bool>(definition.template_decl_id));
			CHECK(hasOutOfLineMemberFunctionFlag(definition.flags, OutOfLineMemberFunctionFlags::HasMergedRequiresClauses));
			const bool matches_small = definition.template_decl_id == small.template_decl_id();
			const bool matches_wide = definition.template_decl_id == wide.template_decl_id();
			const bool matches_a_declaration = matches_small || matches_wide;
			CHECK(matches_a_declaration);
		}
		CHECK(merged_definitions[0].template_decl_id != merged_definitions[1].template_decl_id);

		for (const std::string_view owner_name : {"ClassHeadOwner::Box"sv, "FunctionRequiresOwner::Box"sv, "OperatorOwner::Box"sv}) {
			const auto definitions = gTemplateRegistry.getOutOfLineMemberFunctions(owner_name);
			REQUIRE(definitions.size() == 1u);
			REQUIRE(static_cast<bool>(definitions[0].template_decl_id));
			REQUIRE(definitions[0].pattern_owner_struct_node != nullptr);
			const auto& declaration = definitions[0].pattern_owner_struct_node->member_functions()[0].function_declaration.as<TemplateFunctionDeclarationNode>();
			CHECK(definitions[0].template_decl_id == declaration.template_decl_id());
		}

		const auto requires_definitions = gTemplateRegistry.getOutOfLineMemberFunctions("RequiresExpressionOwner");
		REQUIRE(requires_definitions.size() == 2u);
		CHECK(static_cast<bool>(requires_definitions[0].template_decl_id));
		CHECK(static_cast<bool>(requires_definitions[1].template_decl_id));
		CHECK(requires_definitions[0].template_decl_id != requires_definitions[1].template_decl_id);
	}

	TEST_CASE("Free function template overloads publish distinct TemplateDeclIds") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T> T identity_fn(T value);\n"
			"template<typename T> T identity_fn(T value) { return value; }\n"
			"template<typename T> void overloaded_fn(T);\n"
			"template<typename T> void overloaded_fn(T*);\n"
			"template<typename T> struct IdentityClass { T value; };\n";
		CompileContext test_context;
		test_context.setInputFile("function_template_decl_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle identity_name =
			StringTable::getOrInternStringHandle("identity_fn");
		const auto identity_opt = gTemplateRegistry.lookupTemplate(identity_name);
		REQUIRE(identity_opt.has_value());
		REQUIRE(identity_opt->is<TemplateFunctionDeclarationNode>());
		const TemplateFunctionDeclarationNode& identity =
			identity_opt->as<TemplateFunctionDeclarationNode>();
		REQUIRE(identity.has_template_decl_id());

		const StringHandle class_name =
			StringTable::getOrInternStringHandle("IdentityClass");
		const auto class_opt = gTemplateRegistry.lookupTemplate(class_name);
		REQUIRE(class_opt.has_value());
		REQUIRE(class_opt->is<TemplateClassDeclarationNode>());
		REQUIRE(class_opt->as<TemplateClassDeclarationNode>().has_template_decl_id());
		CHECK(class_opt->as<TemplateClassDeclarationNode>().template_decl_id() !=
			  identity.template_decl_id());

		const StringHandle overloaded_name =
			StringTable::getOrInternStringHandle("overloaded_fn");
		const std::vector<ASTNode>* overloaded =
			gTemplateRegistry.lookupAllTemplates(overloaded_name);
		REQUIRE(overloaded != nullptr);
		std::optional<TemplateDeclId> first_overload_id;
		std::optional<TemplateDeclId> second_overload_id;
		size_t function_count = 0;
		for (const ASTNode& entry : *overloaded) {
			if (!entry.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			++function_count;
			const TemplateFunctionDeclarationNode& overload =
				entry.as<TemplateFunctionDeclarationNode>();
			REQUIRE(overload.has_template_decl_id());
			if (!first_overload_id.has_value()) {
				first_overload_id = overload.template_decl_id();
			} else {
				second_overload_id = overload.template_decl_id();
			}
		}
		REQUIRE(function_count == 2u);
		REQUIRE(first_overload_id.has_value());
		REQUIRE(second_overload_id.has_value());
		CHECK(*first_overload_id != *second_overload_id);
		CHECK(*first_overload_id != identity.template_decl_id());
		CHECK(*second_overload_id != identity.template_decl_id());
	}

	TEST_CASE("Free function template stamps its declared type parameters") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T, typename U> U pick_pair(T left, U right);\n"
			"template<typename T> T* take_ptr(T* value) { return value; }\n";
		CompileContext test_context;
		test_context.setInputFile("function_template_param_stamp_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle pair_name =
			StringTable::getOrInternStringHandle("pick_pair");
		const auto pair_opt = gTemplateRegistry.lookupTemplate(pair_name);
		REQUIRE(pair_opt.has_value());
		REQUIRE(pair_opt->is<TemplateFunctionDeclarationNode>());
		const TemplateFunctionDeclarationNode& pair_template =
			pair_opt->as<TemplateFunctionDeclarationNode>();
		REQUIRE(pair_template.has_template_decl_id());
		const TemplateDeclId pair_decl_id = pair_template.template_decl_id();

		const FunctionDeclarationNode& pair_function =
			pair_template.function_decl_node();
		const TypeSpecifierNode& pair_return =
			pair_function.decl_node().type_specifier_node();
		REQUIRE(pair_return.has_template_parameter_identity());
		REQUIRE(pair_return.has_template_parameter_decl());
		CHECK(pair_return.template_decl_id() == pair_decl_id);
		CHECK(pair_return.template_parameter_index() == 1u);
		REQUIRE(pair_function.parameter_nodes().size() == 2u);
		const TypeSpecifierNode& left_param =
			pair_function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		REQUIRE(left_param.has_template_parameter_decl());
		CHECK(left_param.template_decl_id() == pair_decl_id);
		CHECK(left_param.template_parameter_index() == 0u);
		const TypeSpecifierNode& right_param =
			pair_function.parameter_nodes()[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(right_param.has_template_parameter_decl());
		CHECK(right_param.template_decl_id() == pair_decl_id);
		CHECK(right_param.template_parameter_index() == 1u);

		const StringHandle ptr_name =
			StringTable::getOrInternStringHandle("take_ptr");
		const auto ptr_opt = gTemplateRegistry.lookupTemplate(ptr_name);
		REQUIRE(ptr_opt.has_value());
		REQUIRE(ptr_opt->is<TemplateFunctionDeclarationNode>());
		const TemplateFunctionDeclarationNode& ptr_template =
			ptr_opt->as<TemplateFunctionDeclarationNode>();
		REQUIRE(ptr_template.has_template_decl_id());
		const TemplateDeclId ptr_decl_id = ptr_template.template_decl_id();
		CHECK(ptr_decl_id != pair_decl_id);

		const FunctionDeclarationNode& ptr_function =
			ptr_template.function_decl_node();
		const TypeSpecifierNode& ptr_return =
			ptr_function.decl_node().type_specifier_node();
		REQUIRE(ptr_return.has_template_parameter_decl());
		CHECK(ptr_return.template_decl_id() == ptr_decl_id);
		CHECK(ptr_return.template_parameter_index() == 0u);
		REQUIRE(ptr_function.parameter_nodes().size() == 1u);
		const TypeSpecifierNode& ptr_param =
			ptr_function.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		REQUIRE(ptr_param.has_template_parameter_decl());
		CHECK(ptr_param.template_decl_id() == ptr_decl_id);
		CHECK(ptr_param.template_parameter_index() == 0u);

		FrontendContext* front_end = FrontendContext::active();
		REQUIRE(front_end != nullptr);
		CanonicalTypeTable& table = front_end->canonicalTypes();
		const CanonicalTypeImport return_import = importCanonicalType(table, pair_return);
		REQUIRE(return_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(return_import.type == table.templateParameter(pair_decl_id, 1u));
		const CanonicalTypeImport left_import = importCanonicalType(table, left_param);
		REQUIRE(left_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(left_import.type == table.templateParameter(pair_decl_id, 0u));
		const CanonicalTypeImport ptr_param_import = importCanonicalType(table, ptr_param);
		REQUIRE(ptr_param_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(ptr_param_import.type == table.pointer(table.templateParameter(ptr_decl_id, 0u)));
	}

	TEST_CASE("Published member function templates stamp their declared type parameters") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct MemberTemplateOwner {\n"
			"  template<typename T, typename U> U select(T left, U value);\n"
			"  template<typename T, typename U> U select(T left, U value) { return value; }\n"
			"  template<typename T> T* address(T* value) { return value; }\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_function_template_decl_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* owner = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (node.is<StructDeclarationNode>() &&
				node.as<StructDeclarationNode>().name() ==
					StringTable::getOrInternStringHandle("MemberTemplateOwner")) {
				owner = &node.as<StructDeclarationNode>();
				break;
			}
		}
		REQUIRE(owner != nullptr);
		REQUIRE(owner->has_entity_id());

		const TemplateFunctionDeclarationNode* declaration = nullptr;
		const TemplateFunctionDeclarationNode* definition = nullptr;
		const TemplateFunctionDeclarationNode* address = nullptr;
		for (const StructMemberFunctionDecl& member : owner->member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const StringHandle name =
				candidate.function_decl_node().decl_node().identifier_token().handle();
			if (StringTable::getStringView(name) == "select"sv) {
				if (candidate.function_decl_node().has_template_body_position()) {
					definition = &candidate;
				} else {
					declaration = &candidate;
				}
			} else if (StringTable::getStringView(name) == "address"sv) {
				address = &candidate;
			}
		}
		REQUIRE(declaration != nullptr);
		REQUIRE(definition != nullptr);
		REQUIRE(address != nullptr);
		REQUIRE(declaration->has_template_decl_id());
		REQUIRE(definition->has_template_decl_id());
		REQUIRE(address->has_template_decl_id());
		CHECK(declaration->template_decl_id() == definition->template_decl_id());
		CHECK(address->template_decl_id() != definition->template_decl_id());

		const FunctionDeclarationNode& selected = definition->function_decl_node();
		const TypeSpecifierNode& return_type = selected.decl_node().type_specifier_node();
		REQUIRE(return_type.has_template_parameter_decl());
		CHECK(return_type.template_decl_id() == definition->template_decl_id());
		CHECK(return_type.template_parameter_index() == 1u);
		REQUIRE(selected.parameter_nodes().size() == 2u);
		const TypeSpecifierNode& first_param =
			selected.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		const TypeSpecifierNode& second_param =
			selected.parameter_nodes()[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(first_param.has_template_parameter_decl());
		REQUIRE(second_param.has_template_parameter_decl());
		CHECK(first_param.template_decl_id() == definition->template_decl_id());
		CHECK(first_param.template_parameter_index() == 0u);
		CHECK(second_param.template_decl_id() == definition->template_decl_id());
		CHECK(second_param.template_parameter_index() == 1u);

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport return_import = importCanonicalType(table, return_type);
		REQUIRE(return_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(return_import.type == table.templateParameter(definition->template_decl_id(), 1u));
		const CanonicalTypeImport first_import = importCanonicalType(table, first_param);
		REQUIRE(first_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(first_import.type == table.templateParameter(definition->template_decl_id(), 0u));
	}

	TEST_CASE("Nested class publishes EntityId at parse time under class-owned OwnerId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct Inner { int other; };\n"
			"struct Outer { struct Inner { int tag; }; Inner value; };\n"
			"struct Second { struct Inner { short flag; }; Inner item; };\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_class_early_entity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* global_inner = nullptr;
		const StructDeclarationNode* outer = nullptr;
		const StructDeclarationNode* second = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (!node.is<StructDeclarationNode>()) {
				continue;
			}
			const StructDeclarationNode& struct_decl = node.as<StructDeclarationNode>();
			const StringHandle name = struct_decl.name();
			if (name == StringTable::getOrInternStringHandle("Inner")) {
				global_inner = &struct_decl;
			} else if (name == StringTable::getOrInternStringHandle("Outer")) {
				outer = &struct_decl;
			} else if (name == StringTable::getOrInternStringHandle("Second")) {
				second = &struct_decl;
			}
		}
		REQUIRE(global_inner != nullptr);
		REQUIRE(outer != nullptr);
		REQUIRE(second != nullptr);
		REQUIRE(global_inner->has_entity_id());

		REQUIRE(outer->nested_classes().size() == 1u);
		REQUIRE(outer->nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& outer_inner =
			outer->nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(second->nested_classes().size() == 1u);
		REQUIRE(second->nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& second_inner =
			second->nested_classes()[0].as<StructDeclarationNode>();

		// Parse-time identity: nested classes publish during their own body
		// parse, and same-spelling nested classes never share the namespace-level
		// entity that the global Inner definition owns.
		REQUIRE(outer_inner.has_entity_id());
		REQUIRE(second_inner.has_entity_id());
		const EntityId outer_inner_entity = outer_inner.entity_id();
		const EntityId second_inner_entity = second_inner.entity_id();
		CHECK(outer_inner_entity != global_inner->entity_id());
		CHECK(second_inner_entity != global_inner->entity_id());
		CHECK(outer_inner_entity != second_inner_entity);

		DeclarationBuilder& builder = context.declarationBuilder();
		const EntityRecord& outer_inner_record = builder.entity(outer_inner_entity);
		const EntityRecord& second_inner_record = builder.entity(second_inner_entity);
		const EntityRecord& global_record = builder.entity(global_inner->entity_id());
		CHECK(isClassOwnedOwnerId(outer_inner_record.owner_id));
		CHECK(isClassOwnedOwnerId(second_inner_record.owner_id));
		CHECK_FALSE(isClassOwnedOwnerId(global_record.owner_id));
		CHECK(outer_inner_record.owner_id ==
			  ownerIdFromClassEntity(outer->entity_id()));
		CHECK(second_inner_record.owner_id ==
			  ownerIdFromClassEntity(second->entity_id()));
		CHECK((outer_inner_record.flags & DeclarationFlags::IsDefinition) != 0u);
		CHECK((second_inner_record.flags & DeclarationFlags::IsDefinition) != 0u);
	}

	TEST_CASE("Nested forward declaration merges into the definition EntityId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct Outer { struct Inner; struct Inner { int tag; }; Inner value; };\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_class_forward_merge_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* outer = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (node.is<StructDeclarationNode>() &&
				node.as<StructDeclarationNode>().name() ==
					StringTable::getOrInternStringHandle("Outer")) {
				outer = &node.as<StructDeclarationNode>();
				break;
			}
		}
		REQUIRE(outer != nullptr);
		REQUIRE(outer->nested_classes().size() == 2u);
		REQUIRE(outer->nested_classes()[0].is<StructDeclarationNode>());
		REQUIRE(outer->nested_classes()[1].is<StructDeclarationNode>());
		const StructDeclarationNode& forward =
			outer->nested_classes()[0].as<StructDeclarationNode>();
		const StructDeclarationNode& definition =
			outer->nested_classes()[1].as<StructDeclarationNode>();
		REQUIRE(forward.has_entity_id());
		REQUIRE(definition.has_entity_id());
		CHECK(forward.entity_id() == definition.entity_id());

		const EntityRecord& record =
			context.declarationBuilder().entity(definition.entity_id());
		CHECK(isClassOwnedOwnerId(record.owner_id));
		CHECK((record.flags & DeclarationFlags::IsDefinition) != 0u);
	}

	TEST_CASE("Member class template under published nested class publishes TemplateDeclId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct Outer {\n"
			"  struct Inner {\n"
			"    template<typename T> struct Box { T value; };\n"
			"    template<typename T, typename U> struct Pair { T left; U right; };\n"
			"  };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_member_class_template_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* outer = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (node.is<StructDeclarationNode>() &&
				node.as<StructDeclarationNode>().name() ==
					StringTable::getOrInternStringHandle("Outer")) {
				outer = &node.as<StructDeclarationNode>();
				break;
			}
		}
		REQUIRE(outer != nullptr);
		REQUIRE(outer->nested_classes().size() == 1u);
		REQUIRE(outer->nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& inner =
			outer->nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(inner.has_entity_id());

		const auto box_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Inner::Box"));
		REQUIRE(box_opt.has_value());
		REQUIRE(box_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& box = box_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(box.has_template_decl_id());
		REQUIRE(box.class_decl_node().has_template_decl_id());
		CHECK(box.template_decl_id() == box.class_decl_node().template_decl_id());

		const auto pair_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Inner::Pair"));
		REQUIRE(pair_opt.has_value());
		REQUIRE(pair_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& pair = pair_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(pair.has_template_decl_id());
		CHECK(pair.template_decl_id() != box.template_decl_id());

		// Both member primaries live under the nested class-owned OwnerId.
		TemplateDeclTable& template_decls = context.templateDecls();
		const OwnerId inner_owner = ownerIdFromClassEntity(inner.entity_id());
		CHECK(template_decls.findPrimaryClassTemplate(inner_owner,
			StringTable::getOrInternStringHandle("Box")).has_value());
		CHECK(template_decls.findPrimaryClassTemplate(inner_owner,
			StringTable::getOrInternStringHandle("Pair")).has_value());

		const auto& box_members = box.class_decl_node().members();
		REQUIRE(box_members.size() == 1u);
		REQUIRE(box_members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& value_type =
			box_members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(value_type.has_template_parameter_decl());
		CHECK(value_type.template_decl_id() == box.template_decl_id());
		CHECK(value_type.template_parameter_index() == 0u);

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport value_import = importCanonicalType(table, value_type);
		REQUIRE(value_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(value_import.type == table.templateParameter(box.template_decl_id(), 0u));
	}

	TEST_CASE("Member function template under published nested class publishes TemplateDeclId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct Outer {\n"
			"  struct Inner {\n"
			"    template<typename T, typename U> U select(T left, U right);\n"
			"    template<typename T, typename U> U select(T left, U right) { return right; }\n"
			"    template<typename T> T* address(T* value) { return value; }\n"
			"  };\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("nested_member_function_template_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* outer = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (node.is<StructDeclarationNode>() &&
				node.as<StructDeclarationNode>().name() ==
					StringTable::getOrInternStringHandle("Outer")) {
				outer = &node.as<StructDeclarationNode>();
				break;
			}
		}
		REQUIRE(outer != nullptr);
		REQUIRE(outer->nested_classes().size() == 1u);
		REQUIRE(outer->nested_classes()[0].is<StructDeclarationNode>());
		const StructDeclarationNode& inner =
			outer->nested_classes()[0].as<StructDeclarationNode>();
		REQUIRE(inner.has_entity_id());

		const TemplateFunctionDeclarationNode* declaration = nullptr;
		const TemplateFunctionDeclarationNode* definition = nullptr;
		const TemplateFunctionDeclarationNode* address = nullptr;
		for (const StructMemberFunctionDecl& member : inner.member_functions()) {
			if (!member.function_declaration.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& candidate =
				member.function_declaration.as<TemplateFunctionDeclarationNode>();
			const StringHandle name =
				candidate.function_decl_node().decl_node().identifier_token().handle();
			if (StringTable::getStringView(name) == "select"sv) {
				if (candidate.function_decl_node().has_template_body_position()) {
					definition = &candidate;
				} else {
					declaration = &candidate;
				}
			} else if (StringTable::getStringView(name) == "address"sv) {
				address = &candidate;
			}
		}
		REQUIRE(declaration != nullptr);
		REQUIRE(definition != nullptr);
		REQUIRE(address != nullptr);
		REQUIRE(declaration->has_template_decl_id());
		REQUIRE(definition->has_template_decl_id());
		REQUIRE(address->has_template_decl_id());
		CHECK(declaration->template_decl_id() == definition->template_decl_id());
		CHECK(address->template_decl_id() != definition->template_decl_id());

		const FunctionDeclarationNode& selected = definition->function_decl_node();
		const TypeSpecifierNode& return_type = selected.decl_node().type_specifier_node();
		REQUIRE(return_type.has_template_parameter_decl());
		CHECK(return_type.template_decl_id() == definition->template_decl_id());
		CHECK(return_type.template_parameter_index() == 1u);
		REQUIRE(selected.parameter_nodes().size() == 2u);
		const TypeSpecifierNode& first_param =
			selected.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		const TypeSpecifierNode& second_param =
			selected.parameter_nodes()[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(first_param.has_template_parameter_decl());
		REQUIRE(second_param.has_template_parameter_decl());
		CHECK(first_param.template_decl_id() == definition->template_decl_id());
		CHECK(first_param.template_parameter_index() == 0u);
		CHECK(second_param.template_decl_id() == definition->template_decl_id());
		CHECK(second_param.template_parameter_index() == 1u);

		CanonicalTypeTable& table = context.canonicalTypes();
		const CanonicalTypeImport return_import = importCanonicalType(table, return_type);
		REQUIRE(return_import.status == CanonicalTypeImportStatus::Supported);
		CHECK(return_import.type == table.templateParameter(definition->template_decl_id(), 1u));
	}

	TEST_CASE("Member class template resolves qualified spellings by identity without registry chain keys") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"namespace ns {\n"
			"struct Outer {\n"
			"  struct Inner {\n"
			"    template<typename T> struct Box { T value; };\n"
			"  };\n"
			"};\n"
			"}\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_class_template_owner_chain_keys_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// The legacy owner-prefix key and simple member name still answer.
		const auto legacy_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Inner::Box"));
		REQUIRE(legacy_opt.has_value());
		REQUIRE(legacy_opt->is<TemplateClassDeclarationNode>());

		// Owner-chain registry alias keys are deleted: qualified spellings
		// must not resolve through spelling aliases.
		CHECK_FALSE(gTemplateRegistry
			.lookupTemplate(StringTable::getOrInternStringHandle("Outer::Inner::Box"))
			.has_value());
		CHECK_FALSE(gTemplateRegistry
			.lookupTemplate(StringTable::getOrInternStringHandle("ns::Outer::Inner::Box"))
			.has_value());

		// The qualified spelling resolves through published identity to the
		// same declaration the legacy key answers.
		const std::optional<ASTNode> chain_pattern =
			parser.findClassTemplatePatternBySpelling("ns::Outer::Inner::Box");
		REQUIRE(chain_pattern.has_value());
		REQUIRE(chain_pattern->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& chain =
			chain_pattern->as<TemplateClassDeclarationNode>();
		CHECK(chain.class_decl_node().has_template_decl_id());
		CHECK(legacy_opt->as<TemplateClassDeclarationNode>().class_decl_node().template_decl_id() ==
			  chain.class_decl_node().template_decl_id());

		// Fail-closed: an unresolvable chain finds no pattern and no alias.
		CHECK_FALSE(parser.findClassTemplatePatternBySpelling("ns::Missing::Box").has_value());
	}

	TEST_CASE("Member alias template resolves qualified spellings through published identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"namespace ns {\n"
			"struct Gauge {\n"
			"  template<typename T> using Meter = T;\n"
			"};\n"
			"}\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_alias_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// The legacy owner-prefix key still answers at parse time.
	const auto legacy_opt =
		gTemplateRegistry.lookup_alias_template("ns::Gauge::Meter");
	REQUIRE(legacy_opt.has_value());
	REQUIRE(legacy_opt->is<TemplateAliasNode>());
	const TemplateAliasNode& member_alias = legacy_opt->as<TemplateAliasNode>();
	REQUIRE(member_alias.has_template_decl_id());
	const std::optional<TypeId> member_alias_target =
		context.canonicalTypes().aliasTemplateTarget(member_alias.template_decl_id());
	REQUIRE(member_alias_target.has_value());
	CHECK(*member_alias_target == context.canonicalTypes().templateParameter(
		member_alias.template_decl_id(), 0));

	// The partial namespace suffix spelling resolves through published
		// identity to the same alias node the legacy key answers.
		const std::optional<ASTNode> chain_alias =
			parser.findAliasTemplateByIdentityChain("ns::Gauge::Meter");
		REQUIRE(chain_alias.has_value());
		REQUIRE(chain_alias->is<TemplateAliasNode>());
		CHECK(&chain_alias->as<TemplateAliasNode>() == &legacy_opt->as<TemplateAliasNode>());
		const std::optional<ASTNode> suffix_alias =
			parser.findAliasTemplateBySpelling("Gauge::Meter");
		REQUIRE(suffix_alias.has_value());
		REQUIRE(suffix_alias->is<TemplateAliasNode>());
		CHECK(&suffix_alias->as<TemplateAliasNode>() == &legacy_opt->as<TemplateAliasNode>());

		// Fail-closed: an unresolvable owner chain and a missing member find
		// no alias.
		CHECK_FALSE(parser.findAliasTemplateByIdentityChain("Missing::Meter").has_value());
		CHECK_FALSE(parser.findAliasTemplateByIdentityChain("ns::Gauge::NoMember").has_value());
	}

	TEST_CASE("Member alias target captures enclosing template parameters") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename Owner> struct Captures {\n"
			"  template<typename Value> using Pointer = Owner*;\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_alias_captured_owner_target_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto member_alias = gTemplateRegistry.lookup_alias_template("Captures::Pointer");
		REQUIRE(member_alias.has_value());
		REQUIRE(member_alias->is<TemplateAliasNode>());
		REQUIRE(member_alias->as<TemplateAliasNode>().has_template_decl_id());
		CHECK(member_alias->as<TemplateAliasNode>().target_type_node().has_template_parameter_decl());
		const TemplateDeclId alias_decl = member_alias->as<TemplateAliasNode>().template_decl_id();
		const auto target = context.canonicalTypes().aliasTemplateTarget(alias_decl);
		REQUIRE(target.has_value());
		const TemplateDeclId owner_decl = context.canonicalTypes().templateParameterDecl(
			context.canonicalTypes().node(*target).child);
		const TypeId owner_arg[] = {context.canonicalTypes().builtin(CanonicalBuiltinKind::Int)};
		const TypeId alias_arg[] = {context.canonicalTypes().builtin(CanonicalBuiltinKind::Char)};
		const TypeId owner_spec = context.canonicalTypes().templateSpecialization(owner_decl, owner_arg);
		CHECK(context.canonicalTypes().resolveMemberAliasTarget(alias_decl, owner_spec, alias_arg) ==
			context.canonicalTypes().pointer(owner_arg[0]));
	}

	TEST_CASE("Qualified member alias use stamps declaration identity and auto-redirects") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		// A concrete `Captures<int>::Pointer<char>` is fully resolved by the
		// legacy path before canonical import, so no canonical use survives. The
		// dependent owner `Captures<T>` keeps the qualified member-alias use
		// canonical, which is the form the auto-redirect is wired for.
		const std::string code =
			"template<typename Owner> struct Captures {\n"
			"  template<typename Value> using Pointer = Owner*;\n"
			"};\n"
			"template<typename T> struct Use {\n"
			"  typename Captures<T>::template Pointer<char> value;\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_alias_use_auto_redirect_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto alias_opt = gTemplateRegistry.lookup_alias_template("Captures::Pointer");
		REQUIRE(alias_opt.has_value());
		REQUIRE(alias_opt->is<TemplateAliasNode>());
		REQUIRE(alias_opt->as<TemplateAliasNode>().has_template_decl_id());
		const TemplateDeclId alias_decl = alias_opt->as<TemplateAliasNode>().template_decl_id();

		const auto use_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Use"));
		REQUIRE(use_opt.has_value());
		REQUIRE(use_opt->is<TemplateClassDeclarationNode>());
		const TemplateClassDeclarationNode& use = use_opt->as<TemplateClassDeclarationNode>();
		REQUIRE(use.has_template_decl_id());
		const auto& members = use.class_decl_node().members();
		REQUIRE(members.size() == 1u);
		REQUIRE(members[0].declaration.is<DeclarationNode>());
		const TypeSpecifierNode& use_type =
			members[0].declaration.as<DeclarationNode>().type_specifier_node();
		REQUIRE(use_type.has_dependent_name_type());

		// The qualified use carries the published alias declaration identity,
		// not a spelling name.
		CanonicalTypeTable& table = context.canonicalTypes();
		const TypeId stamp = use_type.dependent_name_type();
		REQUIRE(table.node(stamp).kind == CanonicalTypeKind::DependentMemberAlias);
		CHECK(table.dependentMemberAliasDecl(stamp) == alias_decl);
		CHECK(table.node(table.node(stamp).child).kind ==
			  CanonicalTypeKind::TemplateSpecialization);

		// Substituting the owner argument auto-redirects through the carried
		// identity to the resolved pointer target.
		const TypeId owner_arg[] = {table.builtin(CanonicalBuiltinKind::Int)};
		const TypeId substituted =
			table.substitute(stamp, use.template_decl_id(), owner_arg);
		const TypeId resolved = table.tryResolveDependentTip(substituted);
		CHECK(resolved == table.pointer(owner_arg[0]));
	}

	TEST_CASE("Nested owner and alias argument member alias target publishes") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<class First, class Second> struct Both { First first; Second second; };\n"
			"template<class Owner> struct Captures {\n"
			"  template<class Value> using Pointer = Owner*;\n"
			"  template<class Value> using Mixed = Both<Owner, Value>;\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_alias_nested_owner_argument_publication_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// The plain owner-capturing pointer target stays directly representable.
		const auto pointer_alias = gTemplateRegistry.lookup_alias_template("Captures::Pointer");
		REQUIRE(pointer_alias.has_value());
		REQUIRE(pointer_alias->is<TemplateAliasNode>());
		REQUIRE(pointer_alias->as<TemplateAliasNode>().has_template_decl_id());
		const TemplateDeclId pointer_decl =
			pointer_alias->as<TemplateAliasNode>().template_decl_id();
		const auto pointer_target = context.canonicalTypes().aliasTemplateTarget(pointer_decl);
		REQUIRE(pointer_target.has_value());

		// The nested Both<Owner, Value> target now publishes. Both arguments are
		// stamped after the alias TemplateDeclId exists: Owner to the enclosing
		// owner declaration and Value to the member alias declaration.
		const auto mixed_alias = gTemplateRegistry.lookup_alias_template("Captures::Mixed");
		REQUIRE(mixed_alias.has_value());
		REQUIRE(mixed_alias->is<TemplateAliasNode>());
		REQUIRE(mixed_alias->as<TemplateAliasNode>().has_template_decl_id());
		const TemplateDeclId mixed_decl = mixed_alias->as<TemplateAliasNode>().template_decl_id();
		const auto mixed_target = context.canonicalTypes().aliasTemplateTarget(mixed_decl);
		REQUIRE(mixed_target.has_value());

		const auto both_opt =
			gTemplateRegistry.lookupTemplate(StringTable::getOrInternStringHandle("Both"));
		REQUIRE(both_opt.has_value());
		REQUIRE(both_opt->is<TemplateClassDeclarationNode>());
		const TemplateDeclId both_decl =
			both_opt->as<TemplateClassDeclarationNode>().template_decl_id();
		REQUIRE(both_decl);

		// Resolving the published target with concrete owner and alias arguments
		// redirects to Both<owner, alias> with owner arguments first.
		const TemplateDeclId owner_decl = context.canonicalTypes().templateParameterDecl(
			context.canonicalTypes().node(*pointer_target).child);
		const TypeId owner_arg[] = {context.canonicalTypes().builtin(CanonicalBuiltinKind::Int)};
		const TypeId alias_arg[] = {context.canonicalTypes().builtin(CanonicalBuiltinKind::Char)};
		const TypeId owner_spec =
			context.canonicalTypes().templateSpecialization(owner_decl, owner_arg);
		const auto resolved = context.canonicalTypes()
			.resolveMemberAliasTarget(mixed_decl, owner_spec, alias_arg);
		REQUIRE(resolved.has_value());
		const TypeId expected = context.canonicalTypes().templateSpecialization(
			both_decl, std::array<TypeId, 2>{owner_arg[0], alias_arg[0]});
		CHECK(*resolved == expected);
	}


	TEST_CASE("Namespace and global alias templates publish declaration identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"namespace ns {\n"
			"template<typename T> using Meter = T;\n"
			"}\n"
			"template<typename T> using GlobalMeter = T;\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("namespace_alias_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// The legacy registry spelling keys still answer.
		const auto legacy_ns = gTemplateRegistry.lookup_alias_template("ns::Meter");
		REQUIRE(legacy_ns.has_value());
		REQUIRE(legacy_ns->is<TemplateAliasNode>());
		const auto legacy_global = gTemplateRegistry.lookup_alias_template("GlobalMeter");
		REQUIRE(legacy_global.has_value());
		REQUIRE(legacy_global->is<TemplateAliasNode>());

		// Identity is keyed by namespace OwnerId + name and anchors the same
		// alias node the registry spelling answers.
		const OwnerId global_owner =
			ownerIdFromNamespaceHandle(NamespaceRegistry::GLOBAL_NAMESPACE);
		const std::optional<TemplateDeclId> global_primary =
			context.templateDecls().findPrimaryAliasTemplate(
				global_owner, StringTable::getOrInternStringHandle("GlobalMeter"));
		REQUIRE(global_primary.has_value());
		const std::optional<ASTNode> global_pattern =
			context.templateDecls().primaryAliasPattern(*global_primary);
		REQUIRE(global_pattern.has_value());
		REQUIRE(global_pattern->is<TemplateAliasNode>());
		CHECK(&global_pattern->as<TemplateAliasNode>() ==
			  &legacy_global->as<TemplateAliasNode>());

		const NamespaceHandle ns_handle =
			gSymbolTable.resolve_namespace_handle("ns", false);
		REQUIRE(ns_handle.isValid());
		const OwnerId ns_owner = ownerIdFromNamespaceHandle(ns_handle);
		const std::optional<TemplateDeclId> ns_primary =
			context.templateDecls().findPrimaryAliasTemplate(
				ns_owner, StringTable::getOrInternStringHandle("Meter"));
		REQUIRE(ns_primary.has_value());
		const std::optional<ASTNode> ns_pattern =
			context.templateDecls().primaryAliasPattern(*ns_primary);
		REQUIRE(ns_pattern.has_value());
		REQUIRE(ns_pattern->is<TemplateAliasNode>());
		CHECK(&ns_pattern->as<TemplateAliasNode>() ==
			  &legacy_ns->as<TemplateAliasNode>());
		CHECK(ns_owner != global_owner);

		// Fail-closed: an unpublished name finds no identity.
		CHECK_FALSE(context.templateDecls()
			.findPrimaryAliasTemplate(
				global_owner, StringTable::getOrInternStringHandle("Missing"))
			.has_value());
	}

	TEST_CASE("Instantiated-owner member alias resolves through published identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T> struct WideOwner {\n"
			"  template<typename U> using Meter = char;\n"
			"};\n"
			"template<typename T> struct NarrowOwner {\n"
			"  template<typename U> using Meter = U;\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("instantiated_owner_member_alias_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		TemplateArgumentVector long_args;
		long_args.push_back(TemplateTypeArg::makeType(
			nativeTypeIndex(TypeCategory::LongLong)));
		TemplateArgumentVector char_args;
		char_args.push_back(TemplateTypeArg::makeType(
			nativeTypeIndex(TypeCategory::Char)));

		const std::optional<ASTNode> wide_instance =
			parser.instantiateClassTemplateForSignatureReplay(
				"WideOwner", long_args, false);
		REQUIRE(wide_instance.has_value());
		REQUIRE(wide_instance->is<StructDeclarationNode>());
		const std::optional<ASTNode> narrow_instance =
			parser.instantiateClassTemplateForSignatureReplay(
				"NarrowOwner", char_args, false);
		REQUIRE(narrow_instance.has_value());
		REQUIRE(narrow_instance->is<StructDeclarationNode>());

		const std::string_view wide_inst_name =
			StringTable::getStringView(wide_instance->as<StructDeclarationNode>().name());
		const std::string_view narrow_inst_name =
			StringTable::getStringView(narrow_instance->as<StructDeclarationNode>().name());
		REQUIRE(wide_inst_name != narrow_inst_name);

		const std::string wide_meter =
			std::string(wide_inst_name) + "::Meter";
		const std::string narrow_meter =
			std::string(narrow_inst_name) + "::Meter";

		// Instantiated-owner spellings resolve through the injected primary
		// pattern to each owner's published alias TemplateDeclId.
		const std::optional<ASTNode> wide_alias =
			parser.findAliasTemplateByIdentityChain(wide_meter);
		REQUIRE(wide_alias.has_value());
		REQUIRE(wide_alias->is<TemplateAliasNode>());
		const std::optional<ASTNode> narrow_alias =
			parser.findAliasTemplateByIdentityChain(narrow_meter);
		REQUIRE(narrow_alias.has_value());
		REQUIRE(narrow_alias->is<TemplateAliasNode>());
		CHECK(&wide_alias->as<TemplateAliasNode>() !=
			  &narrow_alias->as<TemplateAliasNode>());

		// Spelling helper answers the same nodes; pattern spellings remain the
		// legacy registration keys.
		const auto wide_legacy =
			gTemplateRegistry.lookup_alias_template("WideOwner::Meter");
		const auto narrow_legacy =
			gTemplateRegistry.lookup_alias_template("NarrowOwner::Meter");
		REQUIRE(wide_legacy.has_value());
		REQUIRE(narrow_legacy.has_value());
		CHECK(&wide_alias->as<TemplateAliasNode>() ==
			  &wide_legacy->as<TemplateAliasNode>());
		CHECK(&narrow_alias->as<TemplateAliasNode>() ==
			  &narrow_legacy->as<TemplateAliasNode>());
		CHECK(parser.findAliasTemplateBySpelling(wide_meter).has_value());
		CHECK(parser.findAliasTemplateBySpelling(narrow_meter).has_value());
	}


	TEST_CASE("Instantiated-owner member variable resolves through published identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"template<typename T> struct WideOwner {\n"
			"  template<typename U> static constexpr int Meter = 1;\n"
			"};\n"
			"template<typename T> struct NarrowOwner {\n"
			"  template<typename U> static constexpr int Meter = 2;\n"
			"};\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("instantiated_owner_member_variable_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		TemplateArgumentVector long_args;
		long_args.push_back(TemplateTypeArg::makeType(
			nativeTypeIndex(TypeCategory::LongLong)));
		TemplateArgumentVector char_args;
		char_args.push_back(TemplateTypeArg::makeType(
			nativeTypeIndex(TypeCategory::Char)));

		const std::optional<ASTNode> wide_instance =
			parser.instantiateClassTemplateForSignatureReplay(
				"WideOwner", long_args, false);
		REQUIRE(wide_instance.has_value());
		REQUIRE(wide_instance->is<StructDeclarationNode>());
		const std::optional<ASTNode> narrow_instance =
			parser.instantiateClassTemplateForSignatureReplay(
				"NarrowOwner", char_args, false);
		REQUIRE(narrow_instance.has_value());
		REQUIRE(narrow_instance->is<StructDeclarationNode>());

		const std::string_view wide_inst_name =
			StringTable::getStringView(wide_instance->as<StructDeclarationNode>().name());
		const std::string_view narrow_inst_name =
			StringTable::getStringView(narrow_instance->as<StructDeclarationNode>().name());
		REQUIRE(wide_inst_name != narrow_inst_name);

		const std::string wide_meter = std::string(wide_inst_name) + "::Meter";
		const std::string narrow_meter = std::string(narrow_inst_name) + "::Meter";

		const std::optional<ASTNode> wide_variable =
			parser.findVariableTemplateByIdentityChain(wide_meter);
		REQUIRE(wide_variable.has_value());
		REQUIRE(wide_variable->is<TemplateVariableDeclarationNode>());
		const std::optional<ASTNode> narrow_variable =
			parser.findVariableTemplateByIdentityChain(narrow_meter);
		REQUIRE(narrow_variable.has_value());
		REQUIRE(narrow_variable->is<TemplateVariableDeclarationNode>());
		CHECK(&wide_variable->as<TemplateVariableDeclarationNode>() !=
			  &narrow_variable->as<TemplateVariableDeclarationNode>());

		const auto wide_legacy =
			gTemplateRegistry.lookupVariableTemplate("WideOwner::Meter");
		const auto narrow_legacy =
			gTemplateRegistry.lookupVariableTemplate("NarrowOwner::Meter");
		REQUIRE(wide_legacy.has_value());
		REQUIRE(narrow_legacy.has_value());
		CHECK(&wide_variable->as<TemplateVariableDeclarationNode>() ==
			  &wide_legacy->as<TemplateVariableDeclarationNode>());
		CHECK(&narrow_variable->as<TemplateVariableDeclarationNode>() ==
			  &narrow_legacy->as<TemplateVariableDeclarationNode>());
		CHECK(parser.findVariableTemplateBySpelling(wide_meter).has_value());
		CHECK(parser.findVariableTemplateBySpelling(narrow_meter).has_value());
	}

	TEST_CASE("Member variable template resolves qualified spellings through published identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"namespace ns {\n"
			"struct Gauge {\n"
			"  template<typename T> static constexpr int Meter = 42;\n"
			"};\n"
			"}\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("member_variable_template_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// The legacy enclosing-name key still answers at parse time.
		const auto legacy_opt =
			gTemplateRegistry.lookupVariableTemplate("Gauge::Meter");
		REQUIRE(legacy_opt.has_value());
		REQUIRE(legacy_opt->is<TemplateVariableDeclarationNode>());

		// The qualified spellings resolve through published identity to the
		// same variable node the legacy key answers.
		const std::optional<ASTNode> chain_variable =
			parser.findVariableTemplateByIdentityChain("ns::Gauge::Meter");
		REQUIRE(chain_variable.has_value());
		REQUIRE(chain_variable->is<TemplateVariableDeclarationNode>());
		CHECK(&chain_variable->as<TemplateVariableDeclarationNode>() ==
			  &legacy_opt->as<TemplateVariableDeclarationNode>());
		const std::optional<ASTNode> suffix_variable =
			parser.findVariableTemplateBySpelling("Gauge::Meter");
		REQUIRE(suffix_variable.has_value());
		REQUIRE(suffix_variable->is<TemplateVariableDeclarationNode>());
		CHECK(&suffix_variable->as<TemplateVariableDeclarationNode>() ==
			  &legacy_opt->as<TemplateVariableDeclarationNode>());

		// Fail-closed: an unresolvable owner chain and a missing member find
		// no variable template.
		CHECK_FALSE(parser.findVariableTemplateByIdentityChain("Missing::Meter").has_value());
		CHECK_FALSE(parser.findVariableTemplateByIdentityChain("ns::Gauge::NoMember").has_value());
	}

	TEST_CASE("NamespaceRegistry partial qualified-name suffixes follow parent chain") {
		const StringHandle name_a =
			StringTable::getOrInternStringHandle("partial_suffix_ns_a");
		const StringHandle name_b =
			StringTable::getOrInternStringHandle("partial_suffix_ns_b");
		const StringHandle name_c =
			StringTable::getOrInternStringHandle("partial_suffix_ns_c");
		const NamespaceHandle ns_a = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, name_a);
		const NamespaceHandle ns_b = gNamespaceRegistry.getOrCreateNamespace(ns_a, name_b);
		const NamespaceHandle ns_c = gNamespaceRegistry.getOrCreateNamespace(ns_b, name_c);

		std::vector<StringHandle> global_suffixes;
		gNamespaceRegistry.forEachPartialQualifiedNameSuffix(
			NamespaceRegistry::GLOBAL_NAMESPACE, [&](StringHandle suffix) {
				global_suffixes.push_back(suffix);
			});
		REQUIRE(global_suffixes.empty());

		std::vector<StringHandle> top_level;
		gNamespaceRegistry.forEachPartialQualifiedNameSuffix(ns_a, [&](StringHandle suffix) {
			top_level.push_back(suffix);
		});
		REQUIRE(top_level.empty());

		std::vector<StringHandle> depth_two;
		gNamespaceRegistry.forEachPartialQualifiedNameSuffix(ns_b, [&](StringHandle suffix) {
			depth_two.push_back(suffix);
		});
		REQUIRE(depth_two.size() == 1u);
		CHECK(depth_two[0] == name_b);

		std::vector<StringHandle> depth_three;
		gNamespaceRegistry.forEachPartialQualifiedNameSuffix(ns_c, [&](StringHandle suffix) {
			depth_three.push_back(suffix);
		});
		REQUIRE(depth_three.size() == 2u);
		CHECK(depth_three[0] == name_c);
		CHECK(depth_three[1] ==
			  gNamespaceRegistry.buildQualifiedIdentifier({name_b, name_c}));
		CHECK(depth_three[1] != gNamespaceRegistry.getQualifiedNameHandle(ns_c));
	}

	TEST_CASE("Identity-based owner-chain resolution distinguishes colliding spellings") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"struct OuterA { struct Inner { template<typename T> struct Box { T first; }; }; };\n"
			"struct OuterB { struct Inner { template<typename T> struct Box { double second; }; }; };\n";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("owner_chain_identity_resolution_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		// Both chains share every legacy registry spelling; identity resolution
		// must still answer with each owner's own published pattern.
		const std::optional<ASTNode> pattern_a =
			parser.findClassTemplatePatternByIdentityChain("OuterA::Inner::Box");
		REQUIRE(pattern_a.has_value());
		REQUIRE(pattern_a->is<TemplateClassDeclarationNode>());
		const std::optional<ASTNode> pattern_b =
			parser.findClassTemplatePatternByIdentityChain("OuterB::Inner::Box");
		REQUIRE(pattern_b.has_value());
		REQUIRE(pattern_b->is<TemplateClassDeclarationNode>());
		CHECK(pattern_a->as<TemplateClassDeclarationNode>().class_decl_node().template_decl_id() !=
			  pattern_b->as<TemplateClassDeclarationNode>().class_decl_node().template_decl_id());

		// The anchored pattern carries its published id.
		CHECK(pattern_a->as<TemplateClassDeclarationNode>().has_template_decl_id());
		CHECK(pattern_b->as<TemplateClassDeclarationNode>().has_template_decl_id());

		// The legacy instance-name and cache bridge must incorporate the same
		// published IDs. Mutation of either ID to the other would make the second
		// call hit the first owner's cache entry instead of materializing its own
		// pattern.
		TemplateArgumentVector short_args;
		short_args.push_back(TemplateTypeArg::makeType(
			nativeTypeIndex(TypeCategory::Short)));
		const std::optional<ASTNode> instance_a =
			parser.instantiateClassTemplateForSignatureReplay(
				"OuterA::Inner::Box", short_args, false);
		REQUIRE(instance_a.has_value());
		REQUIRE(instance_a->is<StructDeclarationNode>());
		const std::optional<ASTNode> instance_b =
			parser.instantiateClassTemplateForSignatureReplay(
				"OuterB::Inner::Box", short_args, false);
		REQUIRE(instance_b.has_value());
		REQUIRE(instance_b->is<StructDeclarationNode>());
		CHECK(instance_a->as<StructDeclarationNode>().name() !=
			  instance_b->as<StructDeclarationNode>().name());

		// Fail-closed: an unresolvable owner chain yields no pattern.
		CHECK_FALSE(parser.findClassTemplatePatternByIdentityChain("Missing::Box").has_value());
	}

	TEST_CASE("Free function body replay stamps dependent member template chains") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
struct ReplayMemberSource {
	using value_type = short;

	template <typename U>
	struct Rebind {
		template <typename V>
		struct Again {
			using type = V*;
		};
	};

	value_type value;
};

template<typename T>
int replay_member_chain(T source) {
	typedef typename T::value_type ReplayValue;
	typedef typename T::template Rebind<int>::template Again<long>::type ReplayPointer;
	ReplayValue copied = source.value;
	ReplayPointer pointer = nullptr;
	return static_cast<int>(copied) + (pointer == nullptr ? 0 : 1);
}


int main() {
	return replay_member_chain(ReplayMemberSource{9}) - 9;
}
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("canonical_function_member_chain_replay.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		TemplateEngine template_engine;
		parser.attachTemplateEngine(template_engine);
		REQUIRE(!parser.parse().is_error());

		const StringHandle function_name =
			StringTable::getOrInternStringHandle("replay_member_chain");
		const auto template_opt = gTemplateRegistry.lookupTemplate(function_name);
		REQUIRE(template_opt.has_value());
		REQUIRE(template_opt->is<TemplateFunctionDeclarationNode>());
		const TemplateFunctionDeclarationNode& template_function =
			template_opt->as<TemplateFunctionDeclarationNode>();
		REQUIRE(template_function.has_template_decl_id());
		const TemplateDeclId template_decl_id = template_function.template_decl_id();

		const FunctionDeclarationNode* replayed_function = nullptr;
		for (size_t index = 0; index < parser.get_nodes().size(); ++index) {
			const ASTNode& node = parser.get_nodes()[index];
			if (!parser.isInstantiatedNode(index) || !node.is<FunctionDeclarationNode>()) {
				continue;
			}
			const FunctionDeclarationNode& candidate = node.as<FunctionDeclarationNode>();
			if (candidate.decl_node().identifier_token().handle() == function_name) {
				replayed_function = &candidate;
				break;
			}
		}
		REQUIRE(replayed_function != nullptr);
		REQUIRE(replayed_function->get_definition().has_value());
		const BlockNode& body = replayed_function->get_definition()->as<BlockNode>();
		const TypedefDeclarationNode* replayed_pointer_alias = nullptr;
		for (const ASTNode& statement : body.get_statements()) {
			if (statement.is<TypedefDeclarationNode>() &&
				statement.as<TypedefDeclarationNode>().alias_name() == "ReplayPointer"sv) {
				replayed_pointer_alias = &statement.as<TypedefDeclarationNode>();
				break;
			}
		}
		REQUIRE(replayed_pointer_alias != nullptr);
		const TypeSpecifierNode& replayed_pointer_type =
			replayed_pointer_alias->type_specifier_node();
		REQUIRE(replayed_pointer_type.has_dependent_name_type());

		CanonicalTypeTable& table = context.canonicalTypes();
		const TypeId owner = table.templateParameter(template_decl_id, 0u);
		const TypeId int_arg = table.builtin(CanonicalBuiltinKind::Int);
		const TypeId long_arg = table.builtin(CanonicalBuiltinKind::Long);
		const std::array<TypeId, 1> rebind_args = {int_arg};
		const std::array<TypeId, 1> again_args = {long_arg};
		const TypeId rebind = table.dependentTemplateMember(
			owner,
			"Rebind",
			std::span<const TypeId>(rebind_args));
		const TypeId again = table.dependentTemplateMember(
			rebind,
			"Again",
			std::span<const TypeId>(again_args));
		CHECK(replayed_pointer_type.dependent_name_type() ==
			table.dependentName(again, "type"));
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on parsed VariableDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "int scope_stamp_var;";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_var_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle var_name = StringTable::getOrInternStringHandle("scope_stamp_var");
		const std::vector<ASTNode> symbols =
			gSymbolTable.lookup_all(StringTable::getStringView(var_name));
		REQUIRE(symbols.size() == 1u);
		REQUIRE(symbols[0].is<VariableDeclarationNode>());
		CHECK(symbols[0]
				  .as<VariableDeclarationNode>()
				  .declaration()
				  .lexical_scope_id()
				  .value != 0u);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on parsed TemplateVariableDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "template<class T> constexpr T scope_stamp_tmpl_var = T{};";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_tmpl_var_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle var_name = StringTable::getOrInternStringHandle("scope_stamp_tmpl_var");
		const std::vector<ASTNode> symbols =
			gSymbolTable.lookup_all(StringTable::getStringView(var_name));
		REQUIRE(symbols.size() == 1u);
		REQUIRE(symbols[0].is<TemplateVariableDeclarationNode>());
		CHECK(symbols[0]
				  .as<TemplateVariableDeclarationNode>()
				  .variable_declaration()
				  .declaration()
				  .lexical_scope_id()
				  .value != 0u);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on EnumDeclarationNode") {
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		const ScopeId block_scope = table.currentScopeId();
		const StringHandle enum_name = StringTable::getOrInternStringHandle("scope_stamp_enum");
		ASTNode node = ASTNode::emplace_node<EnumDeclarationNode>(enum_name, true);
		REQUIRE(table.insert(StringTable::getStringView(enum_name), node));
		const std::vector<ASTNode> symbols = table.lookup_all(StringTable::getStringView(enum_name));
		REQUIRE(symbols.size() == 1u);
		CHECK(symbols[0].as<EnumDeclarationNode>().lexical_scope_id() == block_scope);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on StructDeclarationNode") {
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		const ScopeId block_scope = table.currentScopeId();
		const StringHandle struct_name = StringTable::getOrInternStringHandle("scope_stamp_struct");
		ASTNode node = ASTNode::emplace_node<StructDeclarationNode>(struct_name, false);
		REQUIRE(table.insert(StringTable::getStringView(struct_name), node));
		const std::vector<ASTNode> symbols = table.lookup_all(StringTable::getStringView(struct_name));
		REQUIRE(symbols.size() == 1u);
		CHECK(symbols[0].as<StructDeclarationNode>().lexical_scope_id() == block_scope);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on TypedefDeclarationNode") {
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token alias_token(Token::Type::Identifier, std::string_view("scope_stamp_typedef"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode node = ASTNode::emplace_node<TypedefDeclarationNode>(int_type, alias_token);
		REQUIRE(table.insert(std::string_view("scope_stamp_typedef"), node));
		const std::vector<ASTNode> symbols = table.lookup_all("scope_stamp_typedef");
		REQUIRE(symbols.size() == 1u);
		CHECK(symbols[0].as<TypedefDeclarationNode>().lexical_scope_id() == global_scope);
	}

	TEST_CASE("SymbolTable insert stamps lexical ScopeId on parsed EnumDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "enum class scope_stamp_parsed_enum { A };";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_enum_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle enum_name = StringTable::getOrInternStringHandle("scope_stamp_parsed_enum");
		const std::vector<ASTNode> symbols =
			gSymbolTable.lookup_all(StringTable::getStringView(enum_name));
		REQUIRE(symbols.size() == 1u);
		CHECK(symbols[0].as<EnumDeclarationNode>().lexical_scope_id().value != 0u);
	}

	TEST_CASE("Parser stamps lexical ScopeId on parsed StructDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "struct scope_stamp_parsed_struct { int x; };";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_struct_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle struct_name =
			StringTable::getOrInternStringHandle("scope_stamp_parsed_struct");
		const StructDeclarationNode* parsed_struct = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (!node.is<StructDeclarationNode>()) {
				continue;
			}
			const StructDeclarationNode& struct_decl = node.as<StructDeclarationNode>();
			if (struct_decl.name() == struct_name) {
				parsed_struct = &struct_decl;
				break;
			}
		}
		REQUIRE(parsed_struct != nullptr);
		CHECK(parsed_struct->lexical_scope_id().value != 0u);
	}

	TEST_CASE("Parser stamps lexical ScopeId on parsed TypedefDeclarationNode") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = "typedef int scope_stamp_parsed_typedef;";
		CompileContext test_context;
		test_context.setInputFile("declaration_ast_scope_id_typedef_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());

		const StringHandle typedef_name =
			StringTable::getOrInternStringHandle("scope_stamp_parsed_typedef");
		const TypedefDeclarationNode* parsed_typedef = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (!node.is<TypedefDeclarationNode>()) {
				continue;
			}
			const TypedefDeclarationNode& typedef_decl = node.as<TypedefDeclarationNode>();
			if (typedef_decl.alias_token().handle() == typedef_name) {
				parsed_typedef = &typedef_decl;
				break;
			}
		}
		REQUIRE(parsed_typedef != nullptr);
		CHECK(parsed_typedef->lexical_scope_id().value != 0u);
	}

	TEST_CASE("Parser retains function-reference declarators in ordered form") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code =
			"void ordered_function_reference_scope(int (&lvalue_parameter)(short), "
			"int (&&rvalue_parameter)(long long));";
		CompileContext test_context;
		test_context.setInputFile("ordered_function_reference_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const std::vector<ASTNode> declarations =
			gSymbolTable.lookup_all("ordered_function_reference_scope");
		REQUIRE(declarations.size() == 1u);
		REQUIRE(declarations[0].is<FunctionDeclarationNode>());
		const std::span<const ASTNode> parameters =
			declarations[0].as<FunctionDeclarationNode>().parameter_nodes();
		REQUIRE(parameters.size() == 2u);
		REQUIRE(parameters[0].is<DeclarationNode>());
		const TypeSpecifierNode& type =
			parameters[0].as<DeclarationNode>().type_specifier_node();
		REQUIRE(type.has_ordered_declarator());
		const std::span<const DeclaratorComponent> components =
			type.declarator_components();
		REQUIRE(components.size() == 2u);
		CHECK(components[0].kind == DeclaratorComponentKind::LValueReference);
		CHECK(components[1].kind == DeclaratorComponentKind::Function);
		REQUIRE(parameters[1].is<DeclarationNode>());
		const TypeSpecifierNode& rvalue_type =
			parameters[1].as<DeclarationNode>().type_specifier_node();
		REQUIRE(rvalue_type.has_ordered_declarator());
		const std::span<const DeclaratorComponent> rvalue_components =
			rvalue_type.declarator_components();
		REQUIRE(rvalue_components.size() == 2u);
		CHECK(rvalue_components[0].kind == DeclaratorComponentKind::RValueReference);
		CHECK(rvalue_components[1].kind == DeclaratorComponentKind::Function);
	}

	static void requireScopeRecordMatches(
		const FrontendContext& context,
		const SymbolTable& table,
		ScopeId id) {
		REQUIRE(table.findScopeById(id) != nullptr);
		const ScopeRecord& record = context.scopeRecord(id);
		const ScopeMetadataView metadata = readScopeMetadata(table, id);
		CHECK(record.id == id);
		CHECK(record.parent_id == metadata.parent_id);
		CHECK(record.depth == metadata.depth);
		CHECK(record.scope_type == metadata.scope_type);
		CHECK(record.namespace_handle == metadata.namespace_handle);
		CHECK(record.reserved == 0);
	}

	TEST_CASE("FrontendContext owns a global ScopeRecord at construction") {
		FrontendContext context;
		REQUIRE(context.scopeRecordCount() == 1u);
		REQUIRE(context.scopeCount() == 1u);
		REQUIRE(context.currentScopeId().value == 1u);
		const ScopeRecord& global = context.scopeRecord(ScopeId{1});
		CHECK(global.id.value == 1u);
		CHECK(!global.parent_id);
		CHECK(global.depth == 1u);
		CHECK(global.scope_type == ScopeType::Global);
		CHECK(global.namespace_handle.index == NamespaceHandle::INVALID_HANDLE);
		CHECK(global.reserved == 0);
		CHECK(context.scopeArenaUsedBytes() == sizeof(ScopeRecord));
		CHECK(context.scopeArenaReservedBytes() ==
			  static_cast<uint64_t>(kScopeArenaChunkSize) * sizeof(ScopeRecord));
		CHECK(context.findScopeRecord(ScopeId{2}) == nullptr);
	}

	TEST_CASE("SymbolTable enter/exit/clear publish matching ScopeRecords into the active FrontendContext") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();
		requireScopeRecordMatches(context, table, table.currentScopeId());

		table.enter_scope(ScopeType::Block);
		const ScopeId block_id = table.currentScopeId();
		REQUIRE(block_id.value == 2u);
		REQUIRE(context.scopeRecordCount() == table.scopeCount());
		REQUIRE(context.currentScopeId() == block_id);
		requireScopeRecordMatches(context, table, block_id);
		CHECK(context.scopeRecord(block_id).parent_id.value == 1u);
		CHECK(context.scopeRecord(block_id).scope_type == ScopeType::Block);

		const StringHandle ns_name = StringTable::getOrInternStringHandle("ScopeRecordNs");
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		table.enter_namespace(ns_handle);
		const ScopeId namespace_id = table.currentScopeId();
		REQUIRE(namespace_id.value == 3u);
		REQUIRE(context.scopeRecordCount() == 3u);
		REQUIRE(context.currentScopeId() == namespace_id);
		requireScopeRecordMatches(context, table, namespace_id);
		CHECK(context.scopeRecord(namespace_id).scope_type == ScopeType::Namespace);
		CHECK(context.scopeRecord(namespace_id).namespace_handle == ns_handle);

		table.exit_scope();
		CHECK(table.currentScopeId() == block_id);
		CHECK(context.currentScopeId() == block_id);
		CHECK(context.scopeRecordCount() == 3u);
		CHECK(table.scopeCount() == 3u);
		requireScopeRecordMatches(context, table, namespace_id);

		table.exit_scope();
		CHECK(table.currentScopeId().value == 1u);
		CHECK(context.currentScopeId().value == 1u);
		CHECK(context.scopeRecordCount() == 3u);

		table.enter_scope(ScopeType::Function);
		const ScopeId function_id = table.currentScopeId();
		REQUIRE(function_id.value == 4u);
		REQUIRE(context.scopeRecordCount() == 4u);
		requireScopeRecordMatches(context, table, function_id);
		CHECK(context.scopeRecord(function_id).scope_type == ScopeType::Function);

		table.clear();
		CHECK(table.scopeCount() == 1u);
		CHECK(context.scopeRecordCount() == 1u);
		CHECK(context.currentScopeId().value == 1u);
		requireScopeRecordMatches(context, table, ScopeId{1});
		CHECK(context.findScopeRecord(block_id) == nullptr);
	}

	TEST_CASE("lookup reads ScopeRecord metadata when persistent publication is enabled") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();

		const StringHandle ns_name = StringTable::getOrInternStringHandle("LookupScopeRecordNs");
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		table.enter_namespace(ns_handle);
		const ScopeId namespace_scope_id = table.currentScopeId();

		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token id_token(Token::Type::Identifier, std::string_view("scope_record_lookup_probe"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode node = ASTNode::emplace_node<DeclarationNode>(int_type, id_token);
		REQUIRE(table.insert(std::string_view("scope_record_lookup_probe"), node));

		const std::optional<ASTNode> found = table.lookup("scope_record_lookup_probe");
		REQUIRE(found.has_value());
		CHECK(found->is<DeclarationNode>());
		CHECK(table.get_current_namespace_handle() == ns_handle);

		table.mutateLegacyScopeMetadataForTest(
			namespace_scope_id,
			ScopeType::Block,
			ScopeId{99},
			99u,
			NamespaceHandle{NamespaceHandle::INVALID_HANDLE});
		CHECK(table.legacyScopeMetadata(namespace_scope_id).scope_type == ScopeType::Block);

		const std::optional<ASTNode> found_after_poison = table.lookup("scope_record_lookup_probe");
		REQUIRE(found_after_poison.has_value());
		CHECK(found_after_poison->is<DeclarationNode>());
		CHECK(table.get_current_namespace_handle() == ns_handle);

		const std::vector<ASTNode> overloads = table.lookup_all("scope_record_lookup_probe");
		REQUIRE(overloads.size() == 1u);
		CHECK(overloads[0].is<DeclarationNode>());
	}

	TEST_CASE("insert enter and exit read ScopeRecord metadata when persistent publication is enabled") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();

		const StringHandle ns_name = StringTable::getOrInternStringHandle("InsertScopeRecordNs");
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		table.enter_namespace(ns_handle);
		const ScopeId namespace_scope_id = table.currentScopeId();

		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token id_token(Token::Type::Identifier, std::string_view("insert_scope_record_probe"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode node = ASTNode::emplace_node<DeclarationNode>(int_type, id_token);
		REQUIRE(table.insert(std::string_view("insert_scope_record_probe"), node));

		table.mutateLegacyScopeMetadataForTest(
			namespace_scope_id,
			ScopeType::Block,
			ScopeId{99},
			99u,
			NamespaceHandle{NamespaceHandle::INVALID_HANDLE});

		Token id_token2(Token::Type::Identifier, std::string_view("insert_scope_record_probe2"), 1, 2, 0);
		ASTNode node2 = ASTNode::emplace_node<DeclarationNode>(int_type, id_token2);
		REQUIRE(table.insert(std::string_view("insert_scope_record_probe2"), node2));
		REQUIRE(table.lookup("insert_scope_record_probe2").has_value());

		table.enter_scope(ScopeType::Block);
		const ScopeId block_scope_id = table.currentScopeId();
		table.mutateLegacyScopeMetadataForTest(
			block_scope_id,
			ScopeType::Function,
			ScopeId{99},
			99u,
			NamespaceHandle{NamespaceHandle::INVALID_HANDLE});
		table.exit_scope();
		CHECK(table.currentScopeId() == namespace_scope_id);
		CHECK(table.get_current_scope_type() == ScopeType::Namespace);

		table.mutateLegacyScopeMetadataForTest(
			namespace_scope_id,
			ScopeType::Namespace,
			ScopeId{1},
			999u,
			ns_handle);
		table.enter_scope(ScopeType::Function);
		const ScopeId function_scope_id = table.currentScopeId();
		CHECK(context.scopeRecord(function_scope_id).depth ==
			  context.scopeRecord(namespace_scope_id).depth + 1u);
		CHECK(table.activeScopeDepth() == context.scopeRecord(function_scope_id).depth);
	}

	TEST_CASE("DeclarationBuilder publication reads ScopeRecord metadata when persistent publication is enabled") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		table.enablePersistentScopePublication();

		const StringHandle ns_name = StringTable::getOrInternStringHandle("PublicationScopeRecordNs");
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		table.enter_namespace(ns_handle);
		const ScopeId namespace_scope_id = table.currentScopeId();

		table.mutateLegacyScopeMetadataForTest(
			namespace_scope_id,
			ScopeType::Block,
			ScopeId{99},
			99u,
			NamespaceHandle{NamespaceHandle::INVALID_HANDLE});

		const StringHandle name = StringTable::getOrInternStringHandle("publication_scope_record_probe");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			namespace_scope_id,
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
		REQUIRE_FALSE(prepared.isRejected());

		const PublishResult published = builder.publishFunction(request, table);
		CHECK(published.status == PublishStatus::Created);
		REQUIRE(published.entity_id);
		CHECK(builder.entity(published.entity_id).owner_id == ownerIdFromNamespaceHandle(ns_handle));
	}

	TEST_CASE("DeclarationBuilder prepareFunctionPublication rejects absent ScopeId without throwing") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const StringHandle name =
			StringTable::getOrInternStringHandle("decl_builder_absent_scope");
		const FunctionDeclRequest invalid = makeFunctionDeclRequest(
			ScopeId{},
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.prepareFunctionPublication(invalid, table).isRejected());
	}

	TEST_CASE("DeclarationBuilder prepareFunctionPublication rejects block scope without throwing") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		table.enablePersistentScopePublication();
		table.enter_scope(ScopeType::Block);
		const ScopeId block_scope_id = table.currentScopeId();
		const StringHandle name =
			StringTable::getOrInternStringHandle("decl_builder_block_scope_fn");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			block_scope_id,
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.prepareFunctionPublication(request, table).isRejected());
	}

	TEST_CASE("DeclarationBuilder prepareFunctionPublication throws on stale ScopeId") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		table.enablePersistentScopePublication();
		const StringHandle name =
			StringTable::getOrInternStringHandle("decl_builder_stale_scope");
		const FunctionDeclRequest invalid = makeFunctionDeclRequest(
			ScopeId{999},
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK_THROWS_AS(builder.prepareFunctionPublication(invalid, table), InternalError);
	}

	TEST_CASE("SymbolTable enter_scope without an active FrontendContext still succeeds") {
		CHECK(FrontendContext::active() == nullptr);
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		CHECK(table.currentScopeId().value == 2u);
		CHECK(table.scopeCount() == 2u);
		table.exit_scope();
		CHECK(table.currentScopeId().value == 1u);
		CHECK(table.scopeCount() == 2u);
	}

	TEST_CASE("SymbolTable enablePersistentScopePublication requires an active FrontendContext") {
		SymbolTable table;
		bool threw = false;
		try {
			table.enablePersistentScopePublication();
		} catch (const InternalError&) {
			threw = true;
		}
		CHECK(threw);
		table.enter_scope(ScopeType::Block);
		CHECK(table.scopeCount() == 2u);
	}

	TEST_CASE("a second SymbolTable does not publish into the active FrontendContext") {
		FrontendContext context;
		SymbolTable publisher;
		publisher.enablePersistentScopePublication();
		publisher.enter_scope(ScopeType::Block);
		const std::size_t published = context.scopeRecordCount();
		REQUIRE(published == 2u);

		SymbolTable other;
		other.enter_scope(ScopeType::Function);
		other.enter_scope(ScopeType::Block);
		other.exit_scope();
		CHECK(context.scopeRecordCount() == published);
		CHECK(context.currentScopeId().value == 2u);
		CHECK(other.scopeCount() == 3u);
	}

	TEST_CASE("nested FrontendContext seeds its own ScopeRecord arena") {
		FrontendContext outer;
		SymbolTable outer_table;
		outer_table.enablePersistentScopePublication();
		outer_table.enter_scope(ScopeType::Block);
		REQUIRE(outer.scopeRecordCount() == 2u);
		{
			FrontendContext inner;
			CHECK(FrontendContext::active() == &inner);
			CHECK(inner.scopeRecordCount() == 1u);
			CHECK(outer.scopeRecordCount() == 2u);
			SymbolTable inner_table;
			inner_table.enablePersistentScopePublication();
			inner_table.enter_scope(ScopeType::Function);
			CHECK(inner.scopeRecordCount() == 2u);
			CHECK(inner.currentScopeId().value == 2u);
			CHECK(outer.scopeRecordCount() == 2u);
			CHECK(outer.currentScopeId().value == 2u);
		}
		CHECK(FrontendContext::active() == &outer);
		CHECK(outer.scopeRecordCount() == 2u);
		CHECK(outer.currentScopeId().value == 2u);
	}

	TEST_CASE("outer SymbolTable lookup uses its bound ScopeRecord arena under nested FrontendContext") {
		FrontendContext outer;
		SymbolTable outer_table;
		outer_table.enablePersistentScopePublication();

		const StringHandle ns_name = StringTable::getOrInternStringHandle("NestedLookupOuterNs");
		NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		outer_table.enter_namespace(ns_handle);

		Token type_token(Token::Type::Identifier, std::string_view("int"), 1, 1, 0);
		Token id_token(Token::Type::Identifier, std::string_view("nested_outer_lookup_probe"), 1, 1, 0);
		TypeSpecifierNode int_type(
			TypeCategory::Int, TypeQualifier::None, 32, type_token, CVQualifier::None);
		ASTNode node = ASTNode::emplace_node<DeclarationNode>(int_type, id_token);
		REQUIRE(outer_table.insert(std::string_view("nested_outer_lookup_probe"), node));
		REQUIRE(outer_table.lookup("nested_outer_lookup_probe").has_value());

		{
			FrontendContext inner;
			SymbolTable inner_table;
			inner_table.enablePersistentScopePublication();
			inner_table.enter_scope(ScopeType::Block);
			REQUIRE(FrontendContext::active() == &inner);
			REQUIRE(inner.scopeRecordCount() == 2u);
			REQUIRE(outer.scopeRecordCount() == 2u);

			const std::optional<ASTNode> found = outer_table.lookup("nested_outer_lookup_probe");
			REQUIRE(found.has_value());
			CHECK(found->is<DeclarationNode>());

			const std::vector<ASTNode> overloads = outer_table.lookup_all("nested_outer_lookup_probe");
			REQUIRE(overloads.size() == 1u);
			CHECK(overloads[0].is<DeclarationNode>());
		}
	}

	TEST_CASE("persistent ScopeId divergence from the arena is an InternalError") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();
		table.enter_scope(ScopeType::Block);
		context.resetPersistentScopes();
		REQUIRE(context.scopeRecordCount() == 1u);
		REQUIRE(table.scopeCount() == 2u);
		bool threw = false;
		try {
			table.enter_scope(ScopeType::Function);
		} catch (const InternalError&) {
			threw = true;
		}
		CHECK(threw);
	}

	TEST_CASE("SymbolTable enablePersistentScopePublication requires a global-only table and arena") {
		FrontendContext context;
		SymbolTable table;
		table.enter_scope(ScopeType::Block);
		bool threw_after_enter = false;
		try {
			table.enablePersistentScopePublication();
		} catch (const InternalError&) {
			threw_after_enter = true;
		}
		CHECK(threw_after_enter);

		SymbolTable publisher;
		publisher.enablePersistentScopePublication();
		publisher.enter_scope(ScopeType::Function);
		REQUIRE(context.scopeRecordCount() == 2u);
		SymbolTable too_late;
		bool threw_busy_context = false;
		try {
			too_late.enablePersistentScopePublication();
		} catch (const InternalError&) {
			threw_busy_context = true;
		}
		CHECK(threw_busy_context);
	}

	TEST_CASE("SymbolTable publication binding is cleared when bound FrontendContext is destroyed") {
		SymbolTable table;
		{
			FrontendContext context;
			table.enablePersistentScopePublication();
			table.enter_scope(ScopeType::Block);
			REQUIRE(table.persistentScopePublicationEnabled());
			REQUIRE(context.scopeRecordCount() == 2u);
		}
		CHECK_FALSE(table.persistentScopePublicationEnabled());
		CHECK(table.scopeCount() == 2u);
		CHECK(readScopeMetadata(table, ScopeId{2}).scope_type == ScopeType::Block);
	}

	static_assert(!std::is_copy_constructible_v<SymbolTable>);
	static_assert(!std::is_copy_assignable_v<SymbolTable>);
	static_assert(!std::is_move_constructible_v<SymbolTable>);
	static_assert(!std::is_move_assignable_v<SymbolTable>);
	static_assert(std::is_nothrow_destructible_v<SymbolTable>);

	TEST_CASE("SymbolTable reset unbinds and resets state and supports rebinding") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		SymbolTable table;
		table.enablePersistentScopePublication();
		table.enter_scope(ScopeType::Block);
		REQUIRE(table.scopeCount() == 2u);
		REQUIRE(context.scopeRecordCount() == 2u);
		table.setDiagnosticEngine(context.diagnostics());

		table.reset();
		CHECK(table.scopeCount() == 1u);
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK_FALSE(table.persistentScopePublicationEnabled());
		CHECK(table.persistentScopePublicationContext() == nullptr);
		CHECK(context.scopeRecordCount() == 2u);

		bindPersistentScopePublication(table);
		auto transaction = context.beginScratchTransaction();
		table.enter_scope(ScopeType::Block);
		CHECK_THROWS_AS(table.reset(), InternalError);
		CHECK(table.persistentScopePublicationContext() == &context);
		CHECK(table.currentScopeId() == context.currentScopeId());
		transaction.rollback();
		CHECK(table.currentScopeId() == ScopeId{1});
		CHECK(context.currentScopeId() == ScopeId{1});

		table.reset();
		CHECK(table.persistentScopePublicationContext() == nullptr);
		FrontendContext fresh_context;
		ScratchTransactionParserFixture parser_fixture_fresh_context(fresh_context);
		table.enablePersistentScopePublication();
		auto fresh_transaction = fresh_context.beginScratchTransaction();
		table.enter_scope(ScopeType::Function);
		fresh_transaction.commit();
		CHECK(table.currentScopeId() == fresh_context.currentScopeId());
		CHECK(table.scopeCount() == 2u);
	}

	TEST_CASE("Resetting an idle bound SymbolTable preserves shared owner scopes") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		SymbolTable owner;
		SymbolTable idle_table;
		owner.enablePersistentScopePublication();
		bindPersistentScopePublication(idle_table);
		owner.enter_scope(ScopeType::Block);
		REQUIRE(context.scopeRecordCount() == 2u);
		REQUIRE(owner.currentScopeId() == ScopeId{2});

		idle_table.reset();
		CHECK(context.scopeRecordCount() == 2u);
		CHECK(context.currentScopeId() == ScopeId{2});
		CHECK(owner.currentScopeId() == ScopeId{2});
		CHECK(owner.persistentScopePublicationContext() == &context);

		auto transaction = context.beginScratchTransaction();
		owner.enter_scope(ScopeType::Function);
		CHECK(owner.currentScopeId() == ScopeId{3});
		transaction.rollback();
		CHECK(owner.currentScopeId() == ScopeId{2});
		CHECK(context.currentScopeId() == ScopeId{2});
	}

	TEST_CASE("Rejected idle bound scope entries leave shared publication unchanged") {
		auto verifyRejectedEntry = [](int entry_kind) {
			const size_t namespace_depth = gNamespaceRegistry.beginPublicationTransaction();
			auto namespace_rollback = ScopeGuard([namespace_depth]() {
				gNamespaceRegistry.rollbackPublicationTransaction(namespace_depth);
			});
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			SymbolTable owner;
			SymbolTable idle;
			owner.enablePersistentScopePublication();
			bindPersistentScopePublication(idle);
			owner.enter_scope(ScopeType::Block);
			REQUIRE(context.scopeRecordCount() == 2u);
			const ScopeId owner_scope = owner.currentScopeId();
			const StringHandle name = StringTable::getOrInternStringHandle("idle_scope_entry_namespace");
			const NamespaceHandle existing = gNamespaceRegistry.getOrCreateNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, name);
			REQUIRE_FALSE(gNamespaceRegistry.isDeclared(existing));
			const size_t namespace_count = gNamespaceRegistry.currentSize();
			if (entry_kind == 0) CHECK_THROWS_AS(idle.enter_scope(ScopeType::Block), InternalError);
			if (entry_kind == 1) CHECK_THROWS_AS(idle.enter_namespace(existing), InternalError);
			if (entry_kind == 2) CHECK_THROWS_AS(idle.enter_namespace(std::string_view("idle_scope_entry_new_namespace")), InternalError);
			CHECK(gNamespaceRegistry.currentSize() == namespace_count);
			CHECK_FALSE(gNamespaceRegistry.isDeclared(existing));
			REQUIRE(idle.scopeCount() == 1u);
			CHECK(idle.currentScopeId() == ScopeId{1});
			CHECK_THROWS_AS(idle.legacyScopeMetadata(ScopeId{2}), InternalError);
			CHECK(context.scopeRecordCount() == 2u);
			CHECK(context.currentScopeId() == owner_scope);
			CHECK(owner.currentScopeId() == owner_scope);
			{
				auto outer = context.beginScratchTransaction();
				owner.enter_scope(ScopeType::Function);
				{
					auto inner = context.beginScratchTransaction();
					owner.enter_scope(ScopeType::Block);
					inner.rollback();
				}
				CHECK(owner.currentScopeId() == ScopeId{3});
				outer.rollback();
			}
			CHECK(owner.currentScopeId() == owner_scope);
			CHECK(context.currentScopeId() == owner_scope);
		};
		SUBCASE("Block scope") { verifyRejectedEntry(0); }
		SUBCASE("Existing namespace handle") { verifyRejectedEntry(1); }
		SUBCASE("New namespace spelling") { verifyRejectedEntry(2); }
	}

	TEST_CASE("Rejected idle bound entries remain atomic after deep owner growth") {
		FrontendContext context;
		SymbolTable owner;
		SymbolTable idle;
		owner.enablePersistentScopePublication();
		bindPersistentScopePublication(idle);
		for (uint32_t index = 0; index < 1024; ++index) owner.enter_scope(ScopeType::Block);
		REQUIRE(context.scopeRecordCount() == 1025u);
		const ScopeId owner_scope = owner.currentScopeId();
		for (uint32_t attempt = 0; attempt < 24; ++attempt) {
			CHECK_THROWS_AS(idle.enter_scope(ScopeType::Block), InternalError);
			CHECK(idle.scopeCount() == 1u);
			CHECK(idle.currentScopeId() == ScopeId{1});
			CHECK_THROWS_AS(idle.legacyScopeMetadata(ScopeId{2}), InternalError);
			CHECK(context.scopeRecordCount() == 1025u);
			CHECK(context.currentScopeId() == owner_scope);
			CHECK(owner.currentScopeId() == owner_scope);
		}
	}

	TEST_CASE("Destroyed SymbolTable address reuse does not enlist a fresh table in stale journals") {
		auto checkAddressReuse = [](bool rollback, bool nested) {
			std::optional<SymbolTable> slot;
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			slot.emplace();
			slot->enablePersistentScopePublication();
			slot.reset();
			slot.emplace();
			auto outer = context.beginScratchTransaction();
			if (nested) {
				auto inner = context.beginScratchTransaction();
				CHECK_NOTHROW(slot->clear());
				if (rollback) inner.rollback();
				else inner.commit();
			}
			CHECK_NOTHROW(slot->clear());
			if (rollback) outer.rollback();
			else outer.commit();
		};
		checkAddressReuse(false, false);
		checkAddressReuse(true, false);
		checkAddressReuse(false, true);
		checkAddressReuse(true, true);
	}

	TEST_CASE("Surviving SymbolTable can rebind after FrontendContext teardown") {
		SymbolTable table;
		{
			FrontendContext context;
			table.enablePersistentScopePublication();
			REQUIRE(table.persistentScopePublicationEnabled());
		}
		CHECK_FALSE(table.persistentScopePublicationEnabled());
		CHECK(table.persistentScopePublicationContext() == nullptr);
		FrontendContext fresh_context;
		ScratchTransactionParserFixture parser_fixture_fresh_context(fresh_context);
		table.enablePersistentScopePublication();
		CHECK(table.persistentScopePublicationEnabled());
		CHECK(table.persistentScopePublicationContext() == &fresh_context);
		auto transaction = fresh_context.beginScratchTransaction();
		table.enter_scope(ScopeType::Block);
		transaction.commit();
		CHECK(table.currentScopeId() == fresh_context.currentScopeId());
		CHECK_NOTHROW(table.clear());
	}

	TEST_CASE("SymbolTable destruction during nested frontend transactions leaves no stale binding") {
		auto run = [](bool rollback) {
			std::optional<SymbolTable> slot;
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			slot.emplace();
			slot->enablePersistentScopePublication();
			auto outer = context.beginScratchTransaction();
			{
				auto inner = context.beginScratchTransaction();
				slot.reset();
				slot.emplace();
				CHECK_NOTHROW(slot->clear());
				if (rollback) inner.rollback();
				else inner.commit();
			}
			CHECK_NOTHROW(slot->clear());
			if (rollback) outer.rollback();
			else outer.commit();
		};
		run(false);
		run(true);
	}

	TEST_CASE("Many SymbolTable lifetimes close frontend journals without stale pointers") {
		auto checkTransactionClose = [](bool rollback) {
			std::deque<SymbolTable> tables;
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			for (size_t index = 0; index < 1024; ++index) {
				tables.emplace_back();
				tables.back().enablePersistentScopePublication();
			}
			auto transaction = context.beginScratchTransaction();
			tables.clear();
			if (rollback) transaction.rollback();
			else transaction.commit();
		};
		checkTransactionClose(false);
		checkTransactionClose(true);

		std::deque<SymbolTable> surviving_tables;
		{
			FrontendContext context;
			ScratchTransactionParserFixture parser_fixture_context(context);
			for (size_t index = 0; index < 1024; ++index) {
				surviving_tables.emplace_back();
				surviving_tables.back().enablePersistentScopePublication();
			}
		}
		CHECK(std::all_of(surviving_tables.begin(), surviving_tables.end(), [](const SymbolTable& table) {
			return !table.persistentScopePublicationEnabled();
		}));
	}

	TEST_CASE("bindPersistentScopePublication resyncs an already-published table") {
		FrontendContext context;
		SymbolTable table;
		table.enablePersistentScopePublication();
		table.enter_scope(ScopeType::Block);
		table.enter_scope(ScopeType::Function);
		REQUIRE(context.scopeRecordCount() == 3u);
		REQUIRE(table.scopeCount() == 3u);

		bindPersistentScopePublication(table);

		CHECK(table.persistentScopePublicationEnabled());
		CHECK(table.currentScopeId().value == 1u);
		CHECK(table.scopeCount() == 1u);
		CHECK(context.scopeRecordCount() == 1u);
		CHECK(context.currentScopeId().value == 1u);
	}

	TEST_CASE("Parser parse publishes gSymbolTable scopes into the active FrontendContext") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		FrontendContext context;
		const std::string code = "int main() { return 0; }";
		CompileContext test_context;
		test_context.setInputFile("scope_record_parse_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		CHECK(gSymbolTable.persistentScopePublicationEnabled());
		CHECK(context.scopeRecordCount() == gSymbolTable.scopeCount());
		CHECK(context.scopeRecordCount() > 1u);
		CHECK(context.currentScopeId() == gSymbolTable.currentScopeId());
		requireScopeRecordMatches(context, gSymbolTable, gSymbolTable.currentScopeId());
	}

	TEST_CASE("ChunkedVector reports used and reserved arena bytes") {
		ChunkedVector<DeclarationRecord, DeclarationBuilder::kDeclarationArenaChunkSize> arena;
		CHECK(arena.usedBytes() == 0);
		CHECK(arena.reservedBytes() == 0);

		DeclarationRecord record{};
		record.id = DeclId{1};
		arena.push_back(record);
		CHECK(arena.usedBytes() == sizeof(DeclarationRecord));
		CHECK(arena.reservedBytes() ==
			  static_cast<uint64_t>(DeclarationBuilder::kDeclarationArenaChunkSize) * sizeof(DeclarationRecord));
		CHECK(arena.reservedBytes() >= arena.usedBytes());

		arena.pop_back();
		CHECK(arena.usedBytes() == 0);
		CHECK(arena.reservedBytes() ==
			  static_cast<uint64_t>(DeclarationBuilder::kDeclarationArenaChunkSize) * sizeof(DeclarationRecord));
		CHECK(arena.peakUsedBytes() == sizeof(DeclarationRecord));
	}

	TEST_CASE("ChunkedAnyVector reports used and reserved arena bytes") {
		constexpr uint32_t kTestChunkSize = 256;
		ChunkedAnyVector<kTestChunkSize> storage;
		CHECK(storage.usedBytes() == 0);
		CHECK(storage.reservedBytes() == 0);

		TemplateEnvironmentSnapshotNode& node = storage.emplace_back<TemplateEnvironmentSnapshotNode>();
		(void)node;
		CHECK(storage.usedBytes() >= sizeof(TemplateEnvironmentSnapshotNode));
		CHECK(storage.reservedBytes() >= kTestChunkSize);
		CHECK(storage.reservedBytes() >= storage.usedBytes());
	}

	TEST_CASE("FrontendContext semantic domain bytes track declaration arenas") {
		FrontendContext context;
		context.refreshSemanticDomainStats();
		CHECK(context.domainStats(AllocationDomain::Semantic).current_bytes == 0);
		CHECK(context.domainStats(AllocationDomain::Semantic).reserved_bytes == 0);
		CHECK(context.domainStats(AllocationDomain::Ir).current_bytes == 0);

		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("domain_bytes_first");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{10},
			TelemetryTypeId{20},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder.publishFunction(request, table).status == PublishStatus::Created);

		context.refreshSemanticDomainStats();
		const DomainByteStats semantic = context.domainStats(AllocationDomain::Semantic);
		const uint64_t expected_used = sizeof(DeclarationRecord) + sizeof(EntityRecord);
		const uint64_t expected_reserved =
			static_cast<uint64_t>(DeclarationBuilder::kDeclarationArenaChunkSize) * sizeof(DeclarationRecord) +
			static_cast<uint64_t>(DeclarationBuilder::kEntityArenaChunkSize) * sizeof(EntityRecord);
		CHECK(semantic.current_bytes == expected_used);
		CHECK(semantic.peak_bytes == expected_used);
		CHECK(semantic.reserved_bytes == expected_reserved);
		CHECK(semantic.peak_reserved_bytes == expected_reserved);
		CHECK(builder.declarationArenaUsedBytes() == sizeof(DeclarationRecord));
		CHECK(builder.entityArenaUsedBytes() == sizeof(EntityRecord));
	}

	TEST_CASE("FrontendContext semantic domain peak survives publication rollback") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("domain_bytes_rollback");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{11},
			TelemetryTypeId{21},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);

		{
			PublicationTransaction transaction(builder);
			PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
			REQUIRE_FALSE(prepared.isRejected());
			REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
			transaction.rollback();
		}

		context.refreshSemanticDomainStats();
		const DomainByteStats semantic = context.domainStats(AllocationDomain::Semantic);
		CHECK(semantic.current_bytes == 0);
		CHECK(semantic.peak_bytes == sizeof(DeclarationRecord) + sizeof(EntityRecord));
		CHECK(semantic.reserved_bytes ==
			  static_cast<uint64_t>(DeclarationBuilder::kDeclarationArenaChunkSize) * sizeof(DeclarationRecord) +
			  static_cast<uint64_t>(DeclarationBuilder::kEntityArenaChunkSize) * sizeof(EntityRecord));
		CHECK(semantic.peak_reserved_bytes == semantic.reserved_bytes);
	}

	TEST_CASE("FrontendContext syntax domain bytes track the legacy AST bridge") {
		FrontendContext context;
		context.refreshSyntaxDomainStats();
		const uint64_t used_before = context.domainStats(AllocationDomain::Syntax).current_bytes;
		const uint64_t reserved_before = context.domainStats(AllocationDomain::Syntax).reserved_bytes;
		const std::size_t objects_before = gChunkedAnyStorage.size();

		TemplateEnvironmentSnapshotNode& node =
			gChunkedAnyStorage.emplace_back<TemplateEnvironmentSnapshotNode>();
		(void)node;

		context.refreshSyntaxDomainStats();
		const DomainByteStats syntax = context.domainStats(AllocationDomain::Syntax);
		CHECK(gChunkedAnyStorage.size() == objects_before + 1);
		CHECK(syntax.current_bytes > used_before);
		CHECK(syntax.peak_bytes >= syntax.current_bytes);
		CHECK(syntax.reserved_bytes >= reserved_before);
		CHECK(syntax.reserved_bytes >= syntax.current_bytes);
		CHECK(context.domainStats(AllocationDomain::Ir).current_bytes == 0);
	}

	TEST_CASE("FrontendContext syntax AST family counts classify legacy bridge objects") {
		FrontendContext context;
		context.refreshSyntaxAstFamilyCounts();
		const std::array<uint64_t, static_cast<std::size_t>(SyntaxAstFamily::Count)> before =
			context.syntaxAstFamilyCounts();

		TemplateEnvironmentSnapshotNode& template_node =
			gChunkedAnyStorage.emplace_back<TemplateEnvironmentSnapshotNode>();
		(void)template_node;
		BlockNode& block_node = gChunkedAnyStorage.emplace_back<BlockNode>();
		(void)block_node;

		context.refreshSyntaxAstFamilyCounts();
		const std::array<uint64_t, static_cast<std::size_t>(SyntaxAstFamily::Count)> after =
			context.syntaxAstFamilyCounts();
		CHECK(after[static_cast<std::size_t>(SyntaxAstFamily::Template)] ==
			  before[static_cast<std::size_t>(SyntaxAstFamily::Template)] + 1);
		CHECK(after[static_cast<std::size_t>(SyntaxAstFamily::Statement)] ==
			  before[static_cast<std::size_t>(SyntaxAstFamily::Statement)] + 1);
		CHECK(classifySyntaxAstFamily(std::type_index(typeid(TemplateEnvironmentSnapshotNode))) ==
			  SyntaxAstFamily::Template);
		CHECK(classifySyntaxAstFamily(std::type_index(typeid(BlockNode))) == SyntaxAstFamily::Statement);
	}

	TEST_CASE("FrontendContext semantic declaration kind counts track DeclarationBuilder records") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();

		context.refreshSemanticDeclKindCounts();
		const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> before_decls =
			context.declarationKindCounts();
		const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> before_entities =
			context.entityKindCounts();
		const std::size_t declarator_interns_before = builder.telemetryDeclaratorInternCount();
		const std::size_t parameter_lists_before = builder.telemetryParameterListInternCount();

		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			StringTable::getOrInternStringHandle("semantic_telemetry_fn"),
			TelemetryTypeId{901},
			TelemetryTypeId{902},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		{
			PublicationTransaction transaction(builder);
			PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
			REQUIRE_FALSE(prepared.isRejected());
			REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
			transaction.commit();
		}

		context.refreshSemanticDeclKindCounts();
		const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> after_decls =
			context.declarationKindCounts();
		const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> after_entities =
			context.entityKindCounts();
		CHECK(after_decls[static_cast<std::size_t>(DeclKind::Function)] ==
			  before_decls[static_cast<std::size_t>(DeclKind::Function)] + 1);
		CHECK(after_entities[static_cast<std::size_t>(DeclKind::Function)] ==
			  before_entities[static_cast<std::size_t>(DeclKind::Function)] + 1);
		CHECK(builder.telemetryDeclaratorInternCount() >= declarator_interns_before);
		CHECK(builder.telemetryParameterListInternCount() >= parameter_lists_before);
		CHECK(declKindLabel(DeclKind::Function) == "function");
	}

	TEST_CASE("FrontendContext IR domain stats record lowering buffer bytes") {
		FrontendContext context;
		context.recordIrDomainStats(128, 256);
		const DomainByteStats ir = context.domainStats(AllocationDomain::Ir);
		CHECK(ir.current_bytes == 128);
		CHECK(ir.peak_bytes == 128);
		CHECK(ir.reserved_bytes == 256);
		CHECK(ir.peak_reserved_bytes == 256);

		context.recordIrDomainStats(64, 512);
		const DomainByteStats ir_after_drop = context.domainStats(AllocationDomain::Ir);
		CHECK(ir_after_drop.current_bytes == 64);
		CHECK(ir_after_drop.peak_bytes == 128);
		CHECK(ir_after_drop.reserved_bytes == 512);
		CHECK(ir_after_drop.peak_reserved_bytes == 512);
	}

	TEST_CASE("Legacy ChunkedAnyVector emplace_back enforces allow-list on storage") {
		requireLegacyAstChunkedAnyEmplaceAllowed<TemplateEnvironmentSnapshotNode, true>();
		LegacyAstChunkedAnyVector storage;
		TemplateEnvironmentSnapshotNode& node = storage.emplace_back<TemplateEnvironmentSnapshotNode>();
		(void)node;
		CHECK(isLegacyChunkedAnyStorageType<TemplateEnvironmentSnapshotNode>);
	}

	TEST_CASE("Legacy ChunkedAnyVector allow-list rejects new semantic record types") {
		struct ForbiddenNewSemanticRecord {
			uint32_t id;
		};
		static_assert(!isLegacyChunkedAnyStorageType<ForbiddenNewSemanticRecord>);
		static_assert(!isLegacyChunkedAnyStorageType<DeclarationRecord>);
		static_assert(!isLegacyChunkedAnyStorageType<EntityRecord>);
	}

	TEST_CASE("DeclarationBuilder creates DeclId and EntityId for first function") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_first");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{10},
			TelemetryTypeId{20},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult result = builder.publishFunction(request, table);
		CHECK(result.status == PublishStatus::Created);
		CHECK(result.decl_id.value == 1u);
		CHECK(result.entity_id.value == 1u);
		CHECK(builder.declarationCount() == 1u);
		CHECK(builder.entityCount() == 1u);
		CHECK(context.declarationCount() == 1u);
		CHECK(context.entityCount() == 1u);
		CHECK(sizeof(DeclarationRecord) == 32u);
		CHECK(sizeof(EntityRecord) == 32u);
		const DeclarationRecord& decl = builder.declaration(result.decl_id);
		CHECK(decl.entity_id == result.entity_id);
		CHECK_FALSE(decl.previous_decl_id);
		CHECK(decl.lexical_scope_id == global_scope);
		CHECK(decl.signature_id == TelemetryTypeId{10});
		CHECK(decl.return_type_id == TelemetryTypeId{20});
		CHECK(builder.entity(result.entity_id).owner_id == ownerIdFromNamespaceHandle(NamespaceRegistry::GLOBAL_NAMESPACE));
	}

	TEST_CASE("DeclarationBuilder creates DeclId and EntityId for first class") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_class_first");
		const ClassDeclRequest request {
			.lexical_scope_id = global_scope,
			.name = name,
			.is_definition = false,
		};
		const PublishResult result = builder.publishClass(request, table);
		CHECK(result.status == PublishStatus::Created);
		CHECK(result.decl_id.value == 1u);
		CHECK(result.entity_id.value == 1u);
		CHECK(builder.declarationCount() == 1u);
		CHECK(builder.entityCount() == 1u);
		const DeclarationRecord& decl = builder.declaration(result.decl_id);
		CHECK(decl.kind == static_cast<uint8_t>(DeclKind::Class));
		CHECK(decl.entity_id == result.entity_id);
		CHECK(decl.signature_id.value == 0u);
		CHECK(decl.return_type_id.value == 0u);
		CHECK(builder.entity(result.entity_id).kind == static_cast<uint8_t>(DeclKind::Class));
		CHECK(builder.entity(result.entity_id).first_decl_id == result.decl_id);
		CHECK(builder.entity(result.entity_id).latest_decl_id == result.decl_id);
	}

	TEST_CASE("Itanium plain nested owner recovery rejects unpublished kinds and dead enclosing entities") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		const DeclarationBuilder& readonly_builder = builder;
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, EntityId{}) == EntityId{});
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, EntityId{1}) == EntityId{});
		const ClassDeclRequest outer {
			.lexical_scope_id = global_scope,
			.name = StringTable::getOrInternStringHandle("nested_owner_guard_outer"),
			.is_definition = true,
		};
		const PublishResult outer_result = builder.publishClass(outer, table);
		REQUIRE(outer_result.status == PublishStatus::Created);
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, outer_result.entity_id) == EntityId{});
		const ClassDeclRequest nested {
			.lexical_scope_id = global_scope,
			.name = StringTable::getOrInternStringHandle("nested_owner_guard_inner"),
			.is_definition = true,
			.owner_id = ownerIdFromClassEntity(outer_result.entity_id),
		};
		const PublishResult nested_result = builder.publishClass(nested, table);
		REQUIRE(nested_result.status == PublishStatus::Created);
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, nested_result.entity_id) == outer_result.entity_id);
		const ClassDeclRequest variable {
			.lexical_scope_id = global_scope,
			.name = StringTable::getOrInternStringHandle("nested_owner_guard_variable"),
			.is_definition = false,
			.kind = DeclKind::Variable,
			.owner_id = ownerIdFromClassEntity(outer_result.entity_id),
		};
		const PublishResult variable_result = builder.publishVariable(variable, table);
		REQUIRE(variable_result.status == PublishStatus::Created);
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, variable_result.entity_id) == EntityId{});
		const ClassDeclRequest non_class_owner {
			.lexical_scope_id = global_scope,
			.name = StringTable::getOrInternStringHandle("nested_owner_guard_non_class_owner"),
			.is_definition = false,
			.owner_id = ownerIdFromClassEntity(variable_result.entity_id),
		};
		const PublishResult non_class_owner_result = builder.publishClass(non_class_owner, table);
		REQUIRE(non_class_owner_result.status == PublishStatus::Created);
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, non_class_owner_result.entity_id) == EntityId{});
		const ClassDeclRequest dangling {
			.lexical_scope_id = global_scope,
			.name = StringTable::getOrInternStringHandle("nested_owner_guard_dangling"),
			.is_definition = false,
			.owner_id = ownerIdFromClassEntity(EntityId{builder.entityCount() + 2u}),
		};
		const PublishResult dangling_result = builder.publishClass(dangling, table);
		REQUIRE(dangling_result.status == PublishStatus::Created);
		CHECK(NameMangling::tryGetPublishedEnclosingClassEntity(readonly_builder, dangling_result.entity_id) == EntityId{});
	}

	TEST_CASE("DeclarationBuilder merges compatible class redeclaration into one EntityId") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_class_redecl");
		const ClassDeclRequest forward {
			.lexical_scope_id = global_scope,
			.name = name,
			.is_definition = false,
		};
		const ClassDeclRequest definition {
			.lexical_scope_id = global_scope,
			.name = name,
			.is_definition = true,
		};
		const PublishResult first = builder.publishClass(forward, table);
		const PublishResult second = builder.publishClass(definition, table);
		CHECK(first.status == PublishStatus::Created);
		CHECK(second.status == PublishStatus::MergedRedeclaration);
		CHECK(second.entity_id == first.entity_id);
		CHECK(second.decl_id != first.decl_id);
		CHECK(builder.declarationCount() == 2u);
		CHECK(builder.entityCount() == 1u);
		CHECK(builder.entity(first.entity_id).first_decl_id == first.decl_id);
		CHECK(builder.entity(first.entity_id).latest_decl_id == second.decl_id);
		CHECK(builder.declaration(second.decl_id).previous_decl_id == first.decl_id);
	}

	TEST_CASE("Canonical TypeIds plan derived-to-base reference conversions") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct CanonicalBaseForBinding { int value; };\n"
			"struct CanonicalDerivedForBinding : public CanonicalBaseForBinding {};\n"
			"struct CanonicalPrivateDerivedForBinding : private CanonicalBaseForBinding {};\n"
			"struct CanonicalLeftForBinding : public CanonicalBaseForBinding {};\n"
			"struct CanonicalRightForBinding : public CanonicalBaseForBinding {};\n"
			"struct CanonicalAmbiguousDerivedForBinding : public CanonicalLeftForBinding, public CanonicalRightForBinding {};\n";
		CompileContext test_context;
		test_context.setInputFile("canonical_derived_to_base_reference_binding.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto base_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("CanonicalBaseForBinding"));
		const auto derived_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("CanonicalDerivedForBinding"));
		const auto private_derived_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("CanonicalPrivateDerivedForBinding"));
		const auto ambiguous_derived_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("CanonicalAmbiguousDerivedForBinding"));
		REQUIRE(base_type_info != getTypesByNameMap().end());
		REQUIRE(derived_type_info != getTypesByNameMap().end());
		REQUIRE(private_derived_type_info != getTypesByNameMap().end());
		REQUIRE(ambiguous_derived_type_info != getTypesByNameMap().end());

		auto make_reference_type = [](const TypeInfo& info,
			CVQualifier cv_qualifier,
			ReferenceQualifier reference_qualifier) {
			TypeSpecifierNode type(
				info.registeredTypeIndex().withCategory(TypeCategory::Struct),
				info.sizeInBits(), Token{}, cv_qualifier,
				ReferenceQualifier::None);
			tryBindPublishedTypeEntity(type);
			type.set_reference_qualifier(reference_qualifier);
			return type;
		};

		TypeSpecifierNode derived_lvalue = make_reference_type(
			*derived_type_info->second, CVQualifier::None,
			ReferenceQualifier::LValueReference);
		TypeSpecifierNode base_lvalue_reference = make_reference_type(
			*base_type_info->second, CVQualifier::None,
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> public_lvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(derived_lvalue, base_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(public_lvalue_plan.has_value());
		CHECK(public_lvalue_plan->is_valid);
		CHECK(public_lvalue_plan->rank == ConversionRank::Conversion);
		CHECK(public_lvalue_plan->kind == StandardConversionKind::DerivedToBase);

		TypeSpecifierNode derived_rvalue = make_reference_type(
			*derived_type_info->second, CVQualifier::None,
			ReferenceQualifier::RValueReference);
		TypeSpecifierNode base_rvalue_reference = make_reference_type(
			*base_type_info->second, CVQualifier::None,
			ReferenceQualifier::RValueReference);
		const std::optional<ConversionPlan> public_rvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(derived_rvalue, base_rvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(public_rvalue_plan.has_value());
		CHECK(public_rvalue_plan->is_valid);
		CHECK(public_rvalue_plan->rank == ConversionRank::Conversion);
		CHECK(public_rvalue_plan->kind == StandardConversionKind::DerivedToBase);
		const std::optional<ConversionPlan> lvalue_to_base_rvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(derived_lvalue, base_rvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(lvalue_to_base_rvalue_plan.has_value());
		CHECK_FALSE(lvalue_to_base_rvalue_plan->is_valid);

		TypeSpecifierNode private_derived_lvalue = make_reference_type(
			*private_derived_type_info->second, CVQualifier::None,
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> private_base_plan =
			tryBuildCanonicalReferenceBindingPlan(private_derived_lvalue, base_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(private_base_plan.has_value());
		CHECK_FALSE(private_base_plan->is_valid);

		TypeSpecifierNode ambiguous_derived_lvalue = make_reference_type(
			*ambiguous_derived_type_info->second, CVQualifier::None,
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> ambiguous_base_plan =
			tryBuildCanonicalReferenceBindingPlan(ambiguous_derived_lvalue, base_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(ambiguous_base_plan.has_value());
		CHECK_FALSE(ambiguous_base_plan->is_valid);

		TypeSpecifierNode const_derived_lvalue = make_reference_type(
			*derived_type_info->second, CVQualifier::Const,
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> cv_removal_plan =
			tryBuildCanonicalReferenceBindingPlan(const_derived_lvalue, base_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(cv_removal_plan.has_value());
		CHECK_FALSE(cv_removal_plan->is_valid);
	}

	TEST_CASE("Canonical TypeIds plan standard-conversion reference temporaries") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		TypeSpecifierNode source_array(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const std::array<size_t, 1> extent{3};
		source_array.set_array_dimensions(extent);
		source_array.set_reference_qualifier(ReferenceQualifier::LValueReference);

		TypeSpecifierNode mutable_pointer_lvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		mutable_pointer_lvalue_reference.add_pointer_level(CVQualifier::Const);
		mutable_pointer_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> mutable_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_array, mutable_pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(mutable_pointer_plan.has_value());
		CHECK(mutable_pointer_plan->is_valid);
		CHECK(mutable_pointer_plan->rank == ConversionRank::ExactMatch);
		CHECK(mutable_pointer_plan->kind == StandardConversionKind::ArrayToPointer);

		TypeSpecifierNode const_pointer_lvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::Const);
		const_pointer_lvalue_reference.add_pointer_level(CVQualifier::Const);
		const_pointer_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> const_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_array, const_pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(const_pointer_plan.has_value());
		CHECK(const_pointer_plan->is_valid);
		CHECK(const_pointer_plan->rank == ConversionRank::QualificationAdjustment);
		CHECK(const_pointer_plan->kind == StandardConversionKind::ArrayToPointer);

		TypeSpecifierNode source_matrix(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const std::array<size_t, 2> matrix_extents{2, 3};
		source_matrix.set_array_dimensions(matrix_extents);
		source_matrix.set_reference_qualifier(ReferenceQualifier::LValueReference);
		TypeSpecifierNode pointer_to_row_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		pointer_to_row_reference.add_pointer_level(CVQualifier::Const);
		pointer_to_row_reference.set_pointee_array_declarator(true);
		const std::array<size_t, 1> row_extent{3};
		pointer_to_row_reference.set_pointee_array_dimensions(row_extent);
		pointer_to_row_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> matrix_decay_plan =
			tryBuildCanonicalReferenceBindingPlan(source_matrix, pointer_to_row_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(matrix_decay_plan.has_value());
		CHECK(matrix_decay_plan->is_valid);
		CHECK(matrix_decay_plan->rank == ConversionRank::ExactMatch);
		CHECK(matrix_decay_plan->kind == StandardConversionKind::ArrayToPointer);

		TypeSpecifierNode wrong_row_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		wrong_row_reference.add_pointer_level(CVQualifier::Const);
		wrong_row_reference.set_pointee_array_declarator(true);
		const std::array<size_t, 1> wrong_row_extent{4};
		wrong_row_reference.set_pointee_array_dimensions(wrong_row_extent);
		wrong_row_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> wrong_matrix_decay_plan =
			tryBuildCanonicalReferenceBindingPlan(source_matrix, wrong_row_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(wrong_matrix_decay_plan.has_value());
		CHECK_FALSE(wrong_matrix_decay_plan->is_valid);

		TypeSpecifierNode rvalue_pointer_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		rvalue_pointer_reference.add_pointer_level(CVQualifier::None);
		rvalue_pointer_reference.set_reference_qualifier(
			ReferenceQualifier::RValueReference);
		const std::optional<ConversionPlan> rvalue_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_array, rvalue_pointer_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(rvalue_pointer_plan.has_value());
		CHECK(rvalue_pointer_plan->is_valid);
		CHECK(rvalue_pointer_plan->rank == ConversionRank::ExactMatch);
		CHECK(rvalue_pointer_plan->kind == StandardConversionKind::ArrayToPointer);

		TypeSpecifierNode nonconst_pointer_lvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		nonconst_pointer_lvalue_reference.add_pointer_level(CVQualifier::None);
		nonconst_pointer_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> nonconst_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_array, nonconst_pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(nonconst_pointer_plan.has_value());
		CHECK_FALSE(nonconst_pointer_plan->is_valid);

		TypeSpecifierNode const_source_array(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::Const);
		const_source_array.set_array_dimensions(extent);
		const_source_array.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> cv_removal_array_plan =
			tryBuildCanonicalReferenceBindingPlan(const_source_array, mutable_pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(cv_removal_array_plan.has_value());
		CHECK_FALSE(cv_removal_array_plan->is_valid);

		TypeSpecifierNode direct_integer_lvalue(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		direct_integer_lvalue.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		TypeSpecifierNode direct_integer_rvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		direct_integer_rvalue_reference.set_reference_qualifier(
			ReferenceQualifier::RValueReference);
		const std::optional<ConversionPlan> direct_rvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(direct_integer_lvalue, direct_integer_rvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(direct_rvalue_plan.has_value());
		CHECK_FALSE(direct_rvalue_plan->is_valid);

		TypeSpecifierNode integer_lvalue(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		integer_lvalue.set_reference_qualifier(ReferenceQualifier::LValueReference);
		TypeSpecifierNode double_rvalue_reference(
			TypeCategory::Double, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		double_rvalue_reference.set_reference_qualifier(
			ReferenceQualifier::RValueReference);
		const std::optional<ConversionPlan> numeric_rvalue_temporary_plan =
			tryBuildCanonicalReferenceBindingPlan(integer_lvalue, double_rvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(numeric_rvalue_temporary_plan.has_value());
		CHECK(numeric_rvalue_temporary_plan->is_valid);
		CHECK(numeric_rvalue_temporary_plan->rank == ConversionRank::Conversion);
	}

	TEST_CASE("Canonical TypeIds plan nullptr pointer reference temporaries") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct CanonicalNullptrOwner { int value; };\n"
			"int parsedMemberPointerReference(int CanonicalNullptrOwner::* const&);\n"
			"int parsedConstPointeeMemberPointerReference(const int CanonicalNullptrOwner::*&);\n";
		CompileContext test_context;
		test_context.setInputFile("canonical_nullptr_reference_temporary.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		TypeSpecifierNode source_nullptr(
			TypeCategory::Nullptr, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		TypeSpecifierNode pointer_lvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		pointer_lvalue_reference.add_pointer_level(CVQualifier::Const);
		pointer_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> pointer_lvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(pointer_lvalue_plan.has_value());
		CHECK(pointer_lvalue_plan->is_valid);
		CHECK(pointer_lvalue_plan->rank == ConversionRank::Conversion);
		CHECK(pointer_lvalue_plan->kind == StandardConversionKind::PointerConversion);

		TypeSpecifierNode pointer_rvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		pointer_rvalue_reference.add_pointer_level(CVQualifier::None);
		pointer_rvalue_reference.set_reference_qualifier(
			ReferenceQualifier::RValueReference);
		const std::optional<ConversionPlan> pointer_rvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, pointer_rvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(pointer_rvalue_plan.has_value());
		CHECK(pointer_rvalue_plan->is_valid);
		CHECK(pointer_rvalue_plan->rank == ConversionRank::Conversion);
		CHECK(pointer_rvalue_plan->kind == StandardConversionKind::PointerConversion);

		TypeSpecifierNode pointer_nonconst_lvalue_reference(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		pointer_nonconst_lvalue_reference.add_pointer_level(CVQualifier::None);
		pointer_nonconst_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> pointer_nonconst_lvalue_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, pointer_nonconst_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(pointer_nonconst_lvalue_plan.has_value());
		CHECK_FALSE(pointer_nonconst_lvalue_plan->is_valid);

		TypeSpecifierNode integer_member_pointee(
			TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		TypeSpecifierNode member_pointer_lvalue_reference(
			TypeCategory::MemberObjectPointer, TypeQualifier::None, 64, Token{},
			CVQualifier::Const);
		member_pointer_lvalue_reference.set_member_class_name(
			StringTable::getOrInternStringHandle("CanonicalNullptrOwner"));
		member_pointer_lvalue_reference.set_member_object_pointee(
			&integer_member_pointee);
		tryBindPublishedMemberClassEntity(member_pointer_lvalue_reference);
		member_pointer_lvalue_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const std::optional<ConversionPlan> member_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, member_pointer_lvalue_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(member_pointer_plan.has_value());
		CHECK(member_pointer_plan->is_valid);
		CHECK(member_pointer_plan->rank == ConversionRank::Conversion);
		CHECK(member_pointer_plan->kind == StandardConversionKind::PointerConversion);

		const std::vector<ASTNode> parsed_overloads =
			gSymbolTable.lookup_all("parsedMemberPointerReference");
		REQUIRE(parsed_overloads.size() == 1u);
		const auto parsed_parameters =
			parsed_overloads[0].as<FunctionDeclarationNode>().parameter_nodes();
		REQUIRE(parsed_parameters.size() == 1u);
		TypeSpecifierNode parsed_member_pointer_type =
			parsed_parameters[0].as<DeclarationNode>().type_specifier_node();
		const CanonicalTypeImport parsed_member_pointer_import =
			importCanonicalType(context.canonicalTypes(), parsed_member_pointer_type);
		CHECK(parsed_member_pointer_import.status ==
			CanonicalTypeImportStatus::Supported);
		CHECK(parsed_member_pointer_type.is_lvalue_reference());
		const CanonicalTypeNode parsed_root =
			context.canonicalTypes().node(parsed_member_pointer_import.type);
		CHECK(parsed_root.kind == CanonicalTypeKind::LValueReference);
		const auto [parsed_referent, parsed_referent_cv] = stripCanonicalTopCv(
			context.canonicalTypes(), parsed_root.child);
		CHECK(context.canonicalTypes().node(parsed_referent).kind ==
			CanonicalTypeKind::MemberObjectPointer);
		CHECK((static_cast<uint8_t>(parsed_referent_cv) &
			static_cast<uint8_t>(CVQualifier::Const)) != 0);
		const TypeId parsed_member_pointee =
			context.canonicalTypes().node(parsed_referent).child;
		const auto [parsed_member_pointee_base, parsed_member_pointee_cv] =
			stripCanonicalTopCv(context.canonicalTypes(), parsed_member_pointee);
		CHECK(context.canonicalTypes().node(parsed_member_pointee_base).kind ==
			CanonicalTypeKind::Builtin);
		CHECK(context.canonicalTypes().node(parsed_member_pointee_base).builtin ==
			CanonicalBuiltinKind::Int);
		CHECK(parsed_member_pointee_cv == CVQualifier::None);
		const std::optional<ConversionPlan> parsed_member_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, parsed_member_pointer_type, CanonicalReferenceBindingContext::Argument);
		REQUIRE(parsed_member_pointer_plan.has_value());
		CHECK(parsed_member_pointer_plan->is_valid);
		CHECK(parsed_member_pointer_plan->kind ==
			StandardConversionKind::PointerConversion);

		const std::vector<ASTNode> const_pointee_overloads =
			gSymbolTable.lookup_all("parsedConstPointeeMemberPointerReference");
		REQUIRE(const_pointee_overloads.size() == 1u);
		const auto const_pointee_parameters =
			const_pointee_overloads[0].as<FunctionDeclarationNode>().parameter_nodes();
		REQUIRE(const_pointee_parameters.size() == 1u);
		const TypeSpecifierNode const_pointee_type =
			const_pointee_parameters[0].as<DeclarationNode>().type_specifier_node();
		const CanonicalTypeImport const_pointee_import =
			importCanonicalType(context.canonicalTypes(), const_pointee_type);
		REQUIRE(const_pointee_import.status == CanonicalTypeImportStatus::Supported);
		const CanonicalTypeNode const_pointee_root =
			context.canonicalTypes().node(const_pointee_import.type);
		REQUIRE(const_pointee_root.kind == CanonicalTypeKind::LValueReference);
		const CanonicalTypeNode const_pointee_member_pointer =
			context.canonicalTypes().node(const_pointee_root.child);
		REQUIRE(const_pointee_member_pointer.kind ==
			CanonicalTypeKind::MemberObjectPointer);
		const auto [const_pointee_base, const_pointee_cv] = stripCanonicalTopCv(
			context.canonicalTypes(), const_pointee_member_pointer.child);
		CHECK(context.canonicalTypes().node(const_pointee_base).kind ==
			CanonicalTypeKind::Builtin);
		CHECK((static_cast<uint8_t>(const_pointee_cv) &
			static_cast<uint8_t>(CVQualifier::Const)) != 0);
		const std::optional<ConversionPlan> const_pointee_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, const_pointee_type, CanonicalReferenceBindingContext::Argument);
		REQUIRE(const_pointee_plan.has_value());
		CHECK_FALSE(const_pointee_plan->is_valid);

		FunctionSignature function_signature;
		function_signature.return_type_index = nativeTypeIndex(TypeCategory::Int);
		TypeSpecifierNode function_pointer_reference(
			TypeCategory::FunctionPointer, TypeQualifier::None, 64, Token{},
			CVQualifier::None);
		function_pointer_reference.set_function_signature(function_signature);
		function_pointer_reference.add_pointer_level(CVQualifier::Const);
		function_pointer_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const CanonicalTypeImport function_pointer_import = importCanonicalType(
			context.canonicalTypes(), function_pointer_reference);
		REQUIRE(function_pointer_import.status == CanonicalTypeImportStatus::Supported);
		const std::optional<ConversionPlan> function_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, function_pointer_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(function_pointer_plan.has_value());
		CHECK(function_pointer_plan->is_valid);
		CHECK(function_pointer_plan->kind ==
			StandardConversionKind::PointerConversion);

		FunctionSignature member_function_signature;
		member_function_signature.return_type_index = nativeTypeIndex(TypeCategory::Int);
		TypeSpecifierNode member_function_pointer_reference(
			TypeCategory::MemberFunctionPointer, TypeQualifier::None, 64, Token{},
			CVQualifier::None);
		member_function_pointer_reference.set_member_class_name(
			StringTable::getOrInternStringHandle("CanonicalNullptrOwner"));
		member_function_pointer_reference.set_function_signature(
			member_function_signature);
		tryBindPublishedMemberClassEntity(member_function_pointer_reference);
		member_function_pointer_reference.add_pointer_level(CVQualifier::Const);
		member_function_pointer_reference.set_reference_qualifier(
			ReferenceQualifier::LValueReference);
		const CanonicalTypeImport member_function_pointer_import = importCanonicalType(
			context.canonicalTypes(), member_function_pointer_reference);
		REQUIRE(member_function_pointer_import.status ==
			CanonicalTypeImportStatus::Supported);
		const std::optional<ConversionPlan> member_function_pointer_plan =
			tryBuildCanonicalReferenceBindingPlan(source_nullptr, member_function_pointer_reference, CanonicalReferenceBindingContext::Argument);
		REQUIRE(member_function_pointer_plan.has_value());
		CHECK(member_function_pointer_plan->is_valid);
		CHECK(member_function_pointer_plan->kind ==
			StandardConversionKind::PointerConversion);

	}

	TEST_CASE("Canonical TypeIds plan derived-to-base pointer conversions") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct CanonicalPointerBase {};\n"
			"struct CanonicalPointerDerived : public CanonicalPointerBase {};\n"
			"struct CanonicalPointerPrivateDerived : private CanonicalPointerBase {};\n"
			"struct CanonicalPointerLeft : public CanonicalPointerBase {};\n"
			"struct CanonicalPointerRight : public CanonicalPointerBase {};\n"
			"struct CanonicalPointerAmbiguous : public CanonicalPointerLeft, public CanonicalPointerRight {};\n"
			"struct CanonicalPointerVirtualLeft : public virtual CanonicalPointerBase {};\n"
			"struct CanonicalPointerVirtualRight : public virtual CanonicalPointerBase {};\n"
			"struct CanonicalPointerVirtualDiamond : public CanonicalPointerVirtualLeft, public CanonicalPointerVirtualRight {};\n";
		CompileContext test_context;
		test_context.setInputFile("canonical_derived_to_base_pointer_conversion.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		auto find_type_info = [](std::string_view name) -> const TypeInfo& {
			const auto found = getTypesByNameMap().find(
				StringTable::getOrInternStringHandle(name));
			if (found == getTypesByNameMap().end()) {
				throw InternalError("canonical pointer conversion test type not found");
			}
			return *found->second;
		};
		auto make_pointer_type = [](const TypeInfo& info,
			CVQualifier pointee_cv,
			size_t pointer_depth) {
			TypeSpecifierNode type(
				info.registeredTypeIndex().withCategory(TypeCategory::Struct),
				info.sizeInBits(), Token{}, pointee_cv,
				ReferenceQualifier::None);
			tryBindPublishedTypeEntity(type);
			type.add_pointer_levels(pointer_depth);
			return type;
		};

		const TypeInfo& base_info = find_type_info("CanonicalPointerBase");
		const TypeSpecifierNode base_pointer = make_pointer_type(
			base_info, CVQualifier::None, 1);
		const TypeSpecifierNode const_base_pointer = make_pointer_type(
			base_info, CVQualifier::Const, 1);
		const TypeSpecifierNode derived_pointer = make_pointer_type(
			find_type_info("CanonicalPointerDerived"), CVQualifier::None, 1);
		const std::optional<ConversionPlan> public_plan =
			tryBuildCanonicalProjectableConversionPlan(derived_pointer, base_pointer);
		REQUIRE(public_plan.has_value());
		CHECK(public_plan->is_valid);
		CHECK(public_plan->rank == ConversionRank::Conversion);
		CHECK(public_plan->kind == StandardConversionKind::DerivedToBase);

		const std::optional<ConversionPlan> cv_addition_plan =
			tryBuildCanonicalProjectableConversionPlan(
				derived_pointer, const_base_pointer);
		REQUIRE(cv_addition_plan.has_value());
		CHECK(cv_addition_plan->is_valid);
		CHECK(cv_addition_plan->rank == ConversionRank::Conversion);
		CHECK(cv_addition_plan->kind == StandardConversionKind::DerivedToBase);

		const TypeSpecifierNode const_derived_pointer = make_pointer_type(
			find_type_info("CanonicalPointerDerived"), CVQualifier::Const, 1);
		const std::optional<ConversionPlan> cv_removal_plan =
			tryBuildCanonicalProjectableConversionPlan(
				const_derived_pointer, base_pointer);
		REQUIRE(cv_removal_plan.has_value());
		CHECK_FALSE(cv_removal_plan->is_valid);

		const TypeSpecifierNode private_derived_pointer = make_pointer_type(
			find_type_info("CanonicalPointerPrivateDerived"), CVQualifier::None, 1);
		const std::optional<ConversionPlan> private_plan =
			tryBuildCanonicalProjectableConversionPlan(
				private_derived_pointer, base_pointer);
		REQUIRE(private_plan.has_value());
		CHECK_FALSE(private_plan->is_valid);

		const TypeSpecifierNode ambiguous_derived_pointer = make_pointer_type(
			find_type_info("CanonicalPointerAmbiguous"), CVQualifier::None, 1);
		const std::optional<ConversionPlan> ambiguous_plan =
			tryBuildCanonicalProjectableConversionPlan(
				ambiguous_derived_pointer, base_pointer);
		REQUIRE(ambiguous_plan.has_value());
		CHECK_FALSE(ambiguous_plan->is_valid);

		const TypeSpecifierNode virtual_derived_pointer = make_pointer_type(
			find_type_info("CanonicalPointerVirtualDiamond"), CVQualifier::None, 1);
		const std::optional<ConversionPlan> virtual_plan =
			tryBuildCanonicalProjectableConversionPlan(
				virtual_derived_pointer, base_pointer);
		REQUIRE(virtual_plan.has_value());
		CHECK(virtual_plan->is_valid);
		CHECK(virtual_plan->rank == ConversionRank::Conversion);
		CHECK(virtual_plan->kind == StandardConversionKind::DerivedToBase);

		const TypeSpecifierNode derived_pointer_to_pointer = make_pointer_type(
			find_type_info("CanonicalPointerDerived"), CVQualifier::None, 2);
		const TypeSpecifierNode base_pointer_to_pointer = make_pointer_type(
			base_info, CVQualifier::None, 2);
		const std::optional<ConversionPlan> pointer_to_pointer_plan =
			tryBuildCanonicalProjectableConversionPlan(
				derived_pointer_to_pointer, base_pointer_to_pointer);
		REQUIRE(pointer_to_pointer_plan.has_value());
		CHECK_FALSE(pointer_to_pointer_plan->is_valid);

		TypeSpecifierNode derived_pointer_to_array = make_pointer_type(
			find_type_info("CanonicalPointerDerived"), CVQualifier::None, 1);
		TypeSpecifierNode base_pointer_to_array = make_pointer_type(
			base_info, CVQualifier::None, 1);
		const std::array<size_t, 1> pointee_array_extent{3};
		derived_pointer_to_array.set_pointee_array_declarator(true);
		derived_pointer_to_array.set_pointee_array_dimensions(pointee_array_extent);
		base_pointer_to_array.set_pointee_array_declarator(true);
		base_pointer_to_array.set_pointee_array_dimensions(pointee_array_extent);
		const std::optional<ConversionPlan> pointer_to_array_plan =
			tryBuildCanonicalProjectableConversionPlan(
				derived_pointer_to_array, base_pointer_to_array);
		REQUIRE(pointer_to_array_plan.has_value());
		CHECK_FALSE(pointer_to_array_plan->is_valid);
	}

	TEST_CASE("Canonical TypeIds rank inaccessible conversion-function base tails") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct CanonicalTailBase {};\n"
			"enum CanonicalTailEnum { CanonicalTailEnumValue };\n"
			"struct CanonicalTailPrivateDerived : private CanonicalTailBase {};\n"
			"struct CanonicalTailLeft : public CanonicalTailBase {};\n"
			"struct CanonicalTailRight : public CanonicalTailBase {};\n"
			"struct CanonicalTailAmbiguousDerived : public CanonicalTailLeft, public CanonicalTailRight {};\n";
		CompileContext test_context;
		test_context.setInputFile("canonical_conversion_function_base_tail.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		auto find_type_info = [](std::string_view name) -> const TypeInfo& {
			const auto found = getTypesByNameMap().find(StringTable::getOrInternStringHandle(name));
			if (found == getTypesByNameMap().end()) {
				throw InternalError("canonical conversion tail test type not found");
			}
			return *found->second;
		};
		auto make_type = [](const TypeInfo& info) {
			TypeSpecifierNode type(
				info.registeredTypeIndex().withCategory(TypeCategory::Struct),
				info.sizeInBits(), Token{}, CVQualifier::None,
				ReferenceQualifier::None);
			tryBindPublishedTypeEntity(type);
			return type;
		};
		const TypeSpecifierNode base_type = make_type(find_type_info("CanonicalTailBase"));
		const TypeSpecifierNode private_derived_type = make_type(find_type_info("CanonicalTailPrivateDerived"));
		const std::optional<ConversionPlan> private_tail_plan = tryBuildCanonicalConversionFunctionTailPlan(private_derived_type, base_type);
		REQUIRE(private_tail_plan.has_value());
		CHECK(private_tail_plan->is_valid);
		CHECK(private_tail_plan->rank == ConversionRank::Conversion);
		CHECK(private_tail_plan->kind == StandardConversionKind::DerivedToBase);

		const TypeSpecifierNode ambiguous_derived_type = make_type(find_type_info("CanonicalTailAmbiguousDerived"));
		const std::optional<ConversionPlan> ambiguous_tail_plan = tryBuildCanonicalConversionFunctionTailPlan(ambiguous_derived_type, base_type);
		REQUIRE(ambiguous_tail_plan.has_value());
		CHECK_FALSE(ambiguous_tail_plan->is_valid);

		const TypeInfo& enum_type_info = find_type_info("CanonicalTailEnum");
		TypeSpecifierNode enum_type(enum_type_info.registeredTypeIndex().withCategory(TypeCategory::Enum),
			enum_type_info.sizeInBits(), Token{}, CVQualifier::None, ReferenceQualifier::None);
		tryBindPublishedTypeEntity(enum_type);
		const std::optional<ConversionPlan> enum_tail_plan = tryBuildCanonicalConversionFunctionTailPlan(enum_type, enum_type);
		REQUIRE(enum_tail_plan.has_value());
		CHECK(enum_tail_plan->rank == ConversionRank::ExactMatch);
	}

	TEST_CASE("Conversion function template identities key the deduced argument list") {
		FrontendContext context;
		CanonicalTypeTable& table = context.canonicalTypes();
		const TemplateDeclId conversion_template{91001};
		const TemplateDeclId other_conversion_template{91002};
		const TypeSpecifierNode int_type(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const TypeSpecifierNode long_type(TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		const TemplateTypeArg int_argument(int_type);
		const TemplateTypeArg long_argument(long_type);
		const TemplateTypeArg first_count = TemplateTypeArg::makeValue(1, TypeCategory::Int);
		const TemplateTypeArg second_count = TemplateTypeArg::makeValue(2, TypeCategory::Int);
		const std::array<TemplateTypeArg, 2> specialization{int_argument, first_count};
		const std::array<TemplateTypeArg, 2> same_specialization{int_argument, first_count};
		const std::array<TemplateTypeArg, 2> other_type_specialization{long_argument, first_count};
		const std::array<TemplateTypeArg, 2> other_value_specialization{int_argument, second_count};

		const std::optional<TypeId> specialization_key =
			tryBuildCanonicalTemplateSpecializationKey(table, conversion_template, specialization, TypeId{});
		REQUIRE(specialization_key.has_value());
		CHECK(tryBuildCanonicalTemplateSpecializationKey(table, conversion_template, same_specialization, TypeId{}) == specialization_key);
		const std::optional<TypeId> other_type_key =
			tryBuildCanonicalTemplateSpecializationKey(table, conversion_template, other_type_specialization, TypeId{});
		REQUIRE(other_type_key.has_value());
		const std::optional<TypeId> other_value_key =
			tryBuildCanonicalTemplateSpecializationKey(table, conversion_template, other_value_specialization, TypeId{});
		REQUIRE(other_value_key.has_value());
		const std::optional<TypeId> other_template_key =
			tryBuildCanonicalTemplateSpecializationKey(table, other_conversion_template, specialization, TypeId{});
		REQUIRE(other_template_key.has_value());
		CHECK(*other_type_key != *specialization_key);
		CHECK(*other_value_key != *specialization_key);
		CHECK(*other_value_key != *other_type_key);
		CHECK(*other_template_key != *specialization_key);

		// The specialization key never consults the instantiated return type, so
		// two specializations that happen to return the same type stay distinct.
		UserDefinedConversionOperatorSelection shared_selection;
		shared_selection.template_specialization = *specialization_key;
		shared_selection.trailing_standard_rank = ConversionRank::ExactMatch;
		const UserDefinedConversionIdentity shared_identity = makeUserDefinedConversionFunctionIdentity(shared_selection);
		CHECK(shared_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		CHECK(sameUserDefinedConversionIdentity(shared_identity, makeUserDefinedConversionFunctionIdentity(shared_selection)));

		UserDefinedConversionOperatorSelection distinct_selection = shared_selection;
		distinct_selection.template_specialization = *other_type_key;
		distinct_selection.trailing_standard_rank = ConversionRank::Conversion;
		const UserDefinedConversionIdentity distinct_identity = makeUserDefinedConversionFunctionIdentity(distinct_selection);
		CHECK(distinct_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		CHECK_FALSE(sameUserDefinedConversionIdentity(shared_identity, distinct_identity));

		// One shared specialization lets the second standard conversion sequences
		// order; distinct specializations remain indistinguishable.
		UserDefinedConversionOperatorSelection shared_tail_selection = shared_selection;
		shared_tail_selection.trailing_standard_rank = ConversionRank::Conversion;
		const ConversionPlan exact_plan = makeUserDefinedConversionFunctionPlan(shared_selection);
		const ConversionPlan conversion_plan = makeUserDefinedConversionFunctionPlan(shared_tail_selection);
		CHECK(exact_plan.trailing_standard_rank == ConversionRank::ExactMatch);
		CHECK(conversion_plan.trailing_standard_rank == ConversionRank::Conversion);
		ArgumentConversionInfo exact_info{exact_plan.rank, nullptr, true, exact_plan.trailing_standard_rank};
		exact_info.user_defined_identity = exact_plan.user_defined_identity;
		ArgumentConversionInfo conversion_info{conversion_plan.rank, nullptr, true, conversion_plan.trailing_standard_rank};
		conversion_info.user_defined_identity = conversion_plan.user_defined_identity;
		CHECK(compareArgumentConversionInfo(int_type, exact_info, conversion_info) < 0);
		const ConversionPlan distinct_plan = makeUserDefinedConversionFunctionPlan(distinct_selection);
		ArgumentConversionInfo distinct_info{distinct_plan.rank, nullptr, true, distinct_plan.trailing_standard_rank};
		distinct_info.user_defined_identity = distinct_plan.user_defined_identity;
		CHECK(compareArgumentConversionInfo(int_type, exact_info, distinct_info) == 0);

		// A selection with no recoverable key keeps no identity and no standard
		// tail, so it stays unordered instead of inventing an ordering.
		UserDefinedConversionOperatorSelection unkeyed_selection;
		unkeyed_selection.trailing_standard_rank = ConversionRank::Conversion;
		CHECK_FALSE(hasUserDefinedConversionIdentity(makeUserDefinedConversionFunctionIdentity(unkeyed_selection)));
		const ConversionPlan unkeyed_plan = makeUserDefinedConversionFunctionPlan(unkeyed_selection);
		CHECK_FALSE(hasUserDefinedConversionIdentity(unkeyed_plan.user_defined_identity));
		CHECK(unkeyed_plan.trailing_standard_rank == ConversionRank::NoMatch);
	}

	TEST_CASE("Conversion function template selections key each deduced specialization") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		CompileContext compile_context;
		compile_context.setInputFile("conversion_template_specialization_identity.cpp");
		Lexer lexer("struct ConversionSource { template<class T> operator T() const { return T{}; } };");
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());
		const TypeInfo* source_info = findTypeByName(StringTable::getOrInternStringHandle("ConversionSource"));
		REQUIRE(source_info != nullptr);
		TypeSpecifierNode source_type(TypeCategory::Struct, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		source_type.set_type_index(source_info->registeredTypeIndex());
		tryBindPublishedTypeEntity(source_type);
		REQUIRE(source_type.has_type_entity());
		const TypeSpecifierNode int_target(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		const TypeSpecifierNode long_target(TypeCategory::LongLong, TypeQualifier::None, 64, Token{}, CVQualifier::None);
		const ASTNode argument = ASTNode::emplace_node<ExpressionNode>(
			IdentifierNode(Token(Token::Type::Identifier, std::string_view("source"), 0, 0, 0)));

		const ArgumentConversionInfo int_conversion = sema.buildCallArgumentConversion(source_type, int_target, &argument);
		REQUIRE(int_conversion.is_valid);
		CHECK(int_conversion.rank == ConversionRank::UserDefined);
		CHECK(int_conversion.user_defined_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		const ArgumentConversionInfo int_conversion_again = sema.buildCallArgumentConversion(source_type, int_target, &argument);
		REQUIRE(int_conversion_again.is_valid);
		CHECK(sameUserDefinedConversionIdentity(int_conversion, int_conversion_again));

		// A different target deduces a different T and therefore a different
		// specialization of the one conversion function template.
		const ArgumentConversionInfo long_conversion = sema.buildCallArgumentConversion(source_type, long_target, &argument);
		REQUIRE(long_conversion.is_valid);
		CHECK(long_conversion.rank == ConversionRank::UserDefined);
		CHECK(long_conversion.user_defined_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		CHECK_FALSE(sameUserDefinedConversionIdentity(int_conversion, long_conversion));
	}

	TEST_CASE("Conversion function template identities include the declaring class specialization") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		CompileContext compile_context;
		compile_context.setInputFile("conversion_template_owner_specialization_identity.cpp");
		const std::string code =
			"template<class T> struct BaseConversion {\n"
			"  template<class U = int> operator T&() const { static T value{}; return value; }\n"
			"};\n"
			"struct ConversionOwnerBases : BaseConversion<int>, BaseConversion<const int> {};\n";
		Lexer lexer(code);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());
		const TypeInfo* bases_info = findTypeByName(StringTable::getOrInternStringHandle("ConversionOwnerBases"));
		REQUIRE(bases_info != nullptr);
		const StructTypeInfo* bases_struct = bases_info->getStructInfo();
		REQUIRE(bases_struct != nullptr);
		REQUIRE(bases_struct->base_classes.size() == 2);

		TypeSpecifierNode int_lvalue(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		int_lvalue.set_reference_qualifier(ReferenceQualifier::LValueReference);
		TypeSpecifierNode const_int_lvalue(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::Const);
		const_int_lvalue.set_reference_qualifier(ReferenceQualifier::LValueReference);
		const ASTNode argument = ASTNode::emplace_node<ExpressionNode>(
			IdentifierNode(Token(Token::Type::Identifier, std::string_view("source"), 0, 0, 0)));
		const auto select_base_conversion = [&](const TypeInfo& base_info, const TypeSpecifierNode& target) {
			TypeSpecifierNode source_type(base_info.registeredTypeIndex().withCategory(TypeCategory::Struct), base_info.sizeInBits(), Token{},
				CVQualifier::None, ReferenceQualifier::None);
			tryBindPublishedTypeEntity(source_type);
			return sema.buildCallArgumentConversion(source_type, target, &argument);
		};

		struct OwnerSelection {
			const TypeInfo* owner;
			TypeSpecifierNode target;
			ArgumentConversionInfo conversion;
		};
		std::vector<OwnerSelection> selections;
		for (const BaseClassSpecifier& base : bases_struct->base_classes) {
			const TypeInfo* base_info = tryGetTypeInfo(canonicalize_type_alias(base.type_index).resolvedTypeIndex());
			REQUIRE(base_info != nullptr);
			const ArgumentConversionInfo to_int = select_base_conversion(*base_info, int_lvalue);
			const ArgumentConversionInfo to_const_int = select_base_conversion(*base_info, const_int_lvalue);
			const bool int_selected = to_int.is_valid && to_int.rank == ConversionRank::UserDefined;
			const bool const_int_selected = to_const_int.is_valid && to_const_int.rank == ConversionRank::UserDefined;
			REQUIRE(int_selected != const_int_selected);
			if (int_selected) {
				selections.push_back({base_info, int_lvalue, to_int});
			} else {
				selections.push_back({base_info, const_int_lvalue, to_const_int});
			}
		}
		REQUIRE(selections.size() == 2);
		for (const OwnerSelection& selection : selections) {
			REQUIRE(hasUserDefinedConversionIdentity(selection.conversion));
			CHECK(selection.conversion.user_defined_identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate);
		}
		// Both specializations instantiate operator T&() with the same defaulted
		// U=int argument list; only the declaring class specialization differs.
		CHECK_FALSE(sameUserDefinedConversionIdentity(selections[0].conversion, selections[1].conversion));

		// The same owner specialization selected again publishes the same key.
		const ArgumentConversionInfo repeated = select_base_conversion(*selections[0].owner, selections[0].target);
		REQUIRE(repeated.is_valid);
		CHECK(sameUserDefinedConversionIdentity(selections[0].conversion, repeated));

		// One key still lets the second standard sequences order, while two keys
		// stay indistinguishable.
		ArgumentConversionInfo shared_exact = selections[0].conversion;
		shared_exact.trailing_standard_rank = ConversionRank::ExactMatch;
		ArgumentConversionInfo shared_conversion = selections[0].conversion;
		shared_conversion.trailing_standard_rank = ConversionRank::Conversion;
		CHECK(compareArgumentConversionInfo(int_lvalue, shared_exact, shared_conversion) < 0);
		CHECK(compareArgumentConversionInfo(int_lvalue, selections[0].conversion, selections[1].conversion) == 0);
	}

	TEST_CASE("Sema records reference-qualified conversion operator selection") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct ReferenceConversionSource {\n"
			"  operator int() const { return 42; }\n"
			"  operator int() { return 43; }\n"
			"};\n"
			"int convert_reference_conversion(const ReferenceConversionSource& source) {\n"
			"  return const_cast<const ReferenceConversionSource&>(source);\n"
			"}\n";
		CompileContext test_context;
		test_context.setInputFile("reference_conversion_selection_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());
		sema.run();

		const ImplicitCastInfo* selected_conversion = nullptr;
		for (const ImplicitCastInfo& cast_info : sema.castInfoTable()) {
			if (cast_info.cast_kind == StandardConversionKind::UserDefined) {
				selected_conversion = &cast_info;
				break;
			}
		}
		REQUIRE(selected_conversion != nullptr);
		REQUIRE(selected_conversion->selected_conversion_function != nullptr);
		CHECK(selected_conversion->selected_conversion_function->is_const_member_function());
	}

	TEST_CASE("Forward-declared published nominal parameters import by EntityId") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct IncompleteRecord;\n"
			"enum class IncompleteEnum : unsigned short;\n"
			"int inspect_incomplete_record_pointer(IncompleteRecord* value);\n"
			"int inspect_incomplete_record_reference(IncompleteRecord& value);\n"
			"int inspect_incomplete_enum_pointer(IncompleteEnum* value);\n"
			"int inspect_incomplete_enum_reference(IncompleteEnum& value);\n";
		CompileContext test_context;
		test_context.setInputFile("forward_declared_published_nominal_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const auto record_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("IncompleteRecord"));
		REQUIRE(record_type_info != getTypesByNameMap().end());
		REQUIRE(record_type_info->second->isStruct());
		const StructTypeInfo* struct_info = record_type_info->second->getStructInfo();
		REQUIRE(struct_info != nullptr);
		REQUIRE(struct_info->declaration_node != nullptr);
		const StructDeclarationNode& record_declaration = *struct_info->declaration_node;
		REQUIRE(record_declaration.is_forward_declaration());
		REQUIRE(record_declaration.has_entity_id());
		const EntityId record_entity = record_declaration.entity_id();

		const auto enum_type_info = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle("IncompleteEnum"));
		REQUIRE(enum_type_info != getTypesByNameMap().end());
		const EnumTypeInfo* enum_info = enum_type_info->second->getEnumInfo();
		REQUIRE(enum_info != nullptr);
		REQUIRE(enum_info->declaration_node != nullptr);
		const EnumDeclarationNode& enum_declaration = *enum_info->declaration_node;
		REQUIRE(enum_declaration.is_forward_declaration());
		REQUIRE(enum_declaration.has_entity_id());
		const EntityId enum_entity = enum_declaration.entity_id();

		CanonicalTypeTable& table = context.canonicalTypes();
		CHECK_FALSE(table.hasRecordLayout(record_entity));
		// An opaque scoped enum with a fixed underlying type is complete: its
		// size and underlying type are known even though no enumerators exist.
		// Keep that fact distinct from a complete enum definition with the
		// ForwardDeclaration flag instead of hiding it from canonical queries.
		REQUIRE(table.hasEnumLayout(enum_entity));
		const CanonicalEnumLayout enum_layout = table.enumLayout(enum_entity);
		CHECK(enum_layout.size_bytes == 2u);
		CHECK(hasCanonicalEnumLayoutFlag(
			enum_layout.flags, CanonicalEnumLayoutFlags::ForwardDeclaration));
		CHECK(hasCanonicalEnumLayoutFlag(
			enum_layout.flags, CanonicalEnumLayoutFlags::FixedUnderlying));
		CHECK(table.node(enum_layout.underlying_type).builtin ==
			CanonicalBuiltinKind::UnsignedShort);

		const uint64_t canonical_requests_before_import =
			context.declarationBuilder().canonicalDeclaratorRequests();
		CHECK(canonical_requests_before_import >= 4u);
		CHECK(context.declarationBuilder().unmigratedDeclaratorRequests() == 0u);
		const auto import_parameter = [&](std::string_view function_name,
			CanonicalTypeKind wrapper_kind, CanonicalTypeKind nominal_kind,
			EntityId expected_entity) {
			const std::vector<ASTNode> declarations = gSymbolTable.lookup_all(function_name);
			REQUIRE(declarations.size() == 1u);
			REQUIRE(declarations[0].is<FunctionDeclarationNode>());
			const std::span<const ASTNode> parameters =
				declarations[0].as<FunctionDeclarationNode>().parameter_nodes();
			REQUIRE(parameters.size() == 1u);
			REQUIRE(parameters[0].is<DeclarationNode>());
			TypeSpecifierNode parameter_type =
				parameters[0].as<DeclarationNode>().type_specifier_node();
			tryBindPublishedTypeEntity(parameter_type);
			REQUIRE(parameter_type.has_type_entity());
			CHECK(parameter_type.type_entity() == expected_entity);
			const size_t node_count_before_import = table.size();
			const CanonicalTypeImport imported =
				importCanonicalFunctionParameterType(table, parameter_type);
			REQUIRE(imported.status == CanonicalTypeImportStatus::Supported);
			CHECK(table.size() == node_count_before_import);
			REQUIRE(table.node(imported.type).kind == wrapper_kind);
			const TypeId nominal_type = table.node(imported.type).child;
			CHECK(table.node(nominal_type).kind == nominal_kind);
			if (nominal_kind == CanonicalTypeKind::Record) {
				CHECK(table.recordEntity(nominal_type) == expected_entity);
			} else {
				CHECK(table.enumEntity(nominal_type) == expected_entity);
			}
		};
		import_parameter(
			"inspect_incomplete_record_pointer",
			CanonicalTypeKind::Pointer,
			CanonicalTypeKind::Record,
			record_entity);
		import_parameter(
			"inspect_incomplete_record_reference",
			CanonicalTypeKind::LValueReference,
			CanonicalTypeKind::Record,
			record_entity);
		import_parameter(
			"inspect_incomplete_enum_pointer",
			CanonicalTypeKind::Pointer,
			CanonicalTypeKind::Enum,
			enum_entity);
		import_parameter(
			"inspect_incomplete_enum_reference",
			CanonicalTypeKind::LValueReference,
			CanonicalTypeKind::Enum,
			enum_entity);
	}

	TEST_CASE("Function-local record identity is owned by its lexical scope") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"void first_local_record() {\n"
			"  struct LocalIdentity;\n"
			"  struct LocalIdentity* before;\n"
			"  struct LocalIdentity { int value; };\n"
			"  struct LocalIdentity* after;\n"
			"}\n"
			"void second_local_record() {\n"
			"  struct LocalIdentity { double value; };\n"
			"}\n";
		CompileContext test_context;
		test_context.setInputFile("function_local_record_identity_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StringHandle local_name =
			StringTable::getOrInternStringHandle("LocalIdentity");
		std::vector<const TypeInfo*> local_type_infos;
		for (const auto& [lookup_name, type_info] : getTypesByNameMap()) {
			(void)lookup_name;
			if (type_info == nullptr || !type_info->isStruct()) {
				continue;
			}
			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info == nullptr || struct_info->declaration_node == nullptr ||
				struct_info->declaration_node->name() != local_name ||
				!struct_info->declaration_node->is_local_class()) {
				continue;
			}
			if (std::find(local_type_infos.begin(), local_type_infos.end(), type_info) ==
				local_type_infos.end()) {
				local_type_infos.push_back(type_info);
			}
		}
		REQUIRE(local_type_infos.size() == 2u);

		CanonicalTypeTable& canonical_types = context.canonicalTypes();
		std::array<EntityId, 2> entities{};
		for (std::size_t index = 0; index < local_type_infos.size(); ++index) {
			const TypeInfo& type_info = *local_type_infos[index];
			const StructTypeInfo* struct_info = type_info.getStructInfo();
			REQUIRE(struct_info != nullptr);
			REQUIRE(struct_info->declaration_node != nullptr);
			const StructDeclarationNode& declaration = *struct_info->declaration_node;
			REQUIRE(declaration.has_entity_id());
			REQUIRE(declaration.has_lexical_scope_id());
			const EntityRecord& entity =
				context.declarationBuilder().entity(declaration.entity_id());
			REQUIRE(isLocalScopeOwnedOwnerId(entity.owner_id));
			CHECK(localScopeFromOwnerId(entity.owner_id) == declaration.lexical_scope_id());
			entities[index] = declaration.entity_id();

			TypeSpecifierNode syntax(
				type_info.registeredTypeIndex().withCategory(TypeCategory::Struct),
				type_info.sizeInBits(),
				Token{},
				CVQualifier::None,
				ReferenceQualifier::None);
			tryBindPublishedTypeEntity(syntax);
			REQUIRE(syntax.has_type_entity());
			CHECK(syntax.type_entity() == declaration.entity_id());
			const CanonicalTypeImport imported =
				importCanonicalType(canonical_types, syntax);
			REQUIRE(imported.status == CanonicalTypeImportStatus::Supported);
			CHECK(canonical_types.node(imported.type).kind == CanonicalTypeKind::Record);
			CHECK(canonical_types.recordEntity(imported.type) == declaration.entity_id());

			TypeSpecifierNode pointer_syntax = syntax;
			pointer_syntax.add_pointer_level();
			const CanonicalTypeImport pointer_import =
				importCanonicalType(canonical_types, pointer_syntax);
			REQUIRE(pointer_import.status == CanonicalTypeImportStatus::Supported);
			REQUIRE(canonical_types.node(pointer_import.type).kind == CanonicalTypeKind::Pointer);
			CHECK(canonical_types.node(pointer_import.type).child == imported.type);

			TypeSpecifierNode reference_syntax = syntax;
			reference_syntax.set_reference_qualifier(ReferenceQualifier::LValueReference);
			const CanonicalTypeImport reference_import =
				importCanonicalType(canonical_types, reference_syntax);
			REQUIRE(reference_import.status == CanonicalTypeImportStatus::Supported);
			REQUIRE(canonical_types.node(reference_import.type).kind ==
				CanonicalTypeKind::LValueReference);
			CHECK(canonical_types.node(reference_import.type).child == imported.type);
		}
		CHECK(entities[0] != entities[1]);
	}

	TEST_CASE("Member pointer parameters bind published class EntityId at parse") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		FrontendContext context;
		const std::string code =
			"struct Owner { int field; };\n"
			"int read(const Owner& value, int Owner::* member) { return value.*member; }\n"
			"int main() { Owner owner{1}; return read(owner, &Owner::field) - 1; }\n";
		CompileContext test_context;
		test_context.setInputFile("member_pointer_entityid_binding.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());
		bool found_member_object_pointer = false;
		const CanonicalTypeTable& types = context.canonicalTypes();
		for (uint32_t index = 1; index <= types.size(); ++index) {
			if (types.node(TypeId{index}).kind == CanonicalTypeKind::MemberObjectPointer) {
				found_member_object_pointer = true;
				break;
			}
		}
		CHECK(found_member_object_pointer);
		CHECK(context.declarationBuilder().entityKindCounts()[
			static_cast<std::size_t>(DeclKind::Class)] >= 1u);
	}

	TEST_CASE("Parsed member pointer identity survives declaration and string insertion order") {
		constexpr std::array<std::string_view, 2> owner_names{"IdentityOrderLeft", "IdentityOrderRight"};
		constexpr std::array<std::string_view, 2> owners{
			"struct IdentityOrderLeft { int field; long other; };\n",
			"struct IdentityOrderRight { int field; };\n",
		};
		constexpr std::array<std::string_view, 4> function_names{
			"identity_order_left", "identity_order_right", "identity_order_other", "identity_order_repeat",
		};
		constexpr std::array<std::string_view, 4> functions{
			"void identity_order_left(int IdentityOrderLeft::* member);\n",
			"void identity_order_right(int IdentityOrderRight::* member);\n",
			"void identity_order_other(long IdentityOrderLeft::* member);\n",
			"void identity_order_repeat(int IdentityOrderLeft::* value);\n",
		};
		const auto check_order = [&](bool reverse_parse, bool reverse_strings) {
			CAPTURE(reverse_parse);
			CAPTURE(reverse_strings);
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
			auto clear_globals = ScopeGuard([] {
				gSymbolTable.clear();
				clearLegacyTypeTablesForTesting();
			});
			FrontendContext context;
			const size_t first = reverse_parse ? 1 : 0;
			const size_t second = 1 - first;
			// Give each parse fresh handles for these test-only spellings.
			std::array<StringHandle, 2> handles;
			const size_t first_spelling = reverse_strings ? 1 : 0;
			const size_t second_spelling = 1 - first_spelling;
			handles[first_spelling] = StringTable::createStringHandle(owner_names[first_spelling]);
			handles[second_spelling] = StringTable::createStringHandle(owner_names[second_spelling]);
			CHECK(handles[first_spelling].handle < handles[second_spelling].handle);
			std::string code(owners[first]);
			code.append(owners[second]);
			for (size_t index = 0; index < functions.size(); ++index) {
				code.append(functions[reverse_parse ? functions.size() - 1 - index : index]);
			}

			CompileContext test_context;
			test_context.setInputFile("member_pointer_identity_order.cpp");
			Lexer lexer(code);
			SemanticAnalysis sema(test_context, gSymbolTable);
			{
				Parser parser(lexer, test_context, sema);
				REQUIRE(!parser.parse().is_error());
			}

			std::array<EntityId, 2> entities;
			for (size_t index = 0; index < entities.size(); ++index) {
				const auto found = getTypesByNameMap().find(handles[index]);
				REQUIRE(found != getTypesByNameMap().end());
				const StructTypeInfo* owner = found->second->getStructInfo();
				REQUIRE(owner != nullptr);
				REQUIRE(owner->declaration_node != nullptr);
				REQUIRE(owner->declaration_node->has_entity_id());
				entities[index] = owner->declaration_node->entity_id();
			}
			CHECK(entities[first].value < entities[second].value);

			CanonicalTypeTable& table = context.canonicalTypes();
			const size_t parsed_type_count = table.size();
			std::array<TypeId, 4> types;
			for (size_t index = 0; index < types.size(); ++index) {
				const std::vector<ASTNode> declarations = gSymbolTable.lookup_all(function_names[index]);
				REQUIRE(declarations.size() == 1u);
				REQUIRE(declarations[0].is<FunctionDeclarationNode>());
				const auto parameters = declarations[0].as<FunctionDeclarationNode>().parameter_nodes();
				REQUIRE(parameters.size() == 1u);
				REQUIRE(parameters[0].is<DeclarationNode>());
				const auto& parameter = parameters[0].as<DeclarationNode>().type_specifier_node();
				const CanonicalTypeImport imported = importCanonicalFunctionParameterType(table, parameter);
				REQUIRE(imported.status == CanonicalTypeImportStatus::Supported);
				types[index] = imported.type;
				REQUIRE(table.node(imported.type).kind == CanonicalTypeKind::MemberObjectPointer);
				const TypeId owner = table.memberPointerOwner(imported.type);
				const CanonicalTypeNode pointee = table.node(table.memberPointerPointee(imported.type));
				CHECK(table.recordEntity(owner) == entities[index == 1 ? 1 : 0]);
				CHECK(pointee.kind == CanonicalTypeKind::Builtin);
				CHECK(pointee.builtin == (index == 2 ? CanonicalBuiltinKind::Long : CanonicalBuiltinKind::Int));
			}
			CHECK(table.size() == parsed_type_count);
			CHECK(types[0] == types[3]);
			CHECK(types[0] != types[1]);
			CHECK(types[0] != types[2]);
		};
		check_order(false, false);
		check_order(false, true);
		check_order(true, false);
		check_order(true, true);
	}

	TEST_CASE("Partial pattern constructor and member schemas survive declaration and string insertion order") {
		struct SchemaFacts {
			std::vector<uint64_t> constructor_parameters;
			std::vector<uint64_t> member_types;
			bool has_constructors = false;
			bool has_members = false;
			bool operator==(const SchemaFacts&) const = default;
		};
		constexpr std::array<std::string_view, 4> alias_names{
			"IdentityOrderNarrow",
			"IdentityOrderNarrowAgain",
			"IdentityOrderWide",
			"IdentityOrderSeven",
		};
		constexpr std::array<std::string_view, 2> partials{
			"template <class U> struct Box<U*, 5> {\n"
			"\tBox(T seed) : value(seed * 2) {}\n"
			"\tU* pointer;\n"
			"\tint value;\n"
			"};\n",
			"template <class U> struct Box<U*, 7> {\n"
			"\tBox(int seed) : value(seed * 3) {}\n"
			"\tU* pointer;\n"
			"\tchar value;\n"
			"};\n",
		};
		constexpr std::string_view owner =
			"template <class T> struct IdentityOrderOwner {\n"
			"\ttemplate <class U, int N> struct Box {\n"
			"\t\tBox(long seed) : value(seed) {}\n"
			"\t\tU* pointer;\n"
			"\t\tlong value;\n"
			"\t};\n";
		const auto check_order = [&](bool reverse_parse, bool reverse_strings) {
			CAPTURE(reverse_parse);
			CAPTURE(reverse_strings);
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
			auto clear_globals = ScopeGuard([] {
				gSymbolTable.clear();
				clearLegacyTypeTablesForTesting();
			});
			FrontendContext context;
			std::array<StringHandle, alias_names.size()> handles;
			for (size_t index = 0; index < alias_names.size(); ++index) {
				const size_t spelling = reverse_strings ? alias_names.size() - 1 - index : index;
				handles[spelling] = StringTable::createStringHandle(alias_names[spelling]);
			}
			for (size_t index = 1; index < handles.size(); ++index) {
				if (reverse_strings) {
					CHECK(handles[index - 1].handle > handles[index].handle);
				} else {
					CHECK(handles[index - 1].handle < handles[index].handle);
				}
			}

			std::string code(owner);
			for (size_t index = 0; index < partials.size(); ++index) {
				code.append(partials[reverse_parse ? partials.size() - 1 - index : index]);
			}
			code.append("};\n");
			code.append("using IdentityOrderNarrow = IdentityOrderOwner<short>::Box<int*, 5>;\n");
			code.append("using IdentityOrderNarrowAgain = IdentityOrderOwner<short>::Box<int*, 5>;\n");
			code.append("using IdentityOrderWide = IdentityOrderOwner<long long>::Box<int*, 5>;\n");
			code.append("using IdentityOrderSeven = IdentityOrderOwner<short>::Box<int*, 7>;\n");

			CompileContext test_context;
			test_context.setInputFile("partial_pattern_schema_order.cpp");
			Lexer lexer(code);
			SemanticAnalysis sema(test_context, gSymbolTable);
			{
				Parser parser(lexer, test_context, sema);
				REQUIRE(!parser.parse().is_error());
			}

			CanonicalTypeTable& table = context.canonicalTypes();
			const auto type_code = [&](TypeId id) {
				const CanonicalTypeNode node = table.node(id);
				uint64_t code = (static_cast<uint64_t>(node.kind) << 24) | (static_cast<uint64_t>(node.builtin) << 16);
				if (node.kind == CanonicalTypeKind::Pointer) {
					const CanonicalTypeNode pointee = table.node(node.child);
					code |= (static_cast<uint64_t>(pointee.kind) << 8) | static_cast<uint64_t>(pointee.builtin);
				}
				return code;
			};
			std::array<SchemaFacts, alias_names.size()> facts;
			std::array<TypeId, alias_names.size()> identities;
			for (size_t index = 0; index < alias_names.size(); ++index) {
				const TypeInfo* alias = findTypeByName(handles[index]);
				REQUIRE(alias != nullptr);
				const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *alias);
				REQUIRE(imported.status == CanonicalTypeImportStatus::Supported);
				identities[index] = imported.type;
				SchemaFacts& captured = facts[index];
				captured.has_constructors = table.hasRecordConstructors(imported.type);
				if (captured.has_constructors) {
					for (size_t constructor = 0; constructor < table.recordConstructorCount(imported.type); ++constructor) {
						const CanonicalRecordConstructor entry = table.recordConstructorAt(imported.type, constructor);
						for (size_t parameter = 0; parameter < entry.parameter_count; ++parameter) {
							captured.constructor_parameters.push_back(type_code(
								table.recordConstructorParameterAt(imported.type, constructor, parameter)));
						}
					}
				}
				captured.has_members = table.hasRecordFieldSchema(imported.type);
				if (captured.has_members) {
					for (size_t member = 0; member < table.recordSubobjectMemberCount(imported.type); ++member) {
						captured.member_types.push_back(type_code(table.recordMemberAt(imported.type, member).type));
					}
				}
			}
			// One declaration and one equivalent spelling resolve to one identity.
			CHECK(identities[0] == identities[1]);
			// Owner and non-type arguments must not merge.
			CHECK(identities[0] != identities[2]);
			CHECK(identities[0] != identities[3]);
			CHECK(identities[2] != identities[3]);
			return facts;
		};
		const auto forward = check_order(false, false);
		const auto reversed = check_order(true, true);
		CHECK(forward[0] == reversed[0]);
		CHECK(forward[1] == reversed[1]);
		CHECK(forward[2] == reversed[2]);
		CHECK(forward[3] == reversed[3]);
		// Paired negative controls: the schemas themselves distinguish the owner
		// and the non-type argument, so equality above is not vacuous.
		CHECK(forward[0].has_constructors);
		CHECK(forward[0].has_members);
		CHECK(forward[0].constructor_parameters != forward[2].constructor_parameters);
		CHECK(forward[0].member_types != forward[3].member_types);
		CHECK(forward[2].constructor_parameters != forward[3].constructor_parameters);
	}

	TEST_CASE("Function-signature partial pattern schemas survive declaration and string insertion order") {
		struct SchemaFacts {
			std::vector<uint64_t> constructor_parameters;
			std::vector<uint64_t> member_types;
			bool has_constructors = false;
			bool has_members = false;
			bool operator==(const SchemaFacts&) const = default;
		};
		constexpr std::array<std::string_view, 4> alias_names{
			"FnSchemaInt",
			"FnSchemaIntAgain",
			"FnSchemaCharLong",
			"FnSchemaPrimary",
		};
		constexpr std::array<std::string_view, 2> partials{
			"template <class R> struct FnSchemaBox<R(int)> {\n"
			"\tFnSchemaBox(R seed) : value(seed * 2), tag(11) {}\n"
			"\tR value;\n"
			"\tint tag;\n"
			"\tshort marker = 7;\n"
			"};\n",
			"template <class R> struct FnSchemaBox<R(long)> {\n"
			"\tFnSchemaBox(short seed) : value(seed * 3), tag(22) {}\n"
			"\tR value;\n"
			"\tlong tag;\n"
			"\tshort marker = 9;\n"
			"};\n",
		};
		constexpr std::string_view primary =
			"template <class T> struct FnSchemaBox {\n"
			"\tFnSchemaBox(long seed) : value(seed), tag(0) {}\n"
			"\tT value;\n"
			"\tlong tag;\n"
			"\tlong marker;\n"
			"};\n";
		const auto check_order = [&](bool reverse_parse, bool reverse_strings) {
			CAPTURE(reverse_parse);
			CAPTURE(reverse_strings);
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
			auto clear_globals = ScopeGuard([] {
				gSymbolTable.clear();
				clearLegacyTypeTablesForTesting();
			});
			FrontendContext context;
			std::array<StringHandle, alias_names.size()> handles;
			for (size_t index = 0; index < alias_names.size(); ++index) {
				const size_t spelling = reverse_strings ? alias_names.size() - 1 - index : index;
				handles[spelling] = StringTable::createStringHandle(alias_names[spelling]);
			}
			for (size_t index = 1; index < handles.size(); ++index) {
				if (reverse_strings) {
					CHECK(handles[index - 1].handle > handles[index].handle);
				} else {
					CHECK(handles[index - 1].handle < handles[index].handle);
				}
			}

			std::string code(primary);
			for (size_t index = 0; index < partials.size(); ++index) {
				code.append(partials[reverse_parse ? partials.size() - 1 - index : index]);
			}
			code.append("using FnSchemaInt = FnSchemaBox<int(int)>;\n");
			code.append("using FnSchemaIntAgain = FnSchemaBox<int(int)>;\n");
			code.append("using FnSchemaCharLong = FnSchemaBox<char(long)>;\n");
			code.append("using FnSchemaPrimary = FnSchemaBox<int>;\n");

			const uint64_t fallbacks_before = partialPatternNameFallbackCount();
			CompileContext test_context;
			test_context.setInputFile("function_signature_pattern_schema_order.cpp");
			Lexer lexer(code);
			SemanticAnalysis sema(test_context, gSymbolTable);
			{
				Parser parser(lexer, test_context, sema);
				REQUIRE(!parser.parse().is_error());
			}
			// The published canonical environment is the only pattern-record
			// lookup for this shape.
			CHECK(partialPatternNameFallbackCount() == fallbacks_before);

			CanonicalTypeTable& table = context.canonicalTypes();
			const auto type_code = [&](TypeId id) {
				const CanonicalTypeNode node = table.node(id);
				uint64_t code = (static_cast<uint64_t>(node.kind) << 24) | (static_cast<uint64_t>(node.builtin) << 16);
				if (node.kind == CanonicalTypeKind::Pointer) {
					const CanonicalTypeNode pointee = table.node(node.child);
					code |= (static_cast<uint64_t>(pointee.kind) << 8) | static_cast<uint64_t>(pointee.builtin);
				}
				return code;
			};
			std::array<SchemaFacts, alias_names.size()> facts;
			std::array<TypeId, alias_names.size()> identities;
			for (size_t index = 0; index < alias_names.size(); ++index) {
				const TypeInfo* alias = findTypeByName(handles[index]);
				REQUIRE(alias != nullptr);
				const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *alias);
				REQUIRE(imported.status == CanonicalTypeImportStatus::Supported);
				identities[index] = imported.type;
				SchemaFacts& captured = facts[index];
				captured.has_constructors = table.hasRecordConstructors(imported.type);
				if (captured.has_constructors) {
					for (size_t constructor = 0; constructor < table.recordConstructorCount(imported.type); ++constructor) {
						const CanonicalRecordConstructor entry = table.recordConstructorAt(imported.type, constructor);
						for (size_t parameter = 0; parameter < entry.parameter_count; ++parameter) {
							captured.constructor_parameters.push_back(type_code(
								table.recordConstructorParameterAt(imported.type, constructor, parameter)));
						}
					}
				}
				captured.has_members = table.hasRecordFieldSchema(imported.type);
				if (captured.has_members) {
					for (size_t member = 0; member < table.recordSubobjectMemberCount(imported.type); ++member) {
						captured.member_types.push_back(type_code(table.recordMemberAt(imported.type, member).type));
					}
				}
			}
			// One declaration and one equivalent spelling resolve to one identity.
			CHECK(identities[0] == identities[1]);
			// A different function signature and the primary must not merge.
			CHECK(identities[0] != identities[2]);
			CHECK(identities[0] != identities[3]);
			CHECK(identities[2] != identities[3]);
			return facts;
		};
		const auto forward = check_order(false, false);
		const auto reversed = check_order(true, true);
		CHECK(forward[0] == reversed[0]);
		CHECK(forward[1] == reversed[1]);
		CHECK(forward[2] == reversed[2]);
		CHECK(forward[3] == reversed[3]);
		// Paired negative controls: the schemas distinguish the parameter list and
		// the selected declaration, so the equality above is not vacuous.
		CHECK(forward[0].has_constructors);
		CHECK(forward[0].has_members);
		CHECK(forward[2].has_constructors);
		CHECK(forward[2].has_members);
		CHECK(forward[0].constructor_parameters != forward[2].constructor_parameters);
		CHECK(forward[0].member_types != forward[2].member_types);
		CHECK(forward[0].member_types != forward[3].member_types);
	}

	TEST_CASE("DeclarationBuilder merges compatible function redeclaration into one EntityId") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_redecl");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{11},
			TelemetryTypeId{21},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult created = builder.publishFunction(first, table);
		REQUIRE(created.status == PublishStatus::Created);

		const FunctionDeclRequest second = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{11},
			TelemetryTypeId{21},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		const PublishResult merged = builder.publishFunction(second, table);
		CHECK(merged.status == PublishStatus::MergedRedeclaration);
		CHECK(merged.entity_id == created.entity_id);
		CHECK(merged.decl_id.value == 2u);
		CHECK(builder.declarationCount() == 2u);
		CHECK(builder.entityCount() == 1u);

		const DeclarationRecord& second_decl = builder.declaration(merged.decl_id);
		CHECK(second_decl.previous_decl_id == created.decl_id);
		const EntityRecord& entity = builder.entity(merged.entity_id);
		CHECK(entity.first_decl_id == created.decl_id);
		CHECK(entity.latest_decl_id == merged.decl_id);
		CHECK((entity.flags & DeclarationFlags::IsDefinition) != 0);
	}

	TEST_CASE("DeclarationBuilder merges compatible declarations across reopened namespace blocks") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const StringHandle ns_name = StringTable::getOrInternStringHandle("DeclBuilderNsReopen");
		const NamespaceHandle ns_handle = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_name);
		REQUIRE(ns_handle.isValid());

		table.enter_namespace(ns_handle);
		const ScopeId first_block = table.currentScopeId();
		const StringHandle fn_name = StringTable::getOrInternStringHandle("reopened_ns_fn");
		const FunctionDeclRequest declaration = makeFunctionDeclRequest(
			first_block,
			fn_name,
			TelemetryTypeId{60},
			TelemetryTypeId{70},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult created = builder.publishFunction(declaration, table);
		REQUIRE(created.status == PublishStatus::Created);

		table.exit_scope();
		table.enter_namespace(ns_handle);
		const ScopeId second_block = table.currentScopeId();
		REQUIRE(first_block != second_block);

		const FunctionDeclRequest definition = makeFunctionDeclRequest(
			second_block,
			fn_name,
			TelemetryTypeId{60},
			TelemetryTypeId{70},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		const PublishResult merged = builder.publishFunction(definition, table);
		CHECK(merged.status == PublishStatus::MergedRedeclaration);
		CHECK(merged.entity_id == created.entity_id);
		CHECK(builder.entityCount() == 1u);
		CHECK(builder.declaration(created.decl_id).lexical_scope_id == first_block);
		CHECK(builder.declaration(merged.decl_id).lexical_scope_id == second_block);
		CHECK(builder.declaration(created.decl_id).lexical_scope_id != builder.declaration(merged.decl_id).lexical_scope_id);
	}

	TEST_CASE("DeclarationBuilder keeps distinct entities across different namespace owners") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const StringHandle ns_a_name = StringTable::getOrInternStringHandle("DeclBuilderOwnerA");
		const StringHandle ns_b_name = StringTable::getOrInternStringHandle("DeclBuilderOwnerB");
		const NamespaceHandle ns_a = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_a_name);
		const NamespaceHandle ns_b = gNamespaceRegistry.getOrCreateNamespace(
			NamespaceRegistry::GLOBAL_NAMESPACE, ns_b_name);
		REQUIRE(ns_a.isValid());
		REQUIRE(ns_b.isValid());
		REQUIRE(ns_a != ns_b);

		const StringHandle fn_name = StringTable::getOrInternStringHandle("same_owner_fn");
		table.enter_namespace(ns_a);
		const ScopeId scope_a = table.currentScopeId();
		const PublishResult a = builder.publishFunction(
			makeFunctionDeclRequest(scope_a, fn_name, TelemetryTypeId{61}, TelemetryTypeId{71}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
			table);
		table.exit_scope();

		table.enter_namespace(ns_b);
		const ScopeId scope_b = table.currentScopeId();
		const PublishResult b = builder.publishFunction(
			makeFunctionDeclRequest(scope_b, fn_name, TelemetryTypeId{61}, TelemetryTypeId{71}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
			table);

		CHECK(a.status == PublishStatus::Created);
		CHECK(b.status == PublishStatus::Created);
		CHECK(a.entity_id != b.entity_id);
		CHECK(builder.entity(a.entity_id).owner_id == ownerIdFromNamespaceHandle(ns_a));
		CHECK(builder.entity(b.entity_id).owner_id == ownerIdFromNamespaceHandle(ns_b));
		CHECK(builder.entityCount() == 2u);
	}

	TEST_CASE("DeclarationBuilder rejects duplicate function definition without committing") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_dup_def");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{12},
			TelemetryTypeId{22},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder.publishFunction(first, table).status == PublishStatus::Created);
		const std::size_t decls = builder.declarationCount();
		const std::size_t entities = builder.entityCount();

		const FunctionDeclRequest second = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{12},
			TelemetryTypeId{22},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		const PublishResult rejected = builder.publishFunction(second, table);
		CHECK(rejected.status == PublishStatus::Rejected);
		CHECK(rejected.entity_id.value == 1u);
		CHECK_FALSE(rejected.decl_id);
		CHECK(builder.declarationCount() == decls);
		CHECK(builder.entityCount() == entities);
	}

	TEST_CASE("DeclarationBuilder creates separate entities for C++ overloads") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_overload");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{31},
			TelemetryTypeId{41},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const FunctionDeclRequest second = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{32},
			TelemetryTypeId{41},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult a = builder.publishFunction(first, table);
		const PublishResult b = builder.publishFunction(second, table);
		CHECK(a.status == PublishStatus::Created);
		CHECK(b.status == PublishStatus::Created);
		CHECK(a.entity_id != b.entity_id);
		CHECK(builder.entityCount() == 2u);
	}

	TEST_CASE("DeclarationBuilder rejects return-type conflict on same signature") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_ret_conflict");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{33},
			TelemetryTypeId{50},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder.publishFunction(first, table).status == PublishStatus::Created);
		const std::size_t decls = builder.declarationCount();

		const FunctionDeclRequest conflict = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{33},
			TelemetryTypeId{51},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult rejected = builder.publishFunction(conflict, table);
		CHECK(rejected.status == PublishStatus::Rejected);
		CHECK(builder.declarationCount() == decls);
	}

	TEST_CASE("DeclarationBuilder requires matching constexpr on redeclaration") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_constexpr");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{34},
			TelemetryTypeId{52},
			FunctionDeclForm::ConstexprDeclaration,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder.publishFunction(first, table).status == PublishStatus::Created);

		const FunctionDeclRequest mismatch = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{34},
			TelemetryTypeId{52},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(mismatch, table).status == PublishStatus::Rejected);

		const FunctionDeclRequest match = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{34},
			TelemetryTypeId{52},
			FunctionDeclForm::ConstexprDefinition,
			LanguageLinkage::CPlusPlus);
		const PublishResult merged = builder.publishFunction(match, table);
		CHECK(merged.status == PublishStatus::MergedRedeclaration);
		CHECK((builder.entity(merged.entity_id).flags & DeclarationFlags::IsInline) != 0);
		CHECK((builder.entity(merged.entity_id).flags & DeclarationFlags::IsConstexpr) != 0);
	}

	TEST_CASE("DeclarationBuilder rejects inline after non-inline definition") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_inline_order");
		const FunctionDeclRequest definition = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{35},
			TelemetryTypeId{53},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder.publishFunction(definition, table).status == PublishStatus::Created);
		const std::size_t decls = builder.declarationCount();

		const FunctionDeclRequest inline_after = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{35},
			TelemetryTypeId{53},
			FunctionDeclForm::InlineDeclaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(inline_after, table).status == PublishStatus::Rejected);
		CHECK(builder.declarationCount() == decls);

		FrontendContext context2;
		DeclarationBuilder& builder2 = context2.declarationBuilder();
		SymbolTable table2;
		const ScopeId global_scope2 = table2.currentScopeId();
		const FunctionDeclRequest inline_first = makeFunctionDeclRequest(
			global_scope2,
			name,
			TelemetryTypeId{35},
			TelemetryTypeId{53},
			FunctionDeclForm::InlineDeclaration,
			LanguageLinkage::CPlusPlus);
		REQUIRE(builder2.publishFunction(inline_first, table2).status == PublishStatus::Created);
		const FunctionDeclRequest definition_after = makeFunctionDeclRequest(
			global_scope2,
			name,
			TelemetryTypeId{35},
			TelemetryTypeId{53},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		const PublishResult merged = builder2.publishFunction(definition_after, table2);
		CHECK(merged.status == PublishStatus::MergedRedeclaration);
		CHECK((builder2.entity(merged.entity_id).flags & DeclarationFlags::IsInline) != 0);
		CHECK((builder2.entity(merged.entity_id).flags & DeclarationFlags::IsDefinition) != 0);
	}

	TEST_CASE("DeclarationBuilder rejects nonexistent and invalid-kind publication scopes") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_invalid_scope");
		const FunctionDeclRequest base = makeFunctionDeclRequest(
			table.currentScopeId(),
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);

		const FunctionDeclRequest missing_scope = makeFunctionDeclRequest(
			ScopeId{999},
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK_THROWS_AS(builder.publishFunction(missing_scope, table), InternalError);

		const FunctionDeclRequest absent_scope = makeFunctionDeclRequest(
			ScopeId{},
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(absent_scope, table).status == PublishStatus::Rejected);

		table.enter_scope(ScopeType::Block);
		const FunctionDeclRequest block_scope = makeFunctionDeclRequest(
			table.currentScopeId(),
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(block_scope, table).status == PublishStatus::Rejected);
		table.exit_scope();

		table.enter_scope(ScopeType::Function);
		const FunctionDeclRequest function_scope = makeFunctionDeclRequest(
			table.currentScopeId(),
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(function_scope, table).status == PublishStatus::Rejected);
		table.exit_scope();

		CHECK(builder.publishFunction(base, table).status == PublishStatus::Created);
		CHECK(builder.declarationCount() == 1u);
		CHECK(builder.entityCount() == 1u);
	}

	TEST_CASE("DeclarationBuilder rejects invalid requests without committing") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_invalid");
		const FunctionDeclRequest invalid_scope = makeFunctionDeclRequest(
			ScopeId{},
			name,
			TelemetryTypeId{37},
			TelemetryTypeId{55},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.publishFunction(invalid_scope, table).status == PublishStatus::Rejected);
		CHECK(builder.declarationCount() == 0u);
		CHECK(builder.entityCount() == 0u);
	}

	TEST_CASE("PreparedFunctionPublication cannot be fabricated by callers") {
		static_assert(!std::is_default_constructible_v<PreparedFunctionPublication>);
		static_assert(!std::is_copy_constructible_v<PreparedFunctionPublication>);
		static_assert(!std::is_copy_assignable_v<PreparedFunctionPublication>);
		static_assert(!std::is_constructible_v<
			PreparedFunctionPublication,
			PublishStatus,
			EntityId,
			ScopeId,
			OwnerId,
			StringHandle,
			TelemetryTypeId,
			TelemetryTypeId,
			uint8_t>);
	}

	TEST_CASE("DeclarationBuilder prepareFunctionPublication matches publishFunction") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_prepare");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		PreparedFunctionPublication prepared = builder.prepareFunctionPublication(first, table);
		CHECK_FALSE(prepared.isRejected());
		PublishResult committed{};
		{
			PublicationTransaction first_transaction(builder);
			PreparedFunctionPublication to_commit = builder.prepareFunctionPublication(first, table);
			committed = builder.commitFunctionPublication(to_commit, first_transaction);
			first_transaction.commit();
		}
		CHECK(committed.status == PublishStatus::Created);

		const FunctionDeclRequest redecl = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{71},
			TelemetryTypeId{81},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		PreparedFunctionPublication prepared_redecl =
			builder.prepareFunctionPublication(redecl, table);
		CHECK_FALSE(prepared_redecl.isRejected());
		const PublishResult committed_redecl = builder.publishFunction(redecl, table);
		CHECK(committed_redecl.status == PublishStatus::MergedRedeclaration);
	}

	TEST_CASE("PublicationTransaction rollback restores merged entity state") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_txn_merge");
		const FunctionDeclRequest decl = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{92},
			TelemetryTypeId{102},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		const PublishResult created = builder.publishFunction(decl, table);
		REQUIRE(created.status == PublishStatus::Created);
		const EntityRecord entity_before = builder.entity(created.entity_id);

		const FunctionDeclRequest definition = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{92},
			TelemetryTypeId{102},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		PublicationTransaction transaction(builder);
		PreparedFunctionPublication prepared = builder.prepareFunctionPublication(definition, table);
		REQUIRE_FALSE(prepared.isRejected());
		const PublishResult merged = builder.commitFunctionPublication(prepared, transaction);
		REQUIRE(merged.status == PublishStatus::MergedRedeclaration);
		CHECK(builder.declarationCount() == 2u);
		CHECK(builder.entity(created.entity_id).latest_decl_id == merged.decl_id);
		transaction.rollback();

		CHECK(builder.declarationCount() == 1u);
		const EntityRecord entity_after = builder.entity(created.entity_id);
		CHECK(entity_after.latest_decl_id == entity_before.latest_decl_id);
		CHECK(entity_after.flags == entity_before.flags);
	}

	TEST_CASE("PublicationTransaction rollback restores inserted parameter-list signatures") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		const std::size_t parameter_lists_before = builder.telemetryParameterListInternCount();

		PublicationTransaction transaction(builder);
		const TelemetryTypeId signature_id =
			builder.internParameterListSignature(std::span<const ASTNode>{}, false, &transaction);
		CHECK(signature_id.value >= 1u);
		transaction.rollback();

		CHECK(builder.telemetryParameterListInternCount() == parameter_lists_before);
	}

	TEST_CASE("PublicationTransaction rollback restores declaration and entity arenas") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_txn");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{91},
			TelemetryTypeId{101},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);

		PublicationTransaction transaction(builder);
		PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
		REQUIRE_FALSE(prepared.isRejected());
		REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
		CHECK(builder.declarationCount() == 1u);
		CHECK(builder.entityCount() == 1u);
		transaction.rollback();
		CHECK(builder.declarationCount() == 0u);
		CHECK(builder.entityCount() == 0u);
	}

	TEST_CASE("PublicationTransaction rollback restores telemetry intern registries") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		TypeSpecifierNode int_type;
		int_type.set_category(TypeCategory::Int);
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_intern_txn");

		PublicationTransaction transaction(builder);
		const TelemetryTypeId return_id = builder.internDeclaratorType(int_type);
		const FunctionDeclRequest invalid = makeFunctionDeclRequest(
			ScopeId{},
			name,
			TelemetryTypeId{200},
			return_id,
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		CHECK(builder.prepareFunctionPublication(invalid, table).isRejected());
		transaction.rollback();

		const TelemetryTypeId second_return_id = builder.internDeclaratorType(int_type);
		CHECK(second_return_id.value == 1u);
	}

	TEST_CASE("PublicationTransaction nested commit remains provisional") {
		FrontendContext context;
		auto& builder = context.declarationBuilder();
		const TypeSpecifierNode integer(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None);
		PublicationTransaction outer(builder);
		{
			PublicationTransaction inner(builder);
			builder.internDeclaratorType(integer);
			inner.commit();
		}
		CHECK(builder.telemetryDeclaratorInternCount() == 1);
		outer.rollback();
		CHECK(builder.telemetryDeclaratorInternCount() == 0);
		CHECK(context.canonicalTypes().size() == 0);
	}

	TEST_CASE("PublicationTransaction rolls back on stack unwinding") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_txn_unwind");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{93},
			TelemetryTypeId{103},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);

		try {
			PublicationTransaction transaction(builder);
			PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
			REQUIRE_FALSE(prepared.isRejected());
			REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
			throw std::runtime_error("decl_builder_publication_unwind_probe");
		} catch (const std::runtime_error&) {
		}

		CHECK(builder.declarationCount() == 0u);
		CHECK(builder.entityCount() == 0u);
	}

	TEST_CASE("PublicationTransaction rollback restores two created and two merged publications") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle merge_a = StringTable::getOrInternStringHandle("txn_multi_merge_a");
		const StringHandle merge_b = StringTable::getOrInternStringHandle("txn_multi_merge_b");
		const StringHandle create_a = StringTable::getOrInternStringHandle("txn_multi_create_a");
		const StringHandle create_b = StringTable::getOrInternStringHandle("txn_multi_create_b");

		const PublishResult first_a = builder.publishFunction(
			makeFunctionDeclRequest(global_scope, merge_a, TelemetryTypeId{201}, TelemetryTypeId{301}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
			table);
		const PublishResult first_b = builder.publishFunction(
			makeFunctionDeclRequest(global_scope, merge_b, TelemetryTypeId{202}, TelemetryTypeId{302}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
			table);
		REQUIRE(first_a.status == PublishStatus::Created);
		REQUIRE(first_b.status == PublishStatus::Created);
		const EntityRecord entity_a_before = builder.entity(first_a.entity_id);
		const EntityRecord entity_b_before = builder.entity(first_b.entity_id);
		const std::size_t decls_before = builder.declarationCount();
		const std::size_t entities_before = builder.entityCount();

		{
			PublicationTransaction outer(builder);
			PublicationTransaction transaction(builder);
			PreparedFunctionPublication created_prep_a = builder.prepareFunctionPublication(
				makeFunctionDeclRequest(global_scope, create_a, TelemetryTypeId{203}, TelemetryTypeId{303}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
				table);
			PreparedFunctionPublication created_prep_b = builder.prepareFunctionPublication(
				makeFunctionDeclRequest(global_scope, create_b, TelemetryTypeId{204}, TelemetryTypeId{304}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
				table);
			PreparedFunctionPublication merged_prep_a = builder.prepareFunctionPublication(
				makeFunctionDeclRequest(global_scope, merge_a, TelemetryTypeId{201}, TelemetryTypeId{301}, FunctionDeclForm::Definition, LanguageLinkage::CPlusPlus),
				table);
			PreparedFunctionPublication merged_prep_b = builder.prepareFunctionPublication(
				makeFunctionDeclRequest(global_scope, merge_b, TelemetryTypeId{202}, TelemetryTypeId{302}, FunctionDeclForm::Definition, LanguageLinkage::CPlusPlus),
				table);
			REQUIRE_FALSE(created_prep_a.isRejected());
			REQUIRE_FALSE(created_prep_b.isRejected());
			REQUIRE_FALSE(merged_prep_a.isRejected());
			REQUIRE_FALSE(merged_prep_b.isRejected());
			REQUIRE(builder.commitFunctionPublication(created_prep_a, transaction).status == PublishStatus::Created);
			REQUIRE(builder.commitFunctionPublication(created_prep_b, transaction).status == PublishStatus::Created);
			REQUIRE(builder.commitFunctionPublication(merged_prep_a, transaction).status ==
					PublishStatus::MergedRedeclaration);
			REQUIRE(builder.commitFunctionPublication(merged_prep_b, transaction).status ==
					PublishStatus::MergedRedeclaration);
			CHECK(builder.declarationCount() == decls_before + 4u);
			CHECK(builder.entityCount() == entities_before + 2u);
			transaction.commit();
			outer.rollback();
		}

		CHECK(builder.declarationCount() == decls_before);
		CHECK(builder.entityCount() == entities_before);
		CHECK(builder.entity(first_a.entity_id).latest_decl_id == entity_a_before.latest_decl_id);
		CHECK(builder.entity(first_a.entity_id).flags == entity_a_before.flags);
		CHECK(builder.entity(first_b.entity_id).latest_decl_id == entity_b_before.latest_decl_id);
		CHECK(builder.entity(first_b.entity_id).flags == entity_b_before.flags);

		const PublishResult recreate_a = builder.publishFunction(
			makeFunctionDeclRequest(global_scope, create_a, TelemetryTypeId{203}, TelemetryTypeId{303}, FunctionDeclForm::Declaration, LanguageLinkage::CPlusPlus),
			table);
		CHECK(recreate_a.status == PublishStatus::Created);
		CHECK(recreate_a.entity_id != first_a.entity_id);
		CHECK(recreate_a.entity_id != first_b.entity_id);
	}

	TEST_CASE("DeclarationBuilder rejects committing the same prepared publication twice") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_double_commit");
		const FunctionDeclRequest request = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{205},
			TelemetryTypeId{305},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);

		PreparedFunctionPublication prepared = builder.prepareFunctionPublication(request, table);
		REQUIRE_FALSE(prepared.isRejected());
		PublicationTransaction transaction(builder);
		REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
		const std::size_t decls = builder.declarationCount();
		const std::size_t entities = builder.entityCount();

		bool threw = false;
		try {
			builder.commitFunctionPublication(prepared, transaction);
		} catch (const InternalError&) {
			threw = true;
		}
		CHECK(threw);
		CHECK(builder.declarationCount() == decls);
		CHECK(builder.entityCount() == entities);
		transaction.commit();
	}

	TEST_CASE("PublicationTransaction checkpoint stays bounded as builder grows") {
		static_assert(sizeof(DeclarationBuilderCheckpoint) <= 32);

		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();

		for (uint32_t index = 0; index < 128u; ++index) {
			const StringHandle name = StringTable::getOrInternStringHandle(
				StringBuilder().append("decl_builder_scale_").append(static_cast<int64_t>(index)));
			const FunctionDeclRequest request = makeFunctionDeclRequest(
				global_scope,
				name,
				TelemetryTypeId{index + 1u},
				TelemetryTypeId{index + 1000u},
				FunctionDeclForm::Declaration,
				LanguageLinkage::CPlusPlus);
			REQUIRE(builder.publishFunction(request, table).status == PublishStatus::Created);
		}

		CHECK(builder.declarationCount() == 128u);
		CHECK(builder.entityCount() == 128u);

		const StringHandle rollback_name =
			StringTable::getOrInternStringHandle("decl_builder_scale_rollback");
		PublicationTransaction transaction(builder);
		const FunctionDeclRequest rollback_request = makeFunctionDeclRequest(
			global_scope,
			rollback_name,
			TelemetryTypeId{9999},
			TelemetryTypeId{10000},
			FunctionDeclForm::Declaration,
			LanguageLinkage::CPlusPlus);
		PreparedFunctionPublication prepared =
			builder.prepareFunctionPublication(rollback_request, table);
		REQUIRE_FALSE(prepared.isRejected());
		REQUIRE(builder.commitFunctionPublication(prepared, transaction).status == PublishStatus::Created);
		transaction.rollback();

		CHECK(builder.declarationCount() == 128u);
		CHECK(builder.entityCount() == 128u);
	}

	TEST_CASE("Parser publication reject retains SymbolTable insertion") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
int symtab_undo_conflict_row(int value);
float symtab_undo_conflict_row(int value);
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("symtab_insert_undo_conflict_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		CHECK(context.declarationCount() == 1u);
		CHECK(context.entityCount() == 1u);

		const StringHandle name = StringTable::getOrInternStringHandle("symtab_undo_conflict_row");
		const std::vector<ASTNode> overloads =
			gSymbolTable.lookup_all(StringTable::getStringView(name));
		CHECK(overloads.size() == 2u);
	}

	TEST_CASE("commitParserFreeFunctionPublication rejects duplicate definitions without committing") {
		FrontendContext context;
		DeclarationBuilder& builder = context.declarationBuilder();
		SymbolTable table;
		const ScopeId global_scope = table.currentScopeId();
		const StringHandle name = StringTable::getOrInternStringHandle("decl_builder_commit_dup");
		const FunctionDeclRequest first = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{111},
			TelemetryTypeId{121},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		{
			PublicationTransaction first_transaction(builder);
			PreparedFunctionPublication prepared = builder.prepareFunctionPublication(first, table);
			REQUIRE_FALSE(prepared.isRejected());
			REQUIRE(builder.commitFunctionPublication(prepared, first_transaction).status ==
					PublishStatus::Created);
			first_transaction.commit();
		}
		const std::size_t decls = builder.declarationCount();
		const std::size_t entities = builder.entityCount();
		const std::size_t declarator_interns = builder.telemetryDeclaratorInternCount();
		const std::size_t parameter_lists = builder.telemetryParameterListInternCount();

		const FunctionDeclRequest duplicate = makeFunctionDeclRequest(
			global_scope,
			name,
			TelemetryTypeId{111},
			TelemetryTypeId{121},
			FunctionDeclForm::Definition,
			LanguageLinkage::CPlusPlus);
		PublicationTransaction reject_transaction(builder);
		CHECK(builder.prepareFunctionPublication(duplicate, table).isRejected());
		reject_transaction.rollback();

		CHECK(builder.declarationCount() == decls);
		CHECK(builder.entityCount() == entities);
		CHECK(builder.telemetryDeclaratorInternCount() == declarator_interns);
		CHECK(builder.telemetryParameterListInternCount() == parameter_lists);
	}

	TEST_CASE("Parser shadow publication rejects duplicate definition without builder commit") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
void decl_builder_dup_shadow();
void decl_builder_dup_shadow() {}
void decl_builder_dup_shadow() {}
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("decl_builder_dup_shadow_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		CHECK(context.declarationCount() == 2u);
		CHECK(context.entityCount() == 1u);
	}

	TEST_CASE("buildNamespaceHandleForStructName rejects unregistered qualified spelling") {
		StringHandle qualified = StringTable::getOrInternStringHandle("ns::Widget");
		NamespaceHandle handle = buildNamespaceHandleForStructName(qualified);
		CHECK_FALSE(handle.isValid());
	}

	TEST_CASE("Parser publishes namespace free functions through DeclarationBuilder shadow path") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
namespace decl_builder_wire_parser_ns {
void wire_shadow_fn();
void wire_shadow_fn() {}
}
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("decl_builder_wire_parser_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		CHECK(context.declarationCount() == 2u);
		CHECK(context.entityCount() == 1u);
	}

	TEST_CASE("Parser shadow publication merges inline declarations across reopened namespace blocks") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
namespace decl_builder_reopened_inline_ns {
inline int reopened_inline_fn();
}
namespace decl_builder_reopened_inline_ns {
int reopened_inline_fn() { return 7; }
}
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("decl_builder_reopened_inline_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		REQUIRE(context.declarationCount() == 2u);
		REQUIRE(context.entityCount() == 1u);

		DeclarationBuilder& builder = context.declarationBuilder();
		const DeclarationRecord& declaration = builder.declaration(DeclId{1});
		const DeclarationRecord& definition = builder.declaration(DeclId{2});
		const EntityRecord& entity = builder.entity(EntityId{1});
		CHECK(declaration.entity_id == EntityId{1});
		CHECK(definition.entity_id == EntityId{1});
		CHECK(definition.previous_decl_id == declaration.id);
		CHECK(declaration.lexical_scope_id != definition.lexical_scope_id);
		CHECK(entity.owner_id);
		CHECK(entity.first_decl_id == declaration.id);
		CHECK(entity.latest_decl_id == definition.id);
		CHECK((entity.flags & DeclarationFlags::IsInline) != 0);
		CHECK((entity.flags & DeclarationFlags::IsDefinition) != 0);
	}

	TEST_CASE("Parser DeclarationBuilder shadow path keeps valid overloads parsing") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		// Valid overloads: array-bound distinctions in reference parameters.
		// The telemetry interner may collapse them, but parse must not fail.
		const std::string code = R"(
int decl_builder_wire_check_row(int (&)[3]) { return 0; }
int decl_builder_wire_check_row(int (&)[2]) { return 1; }
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("decl_builder_wire_overload_test.cpp");
		Lexer lexer(code);
		SemanticAnalysis parser_sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, parser_sema);
		const ParseResult parse_result = parser.parse();
		REQUIRE(!parse_result.is_error());
		CHECK(context.declarationCount() >= 1u);
		CHECK(context.entityCount() >= 1u);
	}

	TEST_CASE("Function-call substitution journals explicit pending-root drains") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "template<class T> T drain_id(T value) { return value; } "
			"template<class T> T drain_wrap(T value) { return drain_id<T>(value); } "
			"int main() { const short n = drain_wrap<short>(3); const int m = drain_wrap<int>(7); "
			"const long long w = drain_wrap<long long>(23); return n == 3 && m == 7 && w == 23 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 29);
		CHECK(context.binaryOperationFacts().size() == 3);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 26);
		CHECK(fixture.parser.instantiatedNodeCount() == 6);
	}

	TEST_CASE("Function-call substitution drain rollback is independent of parse order") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();
		auto globals = ScopeGuard([] {
			clearLegacyTypeTablesForTesting();
			gTemplateRegistry.clear();
			gConceptRegistry.clear();
			gSymbolTable.clear();
		});
		initialize_native_types();
		FrontendContext context;
		const std::string source = "template<class T> T drain_id(T value) { return value; } "
			"template<class T> T drain_wrap(T value) { return drain_id<T>(value); } "
			"int main() { const long long w = drain_wrap<long long>(23); const short n = drain_wrap<short>(3); "
			"const int m = drain_wrap<int>(7); return n == 3 && m == 7 && w == 23 ? 42 : 1; }";
		ScratchTransactionParserFixture fixture(context, source);
		TemplateEngine template_engine;
		fixture.parser.attachTemplateEngine(template_engine);
		REQUIRE(!fixture.parser.parse().is_error());
		fixture.semantic_analysis.run();
		CHECK(context.semanticExpressionResults().size() == 29);
		CHECK(context.binaryOperationFacts().size() == 3);
		CHECK(fixture.semantic_analysis.expressionSlotJournalMark() == 26);
		CHECK(fixture.parser.instantiatedNodeCount() == 6);
	}
}
TEST_SUITE("Diagnostics") {
	TEST_CASE("Diagnostic ID names and identity stay stable independent of message text") {
		CHECK(diagnosticIdName(DiagnosticId::PointerToReferenceType) == "PointerToReferenceType");
		CHECK(diagnosticIdName(DiagnosticId::NoteToMatchOpeningBracket) == "NoteToMatchOpeningBracket");
		CHECK(diagnosticIdName(DiagnosticId::DecltypeAutoCvQualifier) == "DecltypeAutoCvQualifier");
		CHECK(diagnosticIdName(DiagnosticId::DecltypeAutoPointerOrReference) == "DecltypeAutoPointerOrReference");
		CHECK(diagnosticIdName(DiagnosticId::DecltypeAutoStructuredBinding) == "DecltypeAutoStructuredBinding");
		CHECK(diagnosticIdName(DiagnosticId::ParameterPackDataMember) == "ParameterPackDataMember");
		CHECK(diagnosticIdName(DiagnosticId::FloatingPointModuloOperator) == "FloatingPointModuloOperator");
		CHECK(diagnosticIdName(DiagnosticId::FloatingPointBitwiseCompoundAssignment) == "FloatingPointBitwiseCompoundAssignment");
		CHECK(diagnosticIdName(DiagnosticId::FloatingPointShiftOperator) == "FloatingPointShiftOperator");
		CHECK(diagnosticIdName(DiagnosticId::FloatingPointBitwiseOperator) == "FloatingPointBitwiseOperator");
		CHECK(diagnosticIdName(DiagnosticId::AmbiguousOperatorOverload) == "AmbiguousOperatorOverload");
		CHECK(diagnosticIdName(DiagnosticId::StaticOperatorMustBeNonStaticMember) == "StaticOperatorMustBeNonStaticMember");
		CHECK(diagnosticIdName(DiagnosticId::OperatorDefaultArgumentsForbidden) == "OperatorDefaultArgumentsForbidden");
		CHECK(diagnosticIdName(DiagnosticId::AssignmentOperatorArity) == "AssignmentOperatorArity");
		CHECK(diagnosticIdName(DiagnosticId::SubscriptOperatorArity) == "SubscriptOperatorArity");
		CHECK(diagnosticIdName(DiagnosticId::ArrowOperatorArity) == "ArrowOperatorArity");
		CHECK(diagnosticIdName(DiagnosticId::IncrementDecrementOperatorForm) == "IncrementDecrementOperatorForm");
		CHECK(diagnosticIdName(DiagnosticId::OrdinaryOperatorArity) == "OrdinaryOperatorArity");
		CHECK(diagnosticIdName(DiagnosticId::DeletedCopyAssignment) == "DeletedCopyAssignment");
		CHECK(diagnosticIdName(DiagnosticId::DeletedMoveAssignment) == "DeletedMoveAssignment");
		CHECK(diagnosticIdName(DiagnosticId::ImmediateInvocationNotConstant) == "ImmediateInvocationNotConstant");
		CHECK(diagnosticIdName(DiagnosticId::DeletedCopyConstructor) == "DeletedCopyConstructor");
		CHECK(diagnosticIdName(DiagnosticId::DeletedMoveConstructor) == "DeletedMoveConstructor");
		CHECK(diagnosticIdName(DiagnosticId::AssignmentToConstObject) == "AssignmentToConstObject");
		CHECK(diagnosticIdName(DiagnosticId::OperatorOverloadNotFound) == "OperatorOverloadNotFound");
		CHECK(diagnosticIdName(DiagnosticId::DeletedOperatorFunction) == "DeletedOperatorFunction");
		CHECK(diagnosticIdName(DiagnosticId::ConstinitInitializerNotConstant) == "ConstinitInitializerNotConstant");
		CHECK(diagnosticIdName(DiagnosticId::ConstexprStaticMemberInitializerNotConstant) == "ConstexprStaticMemberInitializerNotConstant");
		CHECK(diagnosticIdName(DiagnosticId::ExplicitConstructorCopyInitialization) == "ExplicitConstructorCopyInitialization");
		CHECK(diagnosticIdName(DiagnosticId::AmbiguousConstructorCall) == "AmbiguousConstructorCall");
		CHECK(diagnosticIdName(DiagnosticId::RangeForBeginEndRequired) == "RangeForBeginEndRequired");
		CHECK(diagnosticIdName(DiagnosticId::AmbiguousDerivedToBasePointerConversion) == "AmbiguousDerivedToBasePointerConversion");
		CHECK(diagnosticIdName(DiagnosticId::InaccessibleDerivedToBasePointerConversion) == "InaccessibleDerivedToBasePointerConversion");
		CHECK(diagnosticIdName(DiagnosticId::AmbiguousBuiltInSubscriptConversion) == "AmbiguousBuiltInSubscriptConversion");
		CHECK(diagnosticIdName(DiagnosticId::UnexpectedToken) == "UnexpectedToken");
		CHECK(diagnosticIdName(DiagnosticId::MissingSemicolon) == "MissingSemicolon");
		CHECK(diagnosticIdName(DiagnosticId::UnexpectedEndOfFile) == "UnexpectedEndOfFile");

		// Same ID must serve different message templates without identity drift.
		DiagnosticEngine engine;
		uint32_t first = engine.report(
			DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
			SourceLocation::fromParts(1, 1, 0), "template one {}", {});
		uint32_t second = engine.report(
			DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
			SourceLocation::fromParts(2, 1, 0), "totally different text", {});
		CHECK(engine.diagnostic(first).id == engine.diagnostic(second).id);
	}

	TEST_CASE("Severity classification accumulates per level and flags errors") {
		DiagnosticEngine engine;
		engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning,
					  SourceLocation::fromParts(1, 1, 0), "w", {});
		engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
					  SourceLocation::fromParts(2, 1, 0), "e", {});
		engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
					  SourceLocation::fromParts(3, 1, 0), "e2", {});
		engine.report(DiagnosticId::None, DiagnosticSeverity::Note,
					  SourceLocation::fromParts(4, 1, 0), "n", {});

		CHECK(engine.count(DiagnosticSeverity::Warning) == 1);
		CHECK(engine.count(DiagnosticSeverity::Error) == 2);
		CHECK(engine.count(DiagnosticSeverity::Note) == 1);
		CHECK(engine.diagnostics().size() == 4);
		CHECK(engine.hasErrors());
		CHECK(diagnosticSeverityTag(DiagnosticSeverity::Fatal) == std::string_view("fatal error"));

		DiagnosticEngine clean_engine;
		CHECK_FALSE(clean_engine.hasErrors());
	}

	TEST_CASE("Locations and ranges are stored verbatim") {
		DiagnosticEngine engine;
		SourceRange range = SourceRange::fromLocations(
			SourceLocation::fromParts(7, 9, 1), SourceLocation::fromParts(7, 14, 1));
		uint32_t index = engine.reportWithRange(
			DiagnosticId::ExpectedCloseBracketAfterArraySize, DiagnosticSeverity::Error,
			SourceLocation::fromParts(7, 14, 1), range, "missing bracket", {});

		const Diagnostic& stored = engine.diagnostic(index);
		CHECK(stored.location.line == 7u);
		CHECK(stored.location.column == 14u);
		CHECK(stored.location.file_index == 1u);
		REQUIRE(stored.has_range());
		CHECK(stored.range.begin.column == 9u);
		CHECK(stored.range.end.column == 14u);

		// Compact record check: locations are 12 bytes (three uint32 fields).
		MESSAGE("sizeof(SourceLocation)=" << sizeof(SourceLocation)
				<< " sizeof(SourceRange)=" << sizeof(SourceRange));
		CHECK(sizeof(SourceLocation) == 12u);
	}

	TEST_CASE("Arguments render sequentially into template placeholders") {
		StringHandle interned = StringTable::getOrInternStringHandle("InternedName");
		const std::array<DiagnosticArgument, 3> mixed_arguments{
			DiagnosticArgument::text("x"),
			DiagnosticArgument::internedText(interned),
			DiagnosticArgument::unsignedInteger(2)};
		std::string rendered = renderDiagnosticMessage(
			"suffixes on declarator '{}' at {} are not supported, count {}",
			mixed_arguments);
		CHECK(rendered == "suffixes on declarator 'x' at InternedName are not supported, count 2");

		const std::array<DiagnosticArgument, 1> negative_argument{
			DiagnosticArgument::signedInteger(-42)};
		std::string signed_render = renderDiagnosticMessage(
			"line {}", negative_argument);
		CHECK(signed_render == "line -42");

		// Contract: a missing argument renders nothing for its placeholder.
		const std::array<DiagnosticArgument, 1> present_argument{
			DiagnosticArgument::unsignedInteger(1)};
		std::string missing = renderDiagnosticMessage(
			"value {}", present_argument);
		CHECK(missing == "value 1");
	}

	TEST_CASE("Accumulated diagnostics own dynamic templates and text arguments") {
		DiagnosticEngine engine;
		uint32_t index = 0;
		{
			std::string message_template = "dynamic {}";
			std::string argument_text = "before";
			std::string note_template = "note {}";
			std::string note_text = "detail";
			const std::array<DiagnosticArgument, 1> arguments{
				DiagnosticArgument::text(argument_text)};
			const std::array<DiagnosticArgument, 1> note_arguments{
				DiagnosticArgument::text(note_text)};
			index = engine.report(
				DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
				SourceLocation::fromParts(1, 1, 0), message_template, arguments);
			engine.attachNote(
				index, DiagnosticId::NoteToMatchOpeningBracket,
				SourceLocation::fromParts(1, 2, 0), note_template, note_arguments);

			// Keep the allocations alive but overwrite their bytes. A borrowed
			// string_view deterministically observes these mutations.
			message_template.assign("XXXXXXXXXX");
			argument_text.assign("mutate");
			note_template.assign("YYYYYYY");
			note_text.assign("change");
		}

		std::deque<std::string> paths{"owned.cpp"};
		std::string rendered = renderDiagnostic(engine.diagnostic(index), engine, paths);
		CHECK(rendered.find("dynamic before") != std::string::npos);
		CHECK(rendered.find("note: note detail") != std::string::npos);
	}

	TEST_CASE("Frontend diagnostic rollback restores prefix notes counts and retry indices") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& engine = context.diagnostics();
		const uint32_t prefix = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation::fromParts(1, 1, 0),
			"prefix warning", std::span<const DiagnosticArgument>{});
		engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation::fromParts(1, 2, 0), "prefix note",
			std::span<const DiagnosticArgument>{});
		const uint32_t old_note_index = engine.diagnostic(prefix).note_indices[0];
		std::deque<std::string> paths{"rollback.cpp"};
		const std::string old_rendered = renderDiagnostic(engine.diagnostic(prefix), engine, paths);

		{
			auto outer = context.beginScratchTransaction();
			const uint32_t provisional = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "temporary error",
				std::span<const DiagnosticArgument>{});
			engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "temporary prefix note",
				std::span<const DiagnosticArgument>{});
			{
				auto inner = context.beginScratchTransaction();
				engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Fatal, SourceLocation{}, "temporary fatal",
					std::span<const DiagnosticArgument>{});
				inner.commit();
			}
			CHECK(provisional == 1u);
			outer.rollback();
		}

		REQUIRE(engine.diagnostics().size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices.size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices[0] == old_note_index);
		CHECK(engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(engine.count(DiagnosticSeverity::Error) == 0u);
		CHECK(engine.count(DiagnosticSeverity::Fatal) == 0u);
		CHECK(renderDiagnostic(engine.diagnostic(prefix), engine, paths) == old_rendered);
		const uint32_t retry = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "retry error",
			std::span<const DiagnosticArgument>{});
		CHECK(retry == 1u);
		CHECK(engine.diagnostic(retry).message_template == "retry error");
	}

	TEST_CASE("Diagnostic transactions reject out of order completion and recover") {
		DiagnosticEngine engine;
		DiagnosticTransaction outer(engine);
		DiagnosticTransaction inner(engine);
		CHECK_THROWS_AS(outer.commit(), InternalError);
		CHECK_THROWS_AS(outer.rollback(), InternalError);
		engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "nested diagnostic",
			std::span<const DiagnosticArgument>{});
		inner.commit();
		outer.rollback();
		CHECK(engine.diagnostics().empty());
		CHECK(engine.count(DiagnosticSeverity::Warning) == 0u);
	}

	TEST_CASE("Frontend rollback removes diagnostics from the bound parser engine") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture(context);
		DiagnosticEngine& engine = parser_fixture.parser.diagnostics();
		{
			auto transaction = context.beginScratchTransaction();
			engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "candidate diagnostic",
				std::span<const DiagnosticArgument>{});
			transaction.rollback();
		}
		CHECK(engine.diagnostics().empty());
		CHECK(engine.count(DiagnosticSeverity::Error) == 0u);
		CHECK_FALSE(engine.hasErrors());
	}

	TEST_CASE("Frontend rollback restores diagnostics in both engines and preserves borrowed prefix text") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& frontend_engine = context.diagnostics();
		DiagnosticEngine& parser_engine = parser_fixture_context.parser.diagnostics();
		const auto add_prefix = [](DiagnosticEngine& engine) {
			const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "stable prefix",
				std::span<const DiagnosticArgument>{});
			engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "stable prefix note",
				std::span<const DiagnosticArgument>{});
			return index;
		};
		const uint32_t frontend_prefix = add_prefix(frontend_engine);
		const uint32_t parser_prefix = add_prefix(parser_engine);
		const std::string_view frontend_text = frontend_engine.diagnostic(frontend_prefix).message_template;
		const std::string_view frontend_note_text = frontend_engine.note(frontend_engine.diagnostic(frontend_prefix).note_indices[0]).message_template;
		const std::string_view parser_text = parser_engine.diagnostic(parser_prefix).message_template;
		const std::string_view parser_note_text = parser_engine.note(parser_engine.diagnostic(parser_prefix).note_indices[0]).message_template;
		{
			auto transaction = context.beginScratchTransaction();
			const uint32_t frontend_temporary = frontend_engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
				SourceLocation{}, "temporary frontend error", std::span<const DiagnosticArgument>{});
			frontend_engine.attachNote(frontend_prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "temporary frontend note",
				std::span<const DiagnosticArgument>{});
			const uint32_t parser_temporary = parser_engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Fatal,
				SourceLocation{}, "temporary parser fatal", std::span<const DiagnosticArgument>{});
			parser_engine.attachNote(parser_prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "temporary parser note",
				std::span<const DiagnosticArgument>{});
			CHECK(frontend_temporary == 1u);
			CHECK(parser_temporary == 1u);
			transaction.rollback();
		}
		REQUIRE(frontend_engine.diagnostics().size() == 1u);
		REQUIRE(parser_engine.diagnostics().size() == 1u);
		CHECK(frontend_engine.diagnostic(frontend_prefix).note_indices.size() == 1u);
		CHECK(parser_engine.diagnostic(parser_prefix).note_indices.size() == 1u);
		CHECK(frontend_engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(frontend_engine.count(DiagnosticSeverity::Error) == 0u);
		CHECK(parser_engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(parser_engine.count(DiagnosticSeverity::Fatal) == 0u);
		CHECK(frontend_text == "stable prefix");
		CHECK(frontend_note_text == "stable prefix note");
		CHECK(parser_text == "stable prefix");
		CHECK(parser_note_text == "stable prefix note");
	}

	TEST_CASE("Nested frontend diagnostic transactions commit and rollback across both engines") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		const std::array<DiagnosticEngine*, 2> engines{&context.diagnostics(), &parser_fixture_context.parser.diagnostics()};
		for (DiagnosticEngine* engine_pointer : engines) {
			DiagnosticEngine& engine = *engine_pointer;
			auto outer = context.beginScratchTransaction();
			engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "outer provisional",
				std::span<const DiagnosticArgument>{});
			{
				auto child = context.beginScratchTransaction();
				engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "child committed",
					std::span<const DiagnosticArgument>{});
				child.commit();
			}
			outer.rollback();
			CHECK(engine.diagnostics().empty());
			CHECK(engine.count(DiagnosticSeverity::Warning) == 0u);
			CHECK(engine.count(DiagnosticSeverity::Error) == 0u);

			auto committed_outer = context.beginScratchTransaction();
			engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "outer committed",
				std::span<const DiagnosticArgument>{});
			{
				auto rolled_back_child = context.beginScratchTransaction();
				engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Fatal, SourceLocation{}, "child rolled back",
					std::span<const DiagnosticArgument>{});
				rolled_back_child.rollback();
			}
			committed_outer.commit();
			REQUIRE(engine.diagnostics().size() == 1u);
			CHECK(engine.diagnostic(0).message_template == "outer committed");
			CHECK(engine.count(DiagnosticSeverity::Warning) == 1u);
			CHECK(engine.count(DiagnosticSeverity::Fatal) == 0u);
		}
	}

	TEST_CASE("Manual parser diagnostic nesting rejects frontend completion without mutation and recovers") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& parser_engine = parser_fixture_context.parser.diagnostics();
		const size_t scratch_before = context.scratchArena().currentBytes();
		const size_t canonical_before = context.canonicalTypes().size();
		const size_t roots_before = parser_fixture_context.parser.get_nodes().size();
		{
			auto frontend = context.beginScratchTransaction();
			frontend.arena().allocate(8, alignof(uint64_t));
			context.canonicalTypes().builtin(CanonicalBuiltinKind::Int);
			parser_fixture_context.parser.appendUserNode(ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{23}, TypeCategory::Int, TypeQualifier::None, 32)));
			DiagnosticTransaction manual_parser_transaction(parser_engine);
			parser_engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "manual nested diagnostic",
				std::span<const DiagnosticArgument>{});
			CHECK_THROWS_AS(frontend.commit(), InternalError);
			CHECK_THROWS_AS(frontend.rollback(), InternalError);
			CHECK(context.scratchArena().currentBytes() > scratch_before);
			CHECK(context.canonicalTypes().size() > canonical_before);
			CHECK(parser_fixture_context.parser.get_nodes().size() == roots_before + 1u);
			manual_parser_transaction.rollback();
			frontend.rollback();
		}
		CHECK(context.scratchArena().currentBytes() == scratch_before);
		CHECK(context.canonicalTypes().size() == canonical_before);
		CHECK(parser_fixture_context.parser.get_nodes().size() == roots_before);
		CHECK(parser_engine.diagnostics().empty());
		CHECK(context.diagnostics().diagnostics().empty());
		{
			auto recovery = context.beginScratchTransaction();
			recovery.commit();
		}
	}

	TEST_CASE("Rejected cross-context frontend admission unwinds both diagnostic transactions") {
		FrontendContext first;
		ScratchTransactionParserFixture first_parser(first);
		auto outer = first.beginScratchTransaction();
		{
			FrontendContext second;
			ScratchTransactionParserFixture second_parser(second);
			DiagnosticTransaction frontend_diagnostics(second.diagnostics());
			DiagnosticTransaction parser_diagnostics(second_parser.parser.diagnostics());
			CHECK_THROWS_AS(second.beginScratchTransaction(), InternalError);
			CHECK_NOTHROW(frontend_diagnostics.validateCompletion());
			CHECK_NOTHROW(parser_diagnostics.validateCompletion());
			parser_diagnostics.rollback();
			frontend_diagnostics.rollback();
		}
		outer.rollback();
	}

	TEST_CASE("Frontend completion rejects active manual diagnostic transaction before publication commit") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		{
			auto frontend = context.beginScratchTransaction();
			context.canonicalTypes().builtin(CanonicalBuiltinKind::Int);
			DiagnosticTransaction manual(context.diagnostics());
			CHECK_THROWS_AS(frontend.commit(), InternalError);
			CHECK_THROWS_AS(frontend.rollback(), InternalError);
			manual.rollback();
			frontend.rollback();
		}
		CHECK(context.canonicalTypes().size() == 0u);
		CHECK(context.diagnostics().diagnostics().empty());
	}

	TEST_CASE("Frontend rollback remains usable after rejected completion with a nested parser checkpoint") {
		FrontendContext context;
		CompileContext compile_context;
		const std::string code;
		Lexer lexer(code);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());

		const size_t scratch_before = context.scratchArena().currentBytes();
		const size_t canonical_before = context.canonicalTypes().size();
		const size_t roots_before = parser.get_nodes().size();
		{
			auto frontend = context.beginScratchTransaction();
			frontend.arena().allocate(8, alignof(uint64_t));
			context.canonicalTypes().builtin(CanonicalBuiltinKind::Int);
			parser.appendUserNode(ASTNode::emplace_node<ExpressionNode>(
				NumericLiteralNode(Token{}, uint64_t{17}, TypeCategory::Int, TypeQualifier::None, 32)));
			const size_t saved_token = parser.saveParserCursor();
			CHECK_THROWS_AS(frontend.commit(), InternalError);
			parser.discardParserCursor(saved_token);
			frontend.rollback();
		}

		CHECK(context.scratchArena().currentBytes() == scratch_before);
		CHECK(context.canonicalTypes().size() == canonical_before);
		CHECK(parser.get_nodes().size() == roots_before);
		CHECK_FALSE(parser.parse().is_error());
	}

	TEST_CASE("Frontend rollback recovers after a nested component journal rejects completion") {
		FrontendContext context;
		CompileContext compile_context;
		const std::string code;
		Lexer lexer(code);
		SemanticAnalysis sema(compile_context, gSymbolTable);
		Parser parser(lexer, compile_context, sema);
		REQUIRE(!parser.parse().is_error());
		const size_t scratch_before = context.scratchArena().currentBytes();
		const size_t canonical_before = context.canonicalTypes().size();
		const size_t roots_before = parser.get_nodes().size();
		auto frontend = context.beginScratchTransaction();
		frontend.arena().allocate(8, alignof(uint64_t));
		context.canonicalTypes().builtin(CanonicalBuiltinKind::Int);
		parser.appendUserNode(ASTNode::emplace_node<ExpressionNode>(
			NumericLiteralNode(Token{}, uint64_t{19}, TypeCategory::Int, TypeQualifier::None, 32)));
		const auto reject_completion = [&] {
			CHECK_THROWS_AS(frontend.commit(), InternalError);
			CHECK_THROWS_AS(frontend.rollback(), InternalError);
			CHECK(context.scratchArena().currentBytes() > scratch_before);
			CHECK(context.canonicalTypes().size() > canonical_before);
			CHECK(parser.get_nodes().size() == roots_before + 1);
		};

		SUBCASE("template declaration journal") {
			TemplateDeclTableTransaction nested_templates(context.templateDecls());
			reject_completion();
			nested_templates.rollback();
		}
		SUBCASE("canonical type journal") {
			CanonicalTypeTransaction nested_types(context.canonicalTypes());
			reject_completion();
			nested_types.rollback();
		}
		SUBCASE("namespace journal") {
			const size_t depth = gNamespaceRegistry.beginPublicationTransaction();
			reject_completion();
			gNamespaceRegistry.rollbackPublicationTransaction(depth);
		}
		SUBCASE("symbol table journal") {
			const size_t depth = gSymbolTable.beginPublicationTransaction();
			reject_completion();
			gSymbolTable.rollbackPublicationTransaction(depth);
		}
		SUBCASE("legacy type journal") {
			const auto mark = beginLegacyTypeRegistryJournal();
			reject_completion();
			rollbackLegacyTypeRegistryJournal(mark);
		}

		frontend.rollback();
		CHECK(context.scratchArena().currentBytes() == scratch_before);
		CHECK(context.canonicalTypes().size() == canonical_before);
		CHECK(parser.get_nodes().size() == roots_before);
	}

	TEST_CASE("Nested frontend diagnostic rollback preserves outer commit and template contexts") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& engine = context.diagnostics();
		const StringHandle outer_name = StringTable::getOrInternStringHandle("OuterDiagnosticContext");
		const StringHandle inner_name = StringTable::getOrInternStringHandle("InnerDiagnosticContext");
		auto outer = context.beginScratchTransaction();
		{
			DiagnosticEngine::TemplateContextGuard guard(engine, outer_name, SourceLocation{});
			const uint32_t outer_index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "outer warning",
				std::span<const DiagnosticArgument>{});
			{
				auto inner = context.beginScratchTransaction();
				DiagnosticEngine::TemplateContextGuard nested_guard(engine, inner_name, SourceLocation{});
				engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "inner error",
					std::span<const DiagnosticArgument>{});
				engine.attachNote(outer_index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "discarded inner note",
					std::span<const DiagnosticArgument>{});
				CHECK(engine.templateContextDepth() == 2u);
				inner.rollback();
				CHECK(engine.templateContextDepth() == 2u);
				CHECK(engine.diagnostic(outer_index).note_indices.empty());
			}
			CHECK(engine.templateContextDepth() == 1u);
			CHECK(engine.diagnostic(outer_index).instantiation_context.size() == 1u);
			CHECK(engine.diagnostic(outer_index).instantiation_context[0].template_name == outer_name);
		}
		outer.commit();
		REQUIRE(engine.diagnostics().size() == 1u);
		CHECK(engine.diagnostic(0).id == DiagnosticId::PointerToReferenceType);
		CHECK(engine.diagnostic(0).message_template == "outer warning");
		CHECK(engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(engine.count(DiagnosticSeverity::Error) == 0u);
	}

	TEST_CASE("Structured compile error survives frontend diagnostic rollback") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& engine = context.diagnostics();
		std::deque<std::string> paths{"exception.cpp"};
		std::optional<CompileError> escaped_error;
		bool caught_error = false;
		try {
			auto transaction = context.beginScratchTransaction();
			std::string message_template = "dynamic error {}";
			std::string argument_text = "payload";
			std::string note_template = "dynamic note {}";
			std::string note_text = "detail";
			const std::array<DiagnosticArgument, 1> arguments{DiagnosticArgument::text(argument_text)};
			const std::array<DiagnosticArgument, 1> note_arguments{DiagnosticArgument::text(note_text)};
			const uint32_t index = engine.report(DiagnosticId::TemplateStaticAssertFailure, DiagnosticSeverity::Fatal, SourceLocation::fromParts(4, 8, 0),
				message_template, arguments);
			engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation::fromParts(4, 3, 0), note_template, note_arguments);
			message_template.assign("XXXXXXXXXXXX");
			argument_text.assign("mutated");
			note_template.assign("YYYYYYYYYYYY");
			note_text.assign("changed");
			throw CompileError::fromStructuredDiagnostic(engine, index);
		} catch (const CompileError& error) {
			caught_error = true;
			const Diagnostic* diagnostic = error.structuredDiagnostic();
			REQUIRE(diagnostic != nullptr);
			CHECK(diagnostic->id == DiagnosticId::TemplateStaticAssertFailure);
			CHECK(diagnostic->severity == DiagnosticSeverity::Fatal);
			CHECK(std::string(error.what()) == "dynamic error payload");
			escaped_error.emplace(error);
		}
		CHECK(caught_error);
		CHECK(engine.diagnostics().empty());
		CHECK(engine.count(DiagnosticSeverity::Fatal) == 0u);
		{
			auto retry = context.beginScratchTransaction();
			for (uint32_t i = 0; i < 64u; ++i) {
				const std::array<DiagnosticArgument, 1> arguments{DiagnosticArgument::unsignedInteger(i)};
				const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "retry message {}",
					arguments);
				engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "retry note {}", arguments);
			}
			retry.rollback();
		}
		const std::string rendered = escaped_error->renderStructuredDiagnostic(paths);
		CHECK(rendered.find("TemplateStaticAssertFailure") != std::string::npos);
		CHECK(rendered.find("dynamic error payload") != std::string::npos);
		CHECK(rendered.find("note: dynamic note detail") != std::string::npos);
		CHECK(engine.diagnostics().empty());
	}

	TEST_CASE("Structured compile error metadata survives diagnostic engine destruction") {
		std::string expected_template = "owned diagnostic template ";
		expected_template.append(96, 't');
		expected_template.append(" {}");
		std::string expected_argument = "owned diagnostic argument ";
		expected_argument.append(96, 'a');
		std::optional<CompileError> escaped_error;
		{
			DiagnosticEngine engine;
			const std::array<DiagnosticArgument, 1> arguments{DiagnosticArgument::text(expected_argument)};
			const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
				SourceLocation::fromParts(3, 7, 0), expected_template, arguments);
			escaped_error.emplace(CompileError::fromStructuredDiagnostic(engine, index));
		}

		std::vector<std::string> churn;
		churn.reserve(512);
		for (uint32_t i = 0; i < 512u; ++i) churn.emplace_back(i % 2u == 0u ? 64u : 128u, static_cast<char>('A' + i % 26u));
		const Diagnostic* diagnostic = escaped_error->structuredDiagnostic();
		REQUIRE(diagnostic != nullptr);
		CHECK(diagnostic->message_template == expected_template);
		REQUIRE(diagnostic->arguments.size() == 1u);
		CHECK(diagnostic->arguments[0].text_value == expected_argument);
	}

	TEST_CASE("Owned structured diagnostic snapshots preserve notes context and value semantics") {
		const StringHandle interned = StringTable::getOrInternStringHandle("OwnedInternedName");
		std::optional<CompileError> original;
		std::deque<std::string> paths{"owned.cpp"};
		{
			DiagnosticEngine engine;
			const uint32_t decoy = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{},
				"decoy", std::span<const DiagnosticArgument>{});
			engine.attachNote(decoy, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "decoy note", std::span<const DiagnosticArgument>{});
			const StringHandle outer = StringTable::getOrInternStringHandle("OuterOwned<int>");
			const StringHandle inner = StringTable::getOrInternStringHandle("InnerOwned<long>");
			DiagnosticEngine::TemplateContextGuard outer_guard(engine, outer, SourceLocation::fromParts(2, 3, 0));
			DiagnosticEngine::TemplateContextGuard inner_guard(engine, inner, SourceLocation::fromParts(4, 5, 0));
			const std::string long_argument(96, 'L');
			const std::string long_note(80, 'N');
			const std::array<DiagnosticArgument, 5> arguments{
				DiagnosticArgument::text("short"), DiagnosticArgument::text(""), DiagnosticArgument::text(long_argument),
				DiagnosticArgument::signedInteger(-42), DiagnosticArgument::unsignedInteger(9000000000u)};
			const uint32_t index = engine.reportWithRange(DiagnosticId::ExpectedCloseBracketAfterArraySize, DiagnosticSeverity::Error,
				SourceLocation::fromParts(7, 9, 0), SourceRange::fromLocations(SourceLocation::fromParts(7, 2, 0), SourceLocation::fromParts(7, 9, 0)),
				"owned {} {} {} {} {}", arguments);
			const std::array<DiagnosticArgument, 4> note_arguments{
				DiagnosticArgument::text("note short"), DiagnosticArgument::text(long_note),
				DiagnosticArgument::signedInteger(-7), DiagnosticArgument::internedText(interned)};
			engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation::fromParts(7, 2, 0),
				"note {} {} {} {}", note_arguments);
			for (uint32_t i = 0; i < 1024u; ++i) {
				const std::array<DiagnosticArgument, 1> deep_note_argument{DiagnosticArgument::unsignedInteger(i)};
				engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation::fromParts(8, i + 1u, 0),
					"deep note {}", deep_note_argument);
			}
			original.emplace(CompileError::fromStructuredDiagnostic(engine, index));
		}

		const Diagnostic* snapshot = original->structuredDiagnostic();
		REQUIRE(snapshot != nullptr);
		CHECK(snapshot->location.line == 7u);
		CHECK(snapshot->range.begin.column == 2u);
		CHECK(snapshot->instantiation_context.size() == 2u);
		CHECK(snapshot->instantiation_context[0].template_name == StringTable::getOrInternStringHandle("OuterOwned<int>"));
		CHECK(snapshot->instantiation_context[1].template_name == StringTable::getOrInternStringHandle("InnerOwned<long>"));
		REQUIRE(snapshot->note_indices.size() == 1025u);
		CHECK(snapshot->note_indices[0] == 0u);
		CHECK(original->structuredNotes().size() == 1025u);
		CHECK(original->structuredNotes()[0].message_template == "note {} {} {} {}");
		CHECK(original->structuredNotes()[0].arguments[3].value.interned_text == interned);
		const std::string rendered = original->renderStructuredDiagnostic(paths);
		CHECK(rendered.find("owned short  ") != std::string::npos);
		CHECK(rendered.find("note: note note short") != std::string::npos);

		CompileError copied = *original;
		CompileError copy_assigned("assignment target");
		copy_assigned = copied;
		CompileError& copy_alias = copy_assigned;
		copy_assigned = copy_alias;
		CompileError moved = std::move(copy_assigned);
		CHECK(copy_assigned.structuredDiagnostic() == nullptr);
		CompileError move_assigned("move target");
		move_assigned = std::move(moved);
		CHECK(moved.structuredDiagnostic() == nullptr);
		CompileError& move_alias = move_assigned;
		move_assigned = std::move(move_alias);
		original.reset();
		CHECK(move_assigned.structuredNotes().size() == 1025u);
		CHECK(move_assigned.renderStructuredDiagnostic(paths) == rendered);
		CHECK(copied.structuredNotes().size() == 1025u);
		CHECK(copied.renderStructuredDiagnostic(paths) == rendered);
	}

	TEST_CASE("Owned structured diagnostic snapshots preserve entirely empty text") {
		std::optional<CompileError> original;
		{
			DiagnosticEngine engine;
			const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "",
				std::span<const DiagnosticArgument>{});
			engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "", std::span<const DiagnosticArgument>{});
			original.emplace(CompileError::fromStructuredDiagnostic(engine, index));
		}
		CompileError copied = *original;
		original.reset();
		CompileError moved = std::move(copied);
		REQUIRE(moved.structuredDiagnostic() != nullptr);
		CHECK(moved.structuredDiagnostic()->message_template.empty());
		REQUIRE(moved.structuredNotes().size() == 1u);
		CHECK(moved.structuredNotes()[0].message_template.empty());
		const std::deque<std::string> paths{"empty.cpp"};
		CHECK(moved.renderStructuredDiagnostic(paths).find("note:") != std::string::npos);
		CompileError legacy("legacy");
		moved = legacy;
		CHECK(moved.structuredDiagnostic() == nullptr);
		CHECK(moved.structuredNotes().empty());
		CHECK(std::string(moved.what()) == "legacy");
	}

	TEST_CASE("Deep template context snapshots remain owned after engine destruction") {
		constexpr uint32_t context_depth = 1024u;
		const StringHandle frame_name = StringTable::getOrInternStringHandle("DeepOwnedContextFrame");
		std::optional<CompileError> escaped_error;
		std::deque<std::string> paths{"deep-owned.cpp"};
		{
			DiagnosticEngine engine;
			for (uint32_t i = 0; i < context_depth; ++i) {
				engine.pushTemplateContext(frame_name, SourceLocation::fromParts(i + 1u, i % 80u + 1u, 0));
			}
			const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
				SourceLocation::fromParts(1025u, 1, 0), "deep context snapshot", std::span<const DiagnosticArgument>{});
			escaped_error.emplace(CompileError::fromStructuredDiagnostic(engine, index));
			for (uint32_t i = 0; i < context_depth; ++i) engine.popTemplateContext();
		}

		const Diagnostic* snapshot = escaped_error->structuredDiagnostic();
		REQUIRE(snapshot != nullptr);
		REQUIRE(snapshot->instantiation_context.size() == context_depth);
		CHECK(snapshot->instantiation_context.front().point_of_instantiation.line == 1u);
		CHECK(snapshot->instantiation_context.back().point_of_instantiation.line == context_depth);
		CompileError copied = *escaped_error;
		CompileError moved = std::move(copied);
		CHECK(copied.structuredDiagnostic() == nullptr);
		CHECK(moved.structuredDiagnostic()->instantiation_context.size() == context_depth);
		const std::string rendered = moved.renderStructuredDiagnostic(paths);
		CHECK(rendered.find("DeepOwnedContextFrame") != std::string::npos);
	}

	TEST_CASE("Deep frontend diagnostic rollback truncates records and prefix note indices") {
		FrontendContext context;
		ScratchTransactionParserFixture parser_fixture_context(context);
		DiagnosticEngine& engine = context.diagnostics();
		const uint32_t prefix = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "deep prefix",
			std::span<const DiagnosticArgument>{});
		engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "stable deep note", std::span<const DiagnosticArgument>{});
		const uint32_t old_note_index = engine.diagnostic(prefix).note_indices[0];
		{
			auto transaction = context.beginScratchTransaction();
			for (uint32_t i = 0; i < 1024u; ++i) {
				const uint32_t index = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{},
					"deep temporary diagnostic", std::span<const DiagnosticArgument>{});
				engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "deep temporary note", std::span<const DiagnosticArgument>{});
				engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "temporary note on prefix",
					std::span<const DiagnosticArgument>{});
			}
			transaction.rollback();
		}
		CHECK(engine.diagnostics().size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices.size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices[0] == old_note_index);
		CHECK(engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(engine.count(DiagnosticSeverity::Error) == 0u);
		const uint32_t retry = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error, SourceLocation{}, "after deep rollback",
			std::span<const DiagnosticArgument>{});
		CHECK(retry == 1u);
		CHECK(engine.diagnostic(retry).message_template == "after deep rollback");
	}

	TEST_CASE("Deep diagnostic transaction rollback restores prefix note indices") {
		DiagnosticEngine engine;
		const uint32_t prefix = engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Warning, SourceLocation{}, "deep direct prefix",
			std::span<const DiagnosticArgument>{});
		engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "stable direct note", std::span<const DiagnosticArgument>{});
		const uint32_t old_note_index = engine.diagnostic(prefix).note_indices[0];
		std::deque<DiagnosticTransaction> transactions;
		for (uint32_t i = 0; i < 1024u; ++i) {
			transactions.emplace_back(engine);
			engine.attachNote(prefix, DiagnosticId::NoteToMatchOpeningBracket, SourceLocation{}, "nested direct note", std::span<const DiagnosticArgument>{});
		}
		while (transactions.size() > 1u) {
			transactions.back().commit();
			transactions.pop_back();
		}
		transactions.back().rollback();
		transactions.pop_back();
		CHECK(engine.diagnostics().size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices.size() == 1u);
		CHECK(engine.diagnostic(prefix).note_indices[0] == old_note_index);
		CHECK(engine.count(DiagnosticSeverity::Warning) == 1u);
		CHECK(engine.count(DiagnosticSeverity::Error) == 0u);
	}

	TEST_CASE("Notes attach through pool indices and render under the parent") {
		DiagnosticEngine engine;
		uint32_t index = engine.reportWithRange(
			DiagnosticId::ExpectedCloseBracketAfterArraySize, DiagnosticSeverity::Error,
			SourceLocation::fromParts(3, 35, 0),
			SourceRange::fromLocations(SourceLocation::fromParts(3, 32, 0), SourceLocation::fromParts(3, 35, 0)),
			"Expected ']' after array size", {});
		engine.attachNote(index, DiagnosticId::NoteToMatchOpeningBracket,
						  SourceLocation::fromParts(3, 32, 0), "to match this '['", {});

		const Diagnostic& parent = engine.diagnostic(index);
		REQUIRE(parent.note_indices.size() == 1);
		CHECK(engine.note(parent.note_indices[0]).id == DiagnosticId::NoteToMatchOpeningBracket);

		std::deque<std::string> paths{"unit.cpp"};
		std::string rendered = renderDiagnostic(parent, engine, paths);
		CHECK(rendered.find("unit.cpp:3:35: error: Expected ']' after array size [ExpectedCloseBracketAfterArraySize#1003]") != std::string::npos);
		CHECK(rendered.find("unit.cpp:3:32: note: to match this '[' [NoteToMatchOpeningBracket#1051]") != std::string::npos);
	}

	TEST_CASE("Rendered lines expose machine-consumable id, line, and column") {
		DiagnosticEngine engine;
		uint32_t index = engine.report(
			DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
			SourceLocation::fromParts(2, 30, 0), "Cannot form a pointer to reference type", {});
		std::deque<std::string> paths{"m.cpp"};
		std::string rendered = renderDiagnostic(engine.diagnostic(index), engine, paths);

		// Contract: deterministic location prefix and trailing stable-id tag;
		// both parseable without message prose.
		CHECK(rendered.compare(0, 18, "m.cpp:2:30: error:") == 0);
		const std::string expected_suffix = "[PointerToReferenceType#1001]";
		REQUIRE(rendered.size() > expected_suffix.size());
		CHECK(rendered.substr(rendered.size() - expected_suffix.size()) == expected_suffix);
		CHECK(diagnosticIdNumber(DiagnosticId::ExpectedCloseBracketAfterArraySize) == 1003u);
	}

	TEST_CASE("Template-instantiation context snapshots by value at report time") {
		DiagnosticEngine engine;
		StringHandle outer = StringTable::getOrInternStringHandle("Outer<int>");
		StringHandle inner = StringTable::getOrInternStringHandle("Inner::func");
		{
			DiagnosticEngine::TemplateContextGuard outer_guard(engine, outer, SourceLocation::fromParts(10, 5, 0));
			{
				DiagnosticEngine::TemplateContextGuard inner_guard(engine, inner, SourceLocation{});
				CHECK(engine.templateContextDepth() == 2);
				engine.report(DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
							  SourceLocation::fromParts(11, 1, 0), "boom", {});
			}
			CHECK(engine.templateContextDepth() == 1);
		}
		CHECK(engine.templateContextDepth() == 0);

		REQUIRE(engine.diagnostics().size() == 1);
		const TemplateVector<TemplateInstantiationFrame, 4>& frames = engine.diagnostic(0).instantiation_context;
		REQUIRE(frames.size() == 2);
		CHECK(frames[0].template_name == outer);
		CHECK(frames[1].template_name == inner);
	}

	TEST_CASE("CompileError bridge preserves what() and carries structured payload") {
		DiagnosticEngine engine;
		const std::array<DiagnosticArgument, 1> declarator_argument{
			DiagnosticArgument::text("decl")};
		uint32_t index = engine.report(
			DiagnosticId::MultipleAsmSuffixesOnDeclarator, DiagnosticSeverity::Error,
			SourceLocation::fromParts(4, 6, 0),
			"Multiple __asm suffixes on declarator '{}' are not supported",
			declarator_argument);

		try {
			throw CompileError::fromStructuredDiagnostic(engine, index);
		} catch (const CompileError& caught) {
			CHECK(std::string(caught.what()) ==
				  "Multiple __asm suffixes on declarator 'decl' are not supported");
			const Diagnostic* payload = caught.structuredDiagnostic();
			REQUIRE(payload != nullptr);
			CHECK(payload->id == DiagnosticId::MultipleAsmSuffixesOnDeclarator);
			CHECK(payload->location.line == 4u);
			CHECK(payload->location.column == 6u);
		}

		// Copying the exception (throw does this implicitly) keeps the payload.
		try {
			throw CompileError::fromStructuredDiagnostic(engine, index);
		} catch (const std::runtime_error& copied) {
			const CompileError* compile_copy = dynamic_cast<const CompileError*>(&copied);
			REQUIRE(compile_copy != nullptr);
			CHECK(compile_copy->structuredDiagnostic() != nullptr);
			CHECK(std::string(compile_copy->what()).find("'decl'") != std::string::npos);
		}
	}

	TEST_CASE("Legacy construction counts toward outside-engine inventory; bridge does not") {
		uint64_t before = diagnosticsEmittedOutsideEngineCount();
		{
			CompileError legacy("legacy failure path");
			const uint64_t after_legacy_construction = diagnosticsEmittedOutsideEngineCount();
			CompileError legacy_copy = legacy;
			CompileError& legacy_alias = legacy_copy;
			legacy_copy = legacy_alias;
			CHECK(diagnosticsEmittedOutsideEngineCount() == after_legacy_construction);
		}
		uint64_t after_legacy = diagnosticsEmittedOutsideEngineCount();
		CHECK(after_legacy == before + 1);

		{
			DiagnosticEngine engine;
			uint32_t index = engine.report(
				DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
				SourceLocation::fromParts(1, 1, 0), "structured", {});
			CompileError bridged = CompileError::fromStructuredDiagnostic(engine, index);
			(void)bridged;
		}
		CHECK(diagnosticsEmittedOutsideEngineCount() == after_legacy);
	}

	TEST_CASE("Speculative ParseResult errors do not count as emitted diagnostics") {
		uint64_t before = diagnosticsEmittedOutsideEngineCount();
		ParseResult speculative_error = ParseResult::error(
			"probe rejected", Token(Token::Type::Identifier, std::string_view("probe"), 1, 1, 0));
		REQUIRE(speculative_error.is_error());
		CHECK(diagnosticsEmittedOutsideEngineCount() == before);
	}

	TEST_CASE("Lexer maps diagnostic locations back to original source coordinates") {
		const std::array<SourceLineMapping, 2> line_map{
			SourceLineMapping{0, 40, 0},
			SourceLineMapping{1, 7, 1}};
		const std::deque<std::string> paths{"main.cpp", "included.hpp"};
		Lexer lexer("first\nsecond\n", line_map, paths);
		Token first = lexer.next_token();
		Token second = lexer.next_token();

		SourceLocation first_location = lexer.getSourceLocation(first);
		SourceLocation second_location = lexer.getSourceLocation(second);
		CHECK(first_location.line == 40u);
		CHECK(first_location.file_index == 0u);
		CHECK(second_location.line == 7u);
		CHECK(second_location.file_index == 1u);
		// Token columns follow the existing lexer convention and identify the
		// column immediately after the token spelling.
		CHECK(second_location.column == 7u);
	}

	TEST_CASE("Converted pointer-to-reference diagnostic carries structured payload end to end") {
		std::string_view code;
		SUBCASE("Parenthesized lvalue-reference alias") {
			code = "using R = int&;\nint main(){ int x = sizeof(R(*)); return x; }\n";
		}
		SUBCASE("Chained reference alias") {
			code = "using R = short&;\nusing Alias = R;\nint main(){ return sizeof(Alias(*)); }\n";
		}
		SUBCASE("Nested rvalue-reference alias declarator") {
			code = "using R = long long&&;\nint main(){ return sizeof(R((**))); }\n";
		}
		Lexer location_lexer(code);
		SourceLocation expected_pointer_location{};
		while (true) {
			Token token = location_lexer.next_token();
			if (token.value() == "*") {
				expected_pointer_location = location_lexer.getSourceLocation(token);
				break;
			}
			REQUIRE(token.type() != Token::Type::EndOfFile);
		}
		Lexer lexer(code);
		CompileContext local_context;
		SemanticAnalysis parser_sema(local_context, gSymbolTable);
		Parser parser(lexer, local_context, parser_sema);

		bool threw = false;
		try {
			parser.parse();
		} catch (const CompileError& caught) {
			threw = true;
			const Diagnostic* payload = caught.structuredDiagnostic();
			REQUIRE(payload != nullptr);
			CHECK(payload->id == DiagnosticId::PointerToReferenceType);
			CHECK(payload->severity == DiagnosticSeverity::Error);
			CHECK(payload->location.line == expected_pointer_location.line);
			CHECK(payload->location.column == expected_pointer_location.column);
			CHECK(payload->location.file_index == expected_pointer_location.file_index);
			CHECK(std::string(caught.what()) == "Cannot form a pointer to reference type");

			std::deque<std::string> paths{"probe.cpp"};
			std::string rendered = caught.renderStructuredDiagnostic(paths);
			CHECK(rendered.find("error: Cannot form a pointer to reference type [PointerToReferenceType#1001]") != std::string::npos);
		}
		CHECK(threw);
	}

	TEST_CASE("Template friend declaration resolves its member primary by identity") {
		clearLegacyTypeTablesForTesting();
		gTemplateRegistry.clear();
		gConceptRegistry.clear();
		gSymbolTable.clear();

		const std::string code = R"(
struct FriendPayload {};
template <typename T>
struct WideOwner {
	template <typename U> struct WideBox { U inner; };
};
template <typename T>
struct NarrowOwner {
	template <typename U> struct NarrowBox { U inner; };
};
struct FriendHostWide {
	template <typename T>
	friend struct WideOwner<T>::WideBox<int>;
	int markerWide = 1;
};
struct FriendHostNarrow {
	template <typename T>
	friend struct NarrowOwner<T>::NarrowBox<int>;
	int markerNarrow = 2;
};
)";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("template_friend_member_identity.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		REQUIRE(!parser.parse().is_error());

		const StructDeclarationNode* wide_host = nullptr;
		const StructDeclarationNode* narrow_host = nullptr;
		for (const ASTNode& node : parser.get_nodes()) {
			if (!node.is<StructDeclarationNode>()) {
				continue;
			}
			const StructDeclarationNode& candidate = node.as<StructDeclarationNode>();
			if (candidate.name() ==
				StringTable::getOrInternStringHandle("FriendHostWide")) {
				wide_host = &candidate;
			} else if (candidate.name() ==
				StringTable::getOrInternStringHandle("FriendHostNarrow")) {
				narrow_host = &candidate;
			}
		}
		REQUIRE(wide_host != nullptr);
		REQUIRE(narrow_host != nullptr);

		const std::span<const ASTNode> wide_friends =
			wide_host->friend_declarations();
		REQUIRE(wide_friends.size() == 1u);
		REQUIRE(wide_friends[0].is<FriendDeclarationNode>());
		const FriendDeclarationNode& wide_friend =
			wide_friends[0].as<FriendDeclarationNode>();

		const std::span<const ASTNode> narrow_friends =
			narrow_host->friend_declarations();
		REQUIRE(narrow_friends.size() == 1u);
		REQUIRE(narrow_friends[0].is<FriendDeclarationNode>());
		const FriendDeclarationNode& narrow_friend =
			narrow_friends[0].as<FriendDeclarationNode>();

		// A friend naming member specialization arguments uses the exact-
		// specialization representation, not the legacy all-specializations kind.
		CHECK(wide_friend.kind() == FriendKind::Class);
		CHECK(narrow_friend.kind() == FriendKind::Class);

		// The member primary resolves by identity: both declarations name a
		// distinct member template, and the same-spelling-bound primaries are
		// different AST nodes with different owner-derived template names.
		REQUIRE(wide_friend.class_declaration() != nullptr);
		REQUIRE(narrow_friend.class_declaration() != nullptr);
		CHECK(wide_friend.class_declaration() != narrow_friend.class_declaration());
		CHECK(StringTable::getStringView(wide_friend.class_template_name()) ==
			"WideOwner::WideBox"sv);
		CHECK(StringTable::getStringView(narrow_friend.class_template_name()) ==
			"NarrowOwner::NarrowBox"sv);

		// The granted specialization arguments are retained.
		REQUIRE(wide_friend.class_template_arguments().size() == 1u);
		REQUIRE(narrow_friend.class_template_arguments().size() == 1u);
	}

	TEST_CASE("Record size inventory for stored diagnostic records") {
		// Cold-path records; sizes documented here so future layout changes
		// are conscious decisions rather than accidents.
		MESSAGE("sizeof(DiagnosticArgument)=" << sizeof(DiagnosticArgument));
		MESSAGE("sizeof(TemplateInstantiationFrame)=" << sizeof(TemplateInstantiationFrame));
		MESSAGE("sizeof(DiagnosticNote)=" << sizeof(DiagnosticNote));
		MESSAGE("sizeof(Diagnostic)=" << sizeof(Diagnostic));

		static_assert(sizeof(DiagnosticArgument) <= 32, "argument slot must stay compact");
		static_assert(sizeof(SourceRange) == 24, "range packs two compact locations");
		CHECK(true);
	}
}

TEST_SUITE("TemplatePayloadHandles") {
	using namespace FlashCpp;

	TEST_CASE("Copying and mutating a typed value identity leaves the original payload unchanged") {
		const StringHandle member_name = StringTable::getOrInternStringHandle("payload_member");
		const StringHandle owner_name = StringTable::getOrInternStringHandle("PayloadOwner");
		const NonTypeValueIdentity identity = NonTypeValueIdentity::makeMemberPointer(
			nativeTypeIndex(TypeCategory::Int), member_name, 3, owner_name);

		TemplateTypeArg original = TemplateTypeArg::makeValueIdentity(identity);
		TemplateTypeArg copy = original;
		REQUIRE(original.typed_value_identity_handle.isValid());
		CHECK(copy.typed_value_identity_handle == original.typed_value_identity_handle);

		copy.updateTypedValueIdentity([](NonTypeValueIdentity& value) {
			value.value = 9;
		});

		CHECK(original.valueIdentity().value == 3);
		CHECK(copy.valueIdentity().value == 9);
		CHECK(copy.typed_value_identity_handle.index != original.typed_value_identity_handle.index);
	}

	TEST_CASE("Function signature payloads keep copy-on-write value semantics") {
		FunctionSignature signature;
		signature.return_type_index = nativeTypeIndex(TypeCategory::Int);
		signature.parameter_type_indices.push_back(nativeTypeIndex(TypeCategory::Int));
		signature.calling_convention = CallingConvention::Cdecl;

		TemplateTypeArg original;
		original.type_index = nativeTypeIndex(TypeCategory::Int);
		original.setFunctionSignature(signature);
		TemplateTypeArg copy = original;
		REQUIRE(original.hasFunctionSignature());
		CHECK(copy.function_signature_handle == original.function_signature_handle);

		copy.updateFunctionSignature([](FunctionSignature& value) {
			value.is_variadic = true;
		});

		CHECK_FALSE(original.functionSignature().is_variadic);
		CHECK(copy.functionSignature().is_variadic);
		CHECK(copy.function_signature_handle.index != original.function_signature_handle.index);
	}

	TEST_CASE("Equal payload content under different handles keeps identity equal") {
		const StringHandle template_name = StringTable::getOrInternStringHandle("PayloadIdentityTemplate");
		const StringHandle member_name = StringTable::getOrInternStringHandle("same_member");
		const StringHandle owner_name = StringTable::getOrInternStringHandle("SameOwner");
		const NonTypeValueIdentity identity = NonTypeValueIdentity::makeMemberPointer(
			nativeTypeIndex(TypeCategory::Int), member_name, 7, owner_name);

		TemplateTypeArg first = TemplateTypeArg::makeValueIdentity(identity);
		TemplateTypeArg second = TemplateTypeArg::makeValueIdentity(identity);
		REQUIRE(first.typed_value_identity_handle.isValid());
		REQUIRE(second.typed_value_identity_handle.isValid());
		CHECK(first.typed_value_identity_handle.index != second.typed_value_identity_handle.index);
		CHECK(first == second);
		CHECK(first.hash() == second.hash());

		FunctionSignature signature;
		signature.return_type_index = nativeTypeIndex(TypeCategory::Int);
		signature.parameter_type_indices.push_back(nativeTypeIndex(TypeCategory::Char));
		first.setFunctionSignature(signature);
		second.setFunctionSignature(signature);
		CHECK(first.function_signature_handle.index != second.function_signature_handle.index);
		CHECK(first == second);
		CHECK(first.hash() == second.hash());

		const TemplateTypeArg first_args[] = { first };
		const TemplateTypeArg second_args[] = { second };
		const TemplateInstantiationKey first_key = makeInstantiationKey(template_name, first_args);
		const TemplateInstantiationKey second_key = makeInstantiationKey(template_name, second_args);
		CHECK(first_key == second_key);
		CHECK(TemplateInstantiationKeyHash{}(first_key) == TemplateInstantiationKeyHash{}(second_key));
	}

	TEST_CASE("Structural-class non-type arguments retain persistent arena identity") {
		StructuralClassValue& value = gStructuralClassValues.emplace_back();
		value.type_index = TypeIndex{0, TypeCategory::Struct};
		StructuralClassValueMember member;
		member.name = StringTable::getOrInternStringHandle("structural_member");
		member.scalar_value = NonTypeValueIdentity::makeConcrete(11, nativeTypeIndex(TypeCategory::Int));
		value.members.push_back(member);

		const NonTypeValueIdentity identity = NonTypeValueIdentity::makeStructuralClass(value.type_index, &value);
		TemplateTypeArg original = TemplateTypeArg::makeValueIdentity(identity);
		TemplateTypeArg copy = original;
		REQUIRE(original.typed_value_identity_handle.isValid());
		REQUIRE(original.typedValueIdentity()->structural_value == &value);
		CHECK(copy.typedValueIdentity()->structural_value == &value);

		copy.updateTypedValueIdentity([](NonTypeValueIdentity& mutated) {
			mutated.value = 0;
		});
		CHECK(original.valueIdentity().structural_value == &value);
		CHECK(original.valueIdentity().value == identity.value);
		CHECK(copy.valueIdentity().value == 0);
	}

	TEST_CASE("Parser-only deep callable chain completes without lowering") {
		const char* code = R"CPP(// Each result retains the next callable's signature through semantic queries
// and lowering. Exercise the chain with the normal executable stack setting.
int fn0(int value) { return value + 2; }

int (*fn1(int))(int) { return fn0; }
int (*(*fn2(int))(int))(int) { return fn1; }
int (*(*(*fn3(int))(int))(int))(int) { return fn2; }
int (*(*(*(*fn4(int))(int))(int))(int))(int) { return fn3; }
int (*(*(*(*(*fn5(int))(int))(int))(int))(int))(int) { return fn4; }
int (*(*(*(*(*(*fn6(int))(int))(int))(int))(int))(int))(int) { return fn5; }
int (*(*(*(*(*(*(*fn7(int))(int))(int))(int))(int))(int))(int))(int) { return fn6; }
int (*(*(*(*(*(*(*(*fn8(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn7; }
int (*(*(*(*(*(*(*(*(*fn9(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn8; }
int (*(*(*(*(*(*(*(*(*(*fn10(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn9; }
int (*(*(*(*(*(*(*(*(*(*(*fn11(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn10; }
int (*(*(*(*(*(*(*(*(*(*(*(*fn12(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn11; }
int (*(*(*(*(*(*(*(*(*(*(*(*(*fn13(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn12; }
int (*(*(*(*(*(*(*(*(*(*(*(*(*(*fn14(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn13; }
int (*(*(*(*(*(*(*(*(*(*(*(*(*(*(*fn15(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) { return fn14; }
int (*(*(*(*(*(*(*(*(*(*(*(*(*(*(*(*fn16(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int))(int) {
	return fn15;
}

int main() {
	return fn16(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(0)(40) == 42 ? 0 : 1;
}
)CPP";
		FrontendContext context;
		CompileContext test_context;
		test_context.setInputFile("rare_payload_deep_parser_only.cpp");
		Lexer lexer(code);
		SemanticAnalysis sema(test_context, gSymbolTable);
		Parser parser(lexer, test_context, sema);
		const ParseResult result = parser.parse();

		REQUIRE(!result.is_error());
		CHECK(parser.get_nodes().size() >= 18u);

		MESSAGE("value identity arena entries=" << gTemplateValueIdentities.size()
			<< " used=" << gTemplateValueIdentities.usedBytes()
			<< " peak=" << gTemplateValueIdentities.peakUsedBytes()
			<< " reserved=" << gTemplateValueIdentities.reservedBytes());
		MESSAGE("function signature arena entries=" << gTemplateFunctionSignatures.size()
			<< " used=" << gTemplateFunctionSignatures.usedBytes()
			<< " peak=" << gTemplateFunctionSignatures.peakUsedBytes()
			<< " reserved=" << gTemplateFunctionSignatures.reservedBytes());
		MESSAGE("scratch arena peak=" << context.scratchArena().peakBytes()
			<< " reserved=" << context.scratchArena().peakReservedBytes());
	}
}

TEST_SUITE("TemplateArgumentList") {
	TEST_CASE("TemplateArgumentList owns out-of-line storage and preserves value semantics") {
		static_assert(sizeof(TemplateArgumentVector) <= 32);
		static_assert(sizeof(std::optional<TemplateArgumentVector>) <= 40);

		TemplateArgumentVector original;
		original.push_back(TemplateTypeArg::makeValue(1, TypeCategory::Int));
		original.push_back(TemplateTypeArg::makeValue(2, TypeCategory::Int));
		REQUIRE(original.size() == 2u);

		TemplateArgumentVector copy = original;
		copy[0].value = 9;
		CHECK(original[0].value == 1);
		CHECK(copy[0].value == 9);

		const std::span<const TemplateTypeArg> view = original;
		CHECK(view.size() == 2u);
		CHECK(view.data() == original.data());
		CHECK(view[1].value == 2);

		original.insert_at(1, TemplateTypeArg::makeValue(3, TypeCategory::Int));
		REQUIRE(original.size() == 3u);
		CHECK(original[1].value == 3);

		original.erase(original.begin() + 1);
		REQUIRE(original.size() == 2u);
		CHECK(original[1].value == 2);

		const TemplateTypeArg source_args[] = { TemplateTypeArg::makeValue(4, TypeCategory::Int) };
		TemplateArgumentVector from_span{std::span<const TemplateTypeArg>(source_args)};
		REQUIRE(from_span.size() == 1u);
		CHECK(from_span[0].value == 4);
	}
}
