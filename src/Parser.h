#pragma once

#include <cmath>
#include <chrono>
#include <array>
#include <exception>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <charconv>
#include <cstdlib>
#include <algorithm>
#include <numeric>
#include <cstdint>
#include <string_view>
#include <source_location>
#include <functional>
#include <type_traits>
#include <span>

#include "AstNodeTypes.h"
#include "Lexer.h"
#include "Token.h"
#include "SymbolTable.h"
#include "CompileContext.h"
#include "SemanticTypes.h"
#include "TemplateRegistry.h"  // Includes ConceptRegistry as well
#include "ParserTypes.h"		 // Unified parsing types (Phase 1)
#include "ParserScopeGuards.h" // RAII scope guards (Phase 3)
#include "LazyMemberResolver.h" // For gLazyMemberResolver used in createBoundIdentifier
#include "ParserInternal.h"

#ifndef WITH_DEBUG_INFO
#define WITH_DEBUG_INFO 0
#endif // WITH_DEBUG_INFO

#ifndef WITH_PARSER_RUNTIME_STATS
#define WITH_PARSER_RUNTIME_STATS 0
#endif // WITH_PARSER_RUNTIME_STATS

#if WITH_PARSER_RUNTIME_STATS
#define FLASHCPP_PARSER_RUNTIME_CONCAT_INNER(a, b) a##b
#define FLASHCPP_PARSER_RUNTIME_CONCAT(a, b) FLASHCPP_PARSER_RUNTIME_CONCAT_INNER(a, b)
#define FLASHCPP_PARSER_RUNTIME_PHASE(name) \
	auto FLASHCPP_PARSER_RUNTIME_CONCAT(_flashcpp_parser_runtime_timer_, __LINE__) = makeRuntimePhaseTimer(RuntimePhase::name)
#else
#define FLASHCPP_PARSER_RUNTIME_PHASE(name)
#endif

using namespace std::literals::string_view_literals;

ASTNode makeFunctionalCastTypeSpecifierNode(const TypeInfo& instantiated_type_info, const Token& inst_type_token);

enum class ConstraintSatisfaction : uint8_t;

// A non-type template argument expression whose semantic identity is fully
// captured by its interned structural AST node: bool and unsigned integral
// literals. Other NTTP forms keep the surrounding call site deferred.
inline bool isStampableNttpLiteralExpression(const ExpressionNode& expr) {
	if (std::holds_alternative<BoolLiteralNode>(expr)) {
		return true;
	}
	if (const NumericLiteralNode* literal = std::get_if<NumericLiteralNode>(&expr)) {
		return isIntegralType(literal->type()) &&
			std::holds_alternative<unsigned long long>(literal->value());
	}
	return false;
}

inline constexpr std::string_view kUnderlyingTypeIntrinsicPrefix = "__underlying_type("sv;
inline constexpr std::string_view kUnderlyingTypeIntrinsicSuffix = ")"sv;

inline bool isEncodedUnderlyingTypeIntrinsic(std::string_view type_name) {
	return type_name.starts_with(kUnderlyingTypeIntrinsicPrefix) &&
		   type_name.ends_with(kUnderlyingTypeIntrinsicSuffix);
}

struct PublishedTemplateParameterBinding {
	TemplateDeclId template_decl{};
	uint32_t parameter_index = 0;
};

inline std::string_view extractEncodedUnderlyingTypeArgument(std::string_view type_name) {
	return type_name.substr(
		kUnderlyingTypeIntrinsicPrefix.size(),
		type_name.size() - kUnderlyingTypeIntrinsicPrefix.size() - kUnderlyingTypeIntrinsicSuffix.size());
}

inline StringHandle makeEncodedUnderlyingTypeIntrinsicName(std::string_view arg_name) {
	return StringTable::getOrInternStringHandle(
		StringBuilder()
			.append(kUnderlyingTypeIntrinsicPrefix)
			.append(arg_name)
			.append(kUnderlyingTypeIntrinsicSuffix)
			.commit());
}

// Resets the per-compilation template instantiation counters.
// Must be called once at the start of every parse() invocation so that
// iteration counts and trip flags from a previous compilation (e.g. in a
// long-lived compiler driver or language server) do not bleed over.
void resetTemplateInstantiationCounters();
void resetTemplateCycleStacks();

// Shared finite-instantiation guards for class and function templates
// (GCC/Clang -ftemplate-depth style). Once tripped, stays tripped until reset.
bool isTemplateInstantiationLimitTripped();
void tripTemplateInstantiationLimit(std::string_view reason);

// Exact specialization lookup for spelling-only readers. Defined in
// Parser_Templates_Class.cpp, which owns the shared class-template helpers.
std::optional<ASTNode> lookupExactClassSpecializationForReader(Parser& parser, std::string_view template_name, std::span<const TemplateTypeArg> arguments);

// RAII scope that counts one instantiation attempt and nesting level.
// Check allowed() immediately after construction; if false, do not instantiate.
class TemplateInstantiationAttemptScope {
public:
	TemplateInstantiationAttemptScope(std::string_view template_name, size_t arg_count);
	~TemplateInstantiationAttemptScope();

	TemplateInstantiationAttemptScope(const TemplateInstantiationAttemptScope&) = delete;
	TemplateInstantiationAttemptScope& operator=(const TemplateInstantiationAttemptScope&) = delete;

	bool allowed() const { return allowed_; }
	std::string_view deny_message() const { return deny_message_; }
	size_t nesting_depth() const { return nesting_depth_; }

private:
	bool allowed_ = true;
	bool nesting_entered_ = false;
	size_t nesting_depth_ = 0;
	std::string deny_message_;
};

namespace ConstExpr {
class Evaluator;
struct EvalResult;
}

namespace SemanticValidation {

// Whether a sizeof operand that still uses a dependent placeholder is reported
// as invalid or left for the point of instantiation. The sizeof-expression
// emit sites validate concrete operands and reject; requirement validity runs
// on a substituted requirement that may still be dependent and defers.
enum class SizeofOperandDependence : uint8_t {
	Reject,
	Defer,
};

// One sizeof operand's validity. Pointer operands have no completeness
// requirement; void, function, unknown-bound array, zero-extent array, and
// incomplete record operands are invalid ([expr.sizeof]/2). Returns the
// operand's name, or nullopt when the operand is valid for sizeof.
std::optional<StringHandle> findInvalidSizeofTypeOperand(const TypeSpecifierNode& type_spec, SizeofOperandDependence dependence);

// Applies findInvalidSizeofTypeOperand to every sizeof(type) operand in root.
std::optional<StringHandle> findInvalidConcreteSizeofTypeOperand(const ASTNode& root, SizeofOperandDependence dependence);
}
class FrontendContext;
class SemanticAnalysis;


// RAII helper to execute a cleanup function on scope exit
// Usage: ScopeGuard guard([&]() { cleanup(); });
template <typename Func>
class ScopeGuard {
public:
	explicit ScopeGuard(Func&& cleanup) : cleanup_(std::forward<Func>(cleanup)), active_(true) {}
	~ScopeGuard() {
		if (active_)
			cleanup_();
	}

	// Prevent copying
	ScopeGuard(const ScopeGuard&) = delete;
	ScopeGuard& operator=(const ScopeGuard&) = delete;

	// Allow moving
	ScopeGuard(ScopeGuard&& other) noexcept : cleanup_(std::move(other.cleanup_)), active_(other.active_) {
		other.active_ = false;
	}

	// Dismiss the guard (don't run cleanup)
	void dismiss() { active_ = false; }

private:
	Func cleanup_;
	bool active_;
};

// Deduction guide for ScopeGuard
template <typename Func>
ScopeGuard(Func) -> ScopeGuard<Func>;

enum class SubstitutedDefaultArgumentPolicy {
	None,
	SubstituteTemplateParameters,
	ExpressionSubstitutor
};

struct SubstitutedMemberFunctionShell {
	ASTNode declaration_node;
	DeclarationNode* declaration;
	ASTNode function_node;
	FunctionDeclarationNode* function;
	TypeSpecifierNode return_type;
	StringHandle effective_name;
};

namespace ParserExpressionDependency {

bool nodeHasDeferredTemplateDependency(
	const ASTNode& node,
	const TemplateParamNameVector& current_template_param_names);

} // namespace ParserExpressionDependency

class ParseResult {
public:
	struct Error {
		std::string error_message_;
		Token token_;
		DiagnosticId diagnostic_id_ = DiagnosticId::None;
	};

	ParseResult() : value_or_error_(std::monostate{}) {}
	ParseResult(ASTNode node) : value_or_error_(node) {}
	ParseResult(std::string error_message, Token token)
		: value_or_error_(Error{std::move(error_message), std::move(token), DiagnosticId::None}) {}
	ParseResult(Error error) : value_or_error_(std::move(error)) {}

	bool is_error() const {
		return std::holds_alternative<Error>(value_or_error_);
	}

	// The structured DiagnosticId when this result came from a rule report that
	// used the DiagnosticEngine, or None for an unstructured syntax probe. The
	// declaration dispatch uses this to tell an originating rejection apart from
	// a speculative parse failure that may still be an expression.
	DiagnosticId diagnostic_id() const {
		return is_error() ? std::get<Error>(value_or_error_).diagnostic_id_ : DiagnosticId::None;
	}

	bool is_null() const {
		return std::holds_alternative<std::monostate>(value_or_error_);
	}

	std::optional<ASTNode> node() const {
		if (is_error() || is_null()) {
			return std::nullopt;
		}
		return std::get<ASTNode>(value_or_error_);
	}

	bool has_value() const {
		return std::holds_alternative<ASTNode>(value_or_error_);
	}

	const std::string& error_message() const {
		static const std::string empty;
		return is_error() ? std::get<Error>(value_or_error_).error_message_ : empty;
	}

	const Token& error_token() const {
		static const Token empty_token;
		return is_error() ? std::get<Error>(value_or_error_).token_ : empty_token;
	}

		// Format error message with file:line:column information and include stack
	std::string format_error(const std::deque<std::string>& file_paths,
							 std::span<const SourceLineMapping> line_map = {},
							 const Lexer* lexer = nullptr) const {
		if (!is_error())
			return "";

		const auto& err = std::get<Error>(value_or_error_);
		const Token& tok = err.token_;
		std::string result;

				// Build include stack by walking parent chain
		if (!line_map.empty() && tok.line() > 0 && tok.line() <= line_map.size()) {
			std::vector<size_t> include_chain;
			size_t current = tok.line();

						// Walk up the parent chain
			while (current > 0 && current <= line_map.size()) {
				const auto& mapping = line_map[current - 1];
				include_chain.push_back(current);
				current = mapping.parent_line;
			}

						// Reverse to get main file first
			std::reverse(include_chain.begin(), include_chain.end());

						// Show the include chain (skip the last one as it's the error location itself)
			if (include_chain.size() > 1) {
				for (size_t i = 0; i < include_chain.size() - 1; ++i) {
					size_t line_idx = include_chain[i];
					const auto& mapping = line_map[line_idx - 1];
					if (mapping.source_file_index < file_paths.size()) {
						result += "In file included from " + file_paths[mapping.source_file_index];
						result += ":" + std::to_string(mapping.source_line);
						if (i + 1 < include_chain.size() - 1) {
							result += ",\n";
						} else {
							result += ":\n";
						}
					}
				}
			}
		}

				// Primary error location
		size_t error_line = tok.line();
		size_t error_file_index = tok.file_index();

				// Map preprocessed line to source line if line_map is available
		if (!line_map.empty() && tok.line() > 0 && tok.line() <= line_map.size()) {
			const auto& mapping = line_map[tok.line() - 1];
			error_line = mapping.source_line;
			error_file_index = mapping.source_file_index;
		}

		if (error_file_index < file_paths.size()) {
			result += file_paths[error_file_index] + ":" +
					  std::to_string(error_line) + ":" +
					  std::to_string(tok.column()) + ": ";
		} else {
			result += "<unknown>:" + std::to_string(error_line) + ":" +
					  std::to_string(tok.column()) + ": ";
		}

		result += "error: " + err.error_message_;

				// Add the source line if lexer is provided
		if (lexer && tok.line() > 0) {
			std::string line_text = lexer->get_line_text(tok.line());
			if (!line_text.empty()) {
				result += "\n  " + line_text;
								// Add a caret pointing to the error column
				if (tok.column() > 0) {
					result += "\n  ";
					for (size_t i = 1; i < tok.column(); ++i) {
						result += " ";
					}
					result += "^";
				}
			}
		}

		return result;
	}

	static ParseResult success(ASTNode node = ASTNode{}) {
		return ParseResult(node);
	}
	static ParseResult error(const std::string& error_message, Token token) {
		return ParseResult(error_message, std::move(token));
	}
	// Report a structured Error diagnostic at the token's macro-mapped source
	// location and construct the matching error in one step. The message template
	// and its arguments are recorded on the diagnostic and rendered once for the
	// error. The engine and lexer are explicit because ParseResult owns neither;
	// callers with a Parser use Parser::error / Parser::errorf.
	static ParseResult error(DiagnosticEngine& diagnostics, Lexer& lexer, DiagnosticId id,
							 const Token& token, std::string_view message_template,
							 std::span<const DiagnosticArgument> arguments) {
		diagnostics.report(
			id, DiagnosticSeverity::Error, lexer.getSourceLocation(token), message_template, arguments);
		return ParseResult(Error{renderDiagnosticMessage(message_template, arguments), token, id});
	}
	static ParseResult null() {
		return ParseResult();
	}

private:
	std::variant<std::monostate, ASTNode, Error> value_or_error_;
};

// Phase 2: Unified Qualified Identifier Parser Result Structure
// This consolidates all qualified identifier parsing into a single interface
struct QualifiedIdParseResult {
	std::vector<StringHandle> namespaces;
	Token final_identifier;
	std::optional<TemplateArgumentVector> template_args;
	bool has_template_arguments;

	QualifiedIdParseResult(std::span<const StringHandle> ns, const Token& id)
		: namespaces(ns.begin(), ns.end()), final_identifier(id), has_template_arguments(false) {}

	QualifiedIdParseResult(std::span<const StringHandle> ns, const Token& id,
						   const TemplateArgumentVector& args)
		: namespaces(ns.begin(), ns.end()), final_identifier(id), template_args(args), has_template_arguments(true) {}
};

struct NamedTemplateTypeDeduction {
	StringHandle name;
	TemplateTypeArg argument;
};

struct NamedTemplateArgPackDeduction {
	StringHandle name;
	TemplateArgumentVector arguments;
};

// Result of consuming ::member type access and ... pack expansion after template arguments
// in a base class specifier. Shared across all base class parsing sites.
struct BaseClassPostTemplateInfo {
	std::vector<QualifiedTypeMemberAccess> member_type_chain;
	std::optional<Token> member_name_token;
	bool is_pack_expansion = false;
};

// Result of building a template parameter-to-argument substitution map.
// Used by ExpressionSubstitutor and other template instantiation sites.
struct SubstitutionParamMap {
	std::unordered_map<std::string_view, TemplateTypeArg> param_map;
	std::vector<std::string_view> param_order;

	bool empty() const { return param_map.empty(); }
};

inline TemplateTypeArg enrichTemplateArgForParameter(
	const TemplateParameterNode& param,
	TemplateTypeArg arg) {
	if (param.kind() == TemplateParameterKind::Type &&
		!arg.is_value &&
		arg.type_index.is_valid()) {
		const TypeInfo* semantic_type_info = tryGetTypeInfo(arg.type_index);
		if (semantic_type_info != nullptr &&
			!semantic_type_info->isDependentPlaceholder()) {
			ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
				arg.type_index.withCategory(semantic_type_info->typeEnum()));
			if (resolved_alias.terminal_type_info != nullptr &&
				resolved_alias.terminal_type_info->typeEnum() != TypeCategory::Invalid) {
				semantic_type_info = resolved_alias.terminal_type_info;
			}
			if (semantic_type_info->typeEnum() != TypeCategory::Invalid) {
				arg.type_index = FlashCpp::canonicalizeTemplateIdentityTypeIndex(
					semantic_type_info->registeredTypeIndex().withCategory(
						semantic_type_info->typeEnum()));
				arg.setCategory(semantic_type_info->typeEnum());
			}
		}
	}
	if (param.kind() != TemplateParameterKind::Template) {
		return arg;
	}
	arg.is_template_template_arg = true;
	if (!arg.template_name_handle.isValid()) {
		if (arg.type_index.is_valid()) {
			if (const TypeInfo* ti = tryGetTypeInfo(arg.type_index)) {
				arg.template_name_handle = ti->name_;
			}
		}
		if (!arg.template_name_handle.isValid() && arg.dependent_name.isValid()) {
			arg.template_name_handle = arg.dependent_name;
		}
	}
	return arg;
}

// Build a SubstitutionParamMap from a params container and a template_args container.
// The params container must support operator[] and size() with ASTNode elements
// (works with both TemplateAstNodeVector and std::vector<ASTNode>).
// The arg container must support operator[] and size()
// (works with std::vector<TemplateTypeArg> and std::span<const TemplateTypeArg>).
template <typename ParamsContainer, typename ArgContainer>
inline SubstitutionParamMap buildSubstitutionParamMap(
	const ParamsContainer& template_params,
	const ArgContainer& template_args) {
	SubstitutionParamMap result;
	result.param_order.reserve(std::min(template_params.size(), template_args.size()));
	for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
		const TemplateParameterNode* param = tryGetTemplateParameterNode(template_params[i]);
		if (param == nullptr) {
			continue;
		}
		TemplateTypeArg arg_to_insert = enrichTemplateArgForParameter(*param, template_args[i]);
		result.param_map[param->name()] = arg_to_insert;
		result.param_order.push_back(param->name());
	}
	return result;
}

inline SubstitutionParamMap buildSubstitutionParamMap(
	const TemplateEnvironment& environment) {
	SubstitutionParamMap result;
	auto append_environment = [&](auto&& self, const TemplateEnvironment* current) -> void {
		if (current == nullptr) {
			return;
		}
		self(self, current->parent);
		for (const TemplateBinding& binding : current->bindings) {
			if (binding.is_pack || binding.args.empty()) {
				continue;
			}
			if (!binding.name.isValid()) {
				continue;
			}
			TemplateTypeArg arg_to_insert = binding.args.front();
			if (binding.kind == TemplateParameterKind::Template) {
				arg_to_insert.is_template_template_arg = true;
				if (!arg_to_insert.template_name_handle.isValid()) {
					if (arg_to_insert.type_index.is_valid()) {
						if (const TypeInfo* ti = tryGetTypeInfo(arg_to_insert.type_index)) {
							arg_to_insert.template_name_handle = ti->name_;
						}
					}
					if (!arg_to_insert.template_name_handle.isValid() &&
						arg_to_insert.dependent_name.isValid()) {
						arg_to_insert.template_name_handle = arg_to_insert.dependent_name;
					}
				}
			}
			std::string_view name_view = StringTable::getStringView(binding.name);
			if (name_view.empty()) {
				continue;
			}
			result.param_map[name_view] = arg_to_insert;
			result.param_order.push_back(name_view);
		}
	};
	append_environment(append_environment, &environment);
	return result;
}

template <typename ParamsContainer>
inline std::vector<std::string_view> buildTemplateParamNames(
	const ParamsContainer& template_params) {
	std::vector<std::string_view> param_names;
	param_names.reserve(template_params.size());
	for (const auto& template_param_node : template_params) {
		const TemplateParameterNode* template_param =
			tryGetTemplateParameterNode(template_param_node);
		if (template_param == nullptr) {
			continue;
		}
		param_names.push_back(template_param->name());
	}
	return param_names;
}

// Convert a successful ConstExpr::EvalResult into a TemplateTypeArg for non-type
// template arguments.  This consolidates the bool/ull/int dispatch that was
// previously duplicated at every default-argument and alias-materialization site.
// Declared here (not in TemplateRegistry_Types.h) to avoid a dependency on
// ConstExprEvaluator.h from the template-registry header.
TemplateTypeArg templateTypeArgFromEvalResult(const ConstExpr::EvalResult& eval_result);
TemplateTypeArg templateTypeArgFromEvalResult(
	const ConstExpr::EvalResult& eval_result,
	const TypeSpecifierNode& target_type);

// Instantiation backtrace.  Unlike current_instantiation_ctx_ (which is RAII
// and clears during stack unwinding), this string persists through exception propagation
// so that catch sites can report it.  Populated by ScopedParserInstantiationContext on
// the first destructor invocation during unwinding; cleared by the catch site after use.
inline std::string g_parser_instantiation_notes;

struct DeferredBaseReplayContextScope;

class TemplateEngine;

namespace FlashCpp::Tests {
class ScratchTransactionParserFixture;
}

struct ClassInstantiationCache;

// Published declaration identity of a template-owned template-template argument.
// The primary TemplateDeclId names the member template declaration; the
// canonical enclosing specialization carries the concrete outer arguments.
struct PublishedTemplateArgumentIdentity {
	TemplateDeclId primary{};
	TypeId owner_specialization{};
};

class Parser {
	friend void throwAmbiguousClassTemplatePartialSpecialization(Parser& parser, std::string_view template_name);
	// Friend classes that need access to private members
	friend class FrontendContext;
	friend class FlashCpp::Tests::ScratchTransactionParserFixture;
	friend class ExpressionSubstitutor;
	friend class ConstExpr::Evaluator;  // Allow constexpr evaluator to instantiate templates
	friend class TemplateInstantiationHelper;  // Allow shared template helper to instantiate templates
	friend class SemanticAnalysis;
	friend class TemplateEngine;
	friend class FlashCpp::FunctionParsingScopeGuard;  // Access current_function_, setup_member_function_context, etc.
	friend struct DeferredBaseReplayContextScope;
	friend ConstraintEvaluationResult evaluateRequiresExpressionConstraint(const RequiresExpressionNode& requires_expr,
		const TemplateArgumentVector& template_args, const TemplateParamNameViewVector& template_param_names, Parser& parser,
		std::span<const TemplateParameterNode> template_params);
	friend ConstraintEvaluationResult evaluateConstraint(const ASTNode& root, const TemplateArgumentVector& root_arguments,
		const TemplateParamNameViewVector& root_names, Parser& parser, std::span<const TemplateParameterNode> root_parameters);
	template <typename ParserLike, typename ParamContainer, typename ArgContainer>
	friend TypeIndex resolveDependentMemberTemplateSubstitutionArtifacts(
		ParserLike& parser,
		const ASTNode* original_type_node,
		const TypeSpecifierNode& original_type_spec,
		const ParamContainer& template_params,
		const ArgContainer& template_args,
		TypeIndex substituted_type_index,
		bool resolve_concrete_owner,
		bool resolve_concrete_owner_artifact,
		bool resolve_materialized_member_alias);

public:
	static constexpr size_t default_ast_tree_size_ = 256 * 1024;

#if WITH_PARSER_RUNTIME_STATS
	struct RuntimeStats;
#endif

	explicit Parser(Lexer& lexer, CompileContext& context, SemanticAnalysis& semantic_analysis);
	~Parser();

	// Frontend publication boundary for the cursor, append-only roots, and
	// parse-context stacks.
	std::size_t saveParserCursor();
	void commitParserPublicationDeferredFrontRoots(std::size_t handle, bool outermost);
	// Required hard-use default-argument publications escape enclosing
	// speculative probe rollback by replaying outside the aborted transaction.
	size_t requiredDefaultArgReplayMark() const;
	uint64_t currentRequiredDefaultArgReplaySegment() const;
	void recordRequiredDefaultArgPublication(const TemplateParameterNode& param, std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args, NamespaceHandle source_namespace);
	void completeRequiredDefaultArgTransaction(size_t mark, bool committed, bool allow_replay);
	void discardRequiredDefaultArgReplaysForOwner(const void* owner);
	void drainRequiredDefaultArgReplays();
	void validateParserPublicationCheckpoint(std::size_t handle) const;
	void validateParserPublicationContexts(std::size_t handle, bool rollback) const;
	void restoreParserCursor(std::size_t handle);
	void validateParserPublicationRollback(std::size_t handle) const;
	void rollbackParserPublication(std::size_t handle);
	void discardParserCursor(std::size_t handle);

	ParseResult parse() {
		resetTemplateInstantiationCounters();
		gSymbolTable.reset();
		gSymbolTable.setDiagnosticEngine(context_.diagnostics());
		bindPersistentScopePublication(gSymbolTable);
		register_builtin_functions();
		ParseResult parseResult;
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			runtime_stats_ = RuntimeStats{};
			runtime_phase_stack_.clear();
		}
		FLASHCPP_PARSER_RUNTIME_PHASE(ParseLoop);
#endif
#if FLASHCPP_LOG_LEVEL >= 2	// Info level progress logging
		size_t top_level_count = 0;
		auto start_time = std::chrono::high_resolution_clock::now();
#endif
				// The main parse loop: process top-level nodes until EOF or error
		while (!peek().is_eof() && !parseResult.is_error()) {
			try {
				parseResult = parse_top_level_node();
			} catch (const std::bad_any_cast& e) {
				FLASH_LOG(General, Error, "bad_any_cast during parsing at ", peek_info().value(), ": ", e.what());
				parseResult = ParseResult::error("Internal compiler error: bad_any_cast during parsing", peek_info());
				break;
			}
#if FLASHCPP_LOG_LEVEL >= 2	// Info level progress logging
			++top_level_count;
						// Log progress every 500 top-level nodes
			if (top_level_count % 500 == 0) {
				auto now = std::chrono::high_resolution_clock::now();
				auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time).count();
				FLASH_LOG(General, Info, "[Progress] Parsed ", top_level_count, " top-level nodes in ", elapsed_ms, " ms");
			}
#endif
		}

#if FLASHCPP_LOG_LEVEL >= 2	// Info level progress logging
				// Log final summary (even on error) for debugging
		auto total_time = std::chrono::duration_cast<std::chrono::milliseconds>(
							  std::chrono::high_resolution_clock::now() - start_time)
							  .count();
		FLASH_LOG(General, Info, "[Progress] Parsing ", (parseResult.is_error() ? "stopped" : "complete"), ": ",
				  top_level_count, " top-level nodes, ", ast_nodes_.size(), " AST nodes in ", total_time, " ms");
#endif

		if (parseResult.is_error()) {
			last_error_ = parseResult.error_message();
		}
		drainRequiredDefaultArgReplays();
		return parseResult;
	}

	const auto& get_nodes() const { return ast_nodes_; }
	void setRuntimeStatsEnabled(bool enabled);
	void reserveSavedTokenStorage(size_t saved_token_capacity);
	void printRuntimeStats() const;
#if WITH_PARSER_RUNTIME_STATS
	bool runtimeStatsEnabled() const { return runtime_stats_enabled_; }
	const RuntimeStats& runtimeStats() const { return runtime_stats_; }
#endif

	// Returns true if the node at `index` in `get_nodes()` was added via the
	// late-materialization helpers (`registerLateMaterializedTopLevelNode*`),
	// i.e., it is a template instantiation / synthesized root rather than a
	// user-written top-level declaration. See the lifecycle contract below.
	bool isInstantiatedNode(size_t index) const {
		return index < ast_node_is_instantiated_.size()
			&& ast_node_is_instantiated_[index] != 0;
	}

	// Returns true when the node at `index` is a late-materialized top-level
	// struct root. These are tracked separately from user-written source nodes
	// for codegen/drain consumption even though they still live in ast_nodes_
	// for parser/sema lifecycle purposes.
	bool isInstantiatedStructNode(size_t index) const {
		return isInstantiatedNode(index)
			&& index < ast_nodes_.size()
			&& ast_nodes_[index].is<StructDeclarationNode>();
	}

	// Number of user-written top-level nodes (added during initial parsing).
	size_t userNodeCount() const {
		size_t n = 0;
		for (size_t i = 0; i < ast_node_is_instantiated_.size(); ++i) {
			if (ast_node_is_instantiated_[i] == 0) {
				++n;
			}
		}
		// Account for any tail entries that predate tracking (shouldn't happen
		// in practice because all append sites go through appendUserNode, but
		// treat trailing unmarked entries as user nodes).
		if (ast_nodes_.size() > ast_node_is_instantiated_.size()) {
			n += ast_nodes_.size() - ast_node_is_instantiated_.size();
		}
		return n;
	}

	// Number of late-materialized / instantiated top-level nodes.
	size_t instantiatedNodeCount() const {
		size_t n = 0;
		for (size_t i = 0; i < ast_node_is_instantiated_.size(); ++i) {
			if (ast_node_is_instantiated_[i] != 0) {
				++n;
			}
		}
		return n;
	}
	bool semanticRootDrainStarted() const { return semantic_root_drain_started_; }
	std::vector<ASTNode> takePendingSemanticRoots() {
		semantic_root_drain_started_ = true;
		std::vector<ASTNode> pending_roots = std::move(pending_semantic_roots_);
		journalDrainedPendingRoots(pending_roots);
		pending_semantic_root_keys_.clear();
		return pending_roots;
	}
	void clearPendingSemanticRoots() {
		semantic_root_drain_started_ = true;
		journalDrainedPendingRoots(pending_semantic_roots_);
		pending_semantic_roots_.clear();
		pending_semantic_root_keys_.clear();
	}
	bool enqueuePendingSemanticRootIfNeeded(const ASTNode& node) {
		return enqueuePendingSemanticRoot(node);
	}
	SemanticAnalysis& semanticAnalysis() {
		return semantic_analysis_;
	}
	const SemanticAnalysis& semanticAnalysis() const {
		return semantic_analysis_;
	}
	void attachTemplateEngine(TemplateEngine& engine);
	TemplateEngine& templateEngine();
	const TemplateEngine& templateEngine() const;
	DiagnosticEngine& diagnostics() {
		return context_.diagnostics();
	}
	const DiagnosticEngine& diagnostics() const {
		return context_.diagnostics();
	}
	void normalizePendingSemanticRoots();
	ASTNode get_inner_node(ASTNode node) const {
		return node;
	}

	template <typename T>
	bool is(ASTNode node) const {
		return node.is<T>();
	}

	template <typename T>
	T& as(ASTNode node) {
		return node.as<T>();
	}

	template <typename T>
	const T& as(ASTNode node) const {
		return node.as<T>();
	}

	template <typename T>
	T& as(ParseResult parse_result) {
		auto node = parse_result.node();
		return node ? node->as<T>() : ASTNode{}.as<T>();
	}

	std::string get_last_error() const { return last_error_; }

#if WITH_DEBUG_INFO
	std::optional<int> break_at_line_;
#endif // WITH_DEBUG_INFO

private:
	Lexer& lexer_;
	CompileContext& context_;
	Token current_token_;
	Token injected_token_;  // Phase 5: For >> splitting in nested templates (Uninitialized = empty)
	std::vector<ASTNode> ast_nodes_;
	// Parallel to ast_nodes_: ast_node_is_instantiated_[i] is non-zero when
	// ast_nodes_[i] was added via registerLateMaterializedTopLevelNode* (i.e.,
	// it is a template instantiation / late-materialized root). User-written
	// nodes pushed during initial parsing have their bit set to 0.
	//
	// Maintained in lockstep with ast_nodes_ via the appendUserNode /
	// registerLateMaterializedTopLevelNode* / eraseTopLevelNodeAt helpers.
	std::vector<uint8_t> ast_node_is_instantiated_;
	// Dedup set for late-materialized (instantiated) top-level nodes.
	// Keyed by ASTNode::raw_pointer() which is stable for the node's lifetime
	// (ChunkedAnyVector storage). Prevents duplicate pushes of the same
	// instantiated struct/function, which would cause LNK2005 "symbol defined
	// multiple times" at link time when codegen iterates the list. See
	// docs/2026-04-21-phase5-slice-g-analysis.md item #8.
	std::unordered_set<const void*> instantiated_node_keys_;
	std::vector<ASTNode> pending_semantic_roots_;
	std::unordered_set<const void*> pending_semantic_root_keys_;
	// Once semantic analysis starts draining pending roots it can re-enter the
	// parser from inside its pass, where publication journals are not allowed.
	bool semantic_root_drain_started_ = false;
	SemanticAnalysis& semantic_analysis_;
	FrontendContext* publication_journal_context_ = nullptr;
	TemplateEngine* templateEngine_ = nullptr;
	std::vector<ASTNode> ast_discarded_nodes_;  // Keep discarded nodes alive to prevent memory corruption
	std::string last_error_;
	struct RequiredDefaultArgReplay {
		size_t param_index = 0;
		uint64_t replay_segment = 0;
		std::vector<TemplateParameterNode> template_params;
		std::vector<TemplateTypeArg> template_args;
		NamespaceHandle source_namespace{};
		const void* candidate_owner = nullptr;
		bool needs_replay = false;
	};
	std::vector<RequiredDefaultArgReplay> pending_required_default_arg_replays_;
	uint64_t next_required_default_arg_replay_segment_ = 1;
	const void* active_required_default_candidate_ = nullptr;
	bool force_reparse_required_default_arg_ = false;
	bool draining_required_default_arg_replays_ = false;

	// Track current function for __FUNCTION__, __func__, __PRETTY_FUNCTION__
	// Store pointer to the FunctionDeclarationNode which contains all the info we need
	const FunctionDeclarationNode* current_function_ = nullptr;

	// Track current linkage for extern "C" blocks
	Linkage current_linkage_ = Linkage::None;
	// True only while parsing the declaration directly following `extern "C"` or
	// `extern "C++"` (not declarations inside an extern block).
	bool direct_linkage_specification_declaration_ = false;

	// Track last calling convention found in parse_type_and_name()
	// This is used to communicate calling convention from type parsing to function declaration
	CallingConvention last_calling_convention_ = CallingConvention::Default;

		// Result of constructor/destructor lookahead detection
	struct ConstructorLookaheadResult {
		bool detected = false;
		bool is_destructor = false;
	};

	// Track current struct context for member function parsing
	struct MemberFunctionContext {
		StringHandle struct_name;  // Points directly into source text from lexer token
		TypeIndex struct_type_index;
		const StructDeclarationNode* struct_node;	// Pointer to the struct being parsed
		StructTypeInfo* local_struct_info;   // Pointer to local struct_info being built (for static member lookup)
		bool has_implicit_this = true;
	};
	std::vector<MemberFunctionContext> member_function_context_stack_;

	// Track current struct being parsed (for nested class support)
	struct StructParsingContext {
		std::string_view struct_name;  // Points directly into source text from lexer token
		StructDeclarationNode* struct_node;	// Pointer to the struct being parsed
		StructTypeInfo* local_struct_info = nullptr;	 // Pointer to StructTypeInfo being built (for static member lookup)
		NamespaceHandle namespace_handle = NamespaceHandle{0};  // Namespace where the struct is declared
		std::vector<StringHandle> imported_members;	// Members imported via using-declarations
		bool has_inherited_constructors = false;	 // True if constructors are inherited from base class
		const StructDeclarationNode* injected_class_pattern_node = nullptr;
		// Exact declaration found by ordinary lookup for the injected-class-name.
		// A partial-specialization body looks up the primary declaration, while the
		// injected type denotes injected_class_pattern_node.
		const StructDeclarationNode* injected_class_lookup_declaration = nullptr;
	};
	std::vector<StructParsingContext> struct_parsing_context_stack_;
	void bindInjectedClassIdentity(
		TypeSpecifierNode& type_spec,
		const TypeInfo& looked_up_type) const;

	// Store parsed explicit template arguments for cross-function access
	// This allows template arguments parsed in one function (e.g., parse_primary_expression)
	// to be accessible in another function (e.g., parse_postfix_expression) for template instantiation
	std::optional<TemplateArgumentVector> pending_explicit_template_args_;
	const std::span<const TypeSpecifierNode>* current_explicit_call_arg_types_ = nullptr;
	// The member-name token of the active explicit member-template call, so a
	// selection failure is diagnosed at the name the call wrote rather than at
	// whatever token the parser advanced to while instantiating candidates.
	const Token* current_explicit_member_token_ = nullptr;

	// Handle-based save/restore to avoid cursor position collisions
	// Each save gets a unique handle from a static incrementing counter
	using SaveHandle = size_t;

public:
#if WITH_PARSER_RUNTIME_STATS
	enum class RuntimePhase : uint8_t {
		ParseLoop,
		TopLevelNode,
		TypeSpecifier,
		Expression,
		UnaryExpression,
		PostfixExpression,
		PrimaryExpression,
		FunctionArguments,
		ExplicitTemplateArgumentProbe,
		ExpressionTypeResolution,
		StatementOrDeclaration,
		Block,
		StructDeclaration,
		TemplateDeclaration,
		DelayedFunctionBody,
		FunctionBody,
		ClassTemplateInstantiation,
		AliasMaterialization,
		Count
	};

	struct RuntimePhaseStat {
		size_t calls = 0;
		int64_t inclusive_time_us = 0;
		int64_t self_time_us = 0;
		// Per-phase save/restore/discard counts — directly shows which parse phase backtracks most
		size_t saves = 0;
		size_t restores = 0;
		size_t discards = 0;
		// AST nodes (ChunkedAnyVector slots) allocated during this phase
		size_t ast_nodes_allocated = 0;
	};

	struct RuntimePhaseFrame {
		RuntimePhase phase;
		std::chrono::high_resolution_clock::time_point start;
		int64_t child_time_us = 0;
		size_t ast_nodes_at_start = 0;  // gChunkedAnyStorage.size() snapshot for allocation tracking
		size_t child_ast_nodes_allocated = 0;  // Allocations attributed to nested phases
	};

	struct RuntimeStats {
		size_t tokens_advanced = 0;
		size_t lookahead_peeks = 0;
		size_t lookahead_tokens_consumed = 0;
		size_t save_count = 0;
		size_t restore_count = 0;
		size_t restore_lexer_only_count = 0;
		size_t discard_count = 0;
		size_t missing_restore_count = 0;
		size_t active_saves = 0;
		size_t peak_active_saves = 0;
		size_t saved_token_slots_peak = 0;
		size_t saved_token_capacity_peak = 0;
		size_t saved_token_capacity_growths = 0;
		size_t saved_token_holes_peak = 0;
		size_t saved_token_reserved_bytes_peak = 0;
		size_t restore_ast_nodes_scanned = 0;
		size_t restore_ast_nodes_preserved = 0;
		size_t restore_ast_nodes_discarded = 0;
		size_t type_specifier_triggered_template_instantiations = 0;
		size_t class_template_instantiation_cache_hits = 0;
		size_t expression_context_normal_calls = 0;
		size_t expression_context_decltype_calls = 0;
		size_t expression_context_template_arg_calls = 0;
		size_t expression_context_requires_clause_calls = 0;
		size_t expression_context_concept_definition_calls = 0;
		size_t expression_binary_loop_iterations = 0;
		size_t expression_binary_operators_consumed = 0;
		size_t expression_template_disambiguation_checks = 0;
		size_t expression_template_disambiguation_success = 0;
		size_t expression_template_disambiguation_breaks = 0;
		size_t expression_rhs_recursive_calls = 0;
		size_t expression_ternary_operators = 0;
		size_t unary_c_style_cast_probes = 0;
		size_t unary_c_style_cast_successes = 0;
		size_t unary_c_style_cast_backtracks = 0;
		int64_t save_time_us = 0;
		int64_t restore_time_us = 0;
		int64_t restore_lexer_only_time_us = 0;
		int64_t discard_time_us = 0;
		// restore_token_delta_hist[i]: how many restores had a token-advance delta in the bucket.
		// Buckets: [0]=0, [1]=1, [2]=2, [3]=3-4, [4]=5-9, [5]=10-19, [6]=20-49, [7]=50+
		std::array<size_t, 8> restore_token_delta_hist{};
		// lookahead_depth_hist[i]: how many peek_token(N) calls with depth N in the bucket.
		// Buckets: [0]=1, [1]=2, [2]=3, [3]=4, [4]=5-9, [5]=10+
		std::array<size_t, 6> lookahead_depth_hist{};
		std::array<RuntimePhaseStat, static_cast<size_t>(RuntimePhase::Count)> phase_stats{};
	};

	class ScopedRuntimePhaseTimer {
	public:
		ScopedRuntimePhaseTimer(Parser& parser, RuntimePhase phase)
			: parser_(&parser), phase_(phase), enabled_(parser.runtime_stats_enabled_) {
			if (!enabled_) {
				return;
			}
			parser_->runtime_phase_stack_.push_back(RuntimePhaseFrame{
				.phase = phase_,
				.start = std::chrono::high_resolution_clock::now(),
				.child_time_us = 0,
				.ast_nodes_at_start = gChunkedAnyStorage.size(),
				.child_ast_nodes_allocated = 0});
			++parser_->runtime_stats_.phase_stats[static_cast<size_t>(phase_)].calls;
		}

		~ScopedRuntimePhaseTimer() {
			if (!enabled_) {
				return;
			}
			auto end = std::chrono::high_resolution_clock::now();
			RuntimePhaseFrame frame = parser_->runtime_phase_stack_.back();
			parser_->runtime_phase_stack_.pop_back();
			int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(end - frame.start).count();
			RuntimePhaseStat& stat = parser_->runtime_stats_.phase_stats[static_cast<size_t>(phase_)];
			stat.inclusive_time_us += elapsed_us;
			int64_t self_time_us = elapsed_us - frame.child_time_us;
			if (self_time_us < 0) {
				FLASH_LOG(Parser, Warning, "Parser runtime phase child time exceeded elapsed time for ",
						  runtimePhaseName(phase_));
				self_time_us = 0;
			}
			stat.self_time_us += self_time_us;
			size_t alloc_delta = gChunkedAnyStorage.size() - frame.ast_nodes_at_start;
			stat.ast_nodes_allocated += (alloc_delta - frame.child_ast_nodes_allocated);
			if (!parser_->runtime_phase_stack_.empty()) {
				parser_->runtime_phase_stack_.back().child_time_us += elapsed_us;
				parser_->runtime_phase_stack_.back().child_ast_nodes_allocated += alloc_delta;
			}
		}

	private:
		Parser* parser_;
		RuntimePhase phase_;
		bool enabled_ = false;
	};

	ScopedRuntimePhaseTimer makeRuntimePhaseTimer(RuntimePhase phase) {
		return ScopedRuntimePhaseTimer(*this, phase);
	}

	static std::string_view runtimePhaseName(RuntimePhase phase) {
		switch (phase) {
		case RuntimePhase::ParseLoop:
			return "parse loop";
		case RuntimePhase::TopLevelNode:
			return "top-level node";
		case RuntimePhase::TypeSpecifier:
			return "parse_type_specifier";
		case RuntimePhase::Expression:
			return "parse_expression";
		case RuntimePhase::UnaryExpression:
			return "parse_unary_expression";
		case RuntimePhase::PostfixExpression:
			return "parse_postfix_expression";
		case RuntimePhase::PrimaryExpression:
			return "parse_primary_expression";
		case RuntimePhase::FunctionArguments:
			return "parse_function_arguments";
		case RuntimePhase::ExplicitTemplateArgumentProbe:
			return "parse_explicit_template_arguments_as_result";
		case RuntimePhase::ExpressionTypeResolution:
			return "get_expression_type";
		case RuntimePhase::StatementOrDeclaration:
			return "parse_statement_or_declaration";
		case RuntimePhase::Block:
			return "parse_block";
		case RuntimePhase::StructDeclaration:
			return "parse_struct_declaration";
		case RuntimePhase::TemplateDeclaration:
			return "parse_template_declaration";
		case RuntimePhase::DelayedFunctionBody:
			return "parse_delayed_function_body";
		case RuntimePhase::FunctionBody:
			return "parse_function_body";
		case RuntimePhase::ClassTemplateInstantiation:
			return "try_instantiate_class_template";
		case RuntimePhase::AliasMaterialization:
			return "alias materialization";
		case RuntimePhase::Count:
			break;
		}
		return "unknown";
	}
#endif

private:
#if WITH_PARSER_RUNTIME_STATS
	bool runtime_stats_enabled_ = false;
	size_t ast_nodes_baseline_ = 0;  // gChunkedAnyStorage.size() when stats were enabled
	RuntimeStats runtime_stats_;
	std::vector<RuntimePhaseFrame> runtime_phase_stack_;
#endif

	// Delayed function body parsing for inline member functions
	struct DelayedFunctionBody {
		FunctionDeclarationNode* func_node;		// The function node to attach body to
		SaveHandle body_start;				   // Handle to saved position at '{' (or 'try' for function-try-blocks)
		SaveHandle initializer_list_start;	   // Handle to saved position at ':' for constructor initializer list
		StringHandle struct_name;				  // For member function context
		TypeIndex struct_type_index;				 // For member function context
		StructDeclarationNode* struct_node;		// Pointer to struct being parsed
		bool has_initializer_list;			   // True if constructor has an initializer list to re-parse
		bool is_constructor;					 // Special handling for constructors
		bool is_destructor;						// Special handling for destructors
		ConstructorDeclarationNode* ctor_node;   // For constructors (nullptr for regular functions)
		DestructorDeclarationNode* dtor_node;	  // For destructors (nullptr for regular functions)
		TemplateParamNameVector template_param_names; // For template member functions
		bool is_member_function_template = false; // True when this is a member function template (template<T> void f())
														  // as opposed to a regular member of a template class
		bool is_free_function = false;			   // True for non-member friend functions defined inside a class body
		bool has_function_try = false;			   // True when body_start is at '{' inside a function-try-block
												  // (i.e. 'try' was already consumed; catch clauses follow the body)
		bool is_late_replay = false;				   // Restore lexer state without rolling back committed top-level AST nodes
	};
	std::vector<DelayedFunctionBody> delayed_function_bodies_;

	// Deferred template class member function bodies (for two-phase lookup)
	// These are populated when parsing a template class definition and need to be
	// attached to the TemplateClassDeclarationNode for parsing during instantiation
	std::vector<DeferredTemplateMemberBody> pending_template_deferred_bodies_;

	// Template member function body for delayed instantiation
	// This stores the token position and template parameter info for re-parsing
	struct TemplateMemberFunctionBody {
		SaveHandle body_start;						   // Handle to saved position at '{'
		std::vector<std::string_view> template_param_names; // Names of template parameters (e.g., "T", "U") - from Token storage
		FunctionDeclarationNode* template_func_node;		 // The original template function node
	};
	// Map from template function to its body info
	std::unordered_map<FunctionDeclarationNode*, TemplateMemberFunctionBody> template_member_function_bodies_;

	// Track if we're currently parsing a template class (to skip delayed body parsing)
	bool parsing_template_class_ = false;
	// Track when an inline namespace declaration was prefixed with 'inline'
	bool pending_inline_namespace_ = false;
	struct ActiveTemplateParameterState {
		TemplateParamNameVector names;	 // Names of current template parameters - from Token storage
		TemplateParameterKindVector kinds;
		TemplateTypeCategoryVector non_type_categories;
		TemplateVector<PublishedTemplateParameterBinding, 4> published_bindings;

		bool empty() const { return names.empty(); }
		size_t size() const { return names.size(); }

		void clear() {
			names.clear();
			kinds.clear();
			non_type_categories.clear();
			published_bindings.clear();
		}

		void resetPublishedBindings() {
			published_bindings.clear();
			published_bindings.reserve(names.size());
			for (size_t index = 0; index < names.size(); ++index) {
				published_bindings.push_back({});
			}
		}

		void resetNonTypeCategories(size_t count) {
			non_type_categories.clear();
			non_type_categories.reserve(count);
			for (size_t i = 0; i < count; ++i) {
				non_type_categories.push_back(TypeCategory::Invalid);
			}
		}

		void padNonTypeCategoriesToNameCount() {
			if (non_type_categories.size() > names.size()) {
				throw InternalError("ActiveTemplateParameterState category slots out of sync");
			}
			while (non_type_categories.size() < names.size()) {
				non_type_categories.push_back(TypeCategory::Invalid);
			}
		}

		void setNames(const TemplateParamNameVector& param_names) {
			names = param_names;
			kinds.clear();
			resetNonTypeCategories(names.size());
			resetPublishedBindings();
		}

		void setNames(TemplateParamNameVector&& param_names) {
			names = std::move(param_names);
			kinds.clear();
			resetNonTypeCategories(names.size());
			resetPublishedBindings();
		}

		void setNamesAndKinds(const TemplateParamNameVector& param_names,
							  const TemplateParameterKindVector& param_kinds) {
			names = param_names;
			kinds = param_kinds;
			resetNonTypeCategories(names.size());
			resetPublishedBindings();
		}

		void setNamesAndKinds(TemplateParamNameVector&& param_names,
							  TemplateParameterKindVector&& param_kinds) {
			names = std::move(param_names);
			kinds = std::move(param_kinds);
			resetNonTypeCategories(names.size());
			resetPublishedBindings();
		}

		void setNamesKindsAndCategories(
			const TemplateParamNameVector& param_names,
			const TemplateParameterKindVector& param_kinds,
			const TemplateTypeCategoryVector& param_categories) {
			names = param_names;
			kinds = param_kinds;
			non_type_categories = param_categories;
			padNonTypeCategoriesToNameCount();
			resetPublishedBindings();
		}

		void setNamesKindsAndCategories(
			TemplateParamNameVector&& param_names,
			TemplateParameterKindVector&& param_kinds,
			TemplateTypeCategoryVector&& param_categories) {
			names = std::move(param_names);
			kinds = std::move(param_kinds);
			non_type_categories = std::move(param_categories);
			padNonTypeCategoriesToNameCount();
			resetPublishedBindings();
		}

		void pushName(StringHandle param_name) {
			if (!kinds.empty() && kinds.size() != names.size()) {
				throw InternalError("ActiveTemplateParameterState kind slots out of sync");
			}
			padNonTypeCategoriesToNameCount();
			names.push_back(param_name);
			non_type_categories.push_back(TypeCategory::Invalid);
			published_bindings.push_back({});
		}

		void pushParameter(
			StringHandle param_name,
			TemplateParameterKind param_kind,
			TypeCategory non_type_category) {
			if (kinds.empty() && !names.empty()) {
				kinds.reserve(names.size() + 1);
				for (size_t i = 0; i < names.size(); ++i) {
					kinds.push_back(TemplateParameterKind::Type);
				}
			}
			if (!kinds.empty() && kinds.size() != names.size()) {
				throw InternalError("ActiveTemplateParameterState kind slots out of sync");
			}
			padNonTypeCategoriesToNameCount();
			names.push_back(param_name);
			kinds.push_back(param_kind);
			non_type_categories.push_back(non_type_category);
			published_bindings.push_back({});
		}

		std::optional<TemplateParameterKind> kindOf(StringHandle param_name) const {
			// Nested template parameter lists may shadow an enclosing spelling; use
			// the nearest active declaration rather than the first published one.
			for (size_t i = names.size(); i-- > 0;) {
				if (names[i] != param_name) {
					continue;
				}
				if (i < kinds.size()) {
					return kinds[i];
				}
				break;
			}
			return std::nullopt;
		}

		std::optional<uint32_t> indexOf(StringHandle param_name) const {
			for (size_t i = names.size(); i-- > 0;) {
				if (names[i] == param_name) {
					return static_cast<uint32_t>(i);
				}
			}
			return std::nullopt;
		}

		std::optional<TypeCategory> nonTypeCategoryOf(StringHandle param_name) const {
			for (size_t i = names.size(); i-- > 0;) {
				if (names[i] != param_name) {
					continue;
				}
				if (i < kinds.size() &&
					kinds[i] == TemplateParameterKind::NonType &&
					i < non_type_categories.size() &&
					non_type_categories[i] != TypeCategory::Invalid) {
					return non_type_categories[i];
				}
				break;
			}
			return std::nullopt;
		}

		void bindUnpublishedParameters(TemplateDeclId template_decl) {
			if (!template_decl) {
				throw InternalError("bind template parameters: invalid TemplateDeclId");
			}
			if (published_bindings.size() != names.size()) {
				throw InternalError("bind template parameters: binding slots out of sync");
			}
			uint32_t parameter_index = 0;
			for (PublishedTemplateParameterBinding& binding : published_bindings) {
				if (binding.template_decl) {
					continue;
				}
				binding.template_decl = template_decl;
				binding.parameter_index = parameter_index++;
			}
		}

		std::optional<PublishedTemplateParameterBinding> publishedBindingOf(
			StringHandle param_name) const {
			if (published_bindings.size() != names.size()) {
				throw InternalError("find template parameter binding: binding slots out of sync");
			}
			for (size_t index = names.size(); index-- > 0;) {
				if (names[index] == param_name && published_bindings[index].template_decl) {
					return published_bindings[index];
				}
			}
			return std::nullopt;
		}
	};
	ActiveTemplateParameterState current_template_params_;
	// Published primary class-template identity while parsing that template's
	// body. Cleared with clearCurrentTemplateParameters().
	TemplateDeclId active_template_decl_id_{};
	// True only while reparsing a published function-template body. This keeps
	// its replay-only dependent member template-id path out of class and
	// out-of-line signature parsing.
	bool is_replaying_published_function_template_body_ = false;
	// Typed context for the active free-function-template replay. The argument
	// span is borrowed from the replay caller and remains valid for this body
	// window. Member-template replay uses a separate path and needs a class TypeId
	// before it can use this identity scheme.
	struct ActiveFunctionTemplateLocalClassOwner {
		TemplateDeclId template_decl_id{};
		NamespaceHandle namespace_handle{};
		Token function_token{};
		std::span<const TemplateTypeArg> template_args{};

		bool isValid() const { return function_token.handle().isValid(); }
	};
	ActiveFunctionTemplateLocalClassOwner active_function_template_local_class_owner_{};

	// Template parameter substitution for deferred template body parsing
	// Maps template parameter names to their substituted values (for non-type AND type parameters)
	struct TemplateParamSubstitution {
		StringHandle param_name;
		bool is_value_param = false;	 // true for non-type parameters
		int64_t value = 0;			   // For non-type parameters
		TypeCategory value_type = TypeCategory::Void; // Type of the value
		// For type parameters - the concrete type to substitute
		bool is_type_param = false;
		TemplateTypeArg substituted_type;  // The concrete type for type parameters
		// For template template parameters - maps param name to concrete template name
		bool is_template_template_param = false;
		StringHandle concrete_template_name;	 // e.g. "MyVec" when Container=MyVec
		// Published primary identity for the bound template-template argument.
		TemplateDeclId concrete_template_decl_id{};
		// Concrete enclosing specialization when the bound primary is template-owned.
		TypeId concrete_template_owner{};
		// For pointer/reference NTTPs - full identity carrying entity_name (nullopt for plain integrals)
		std::optional<FlashCpp::NonTypeValueIdentity> typed_value_identity;
		// Keep pack elements out of the inline substitution record: recursive
		// class-template parsing saves the enclosing substitution vector by value.
		bool is_pack = false;
		std::vector<TemplateTypeArg> pack_args;
	};
	TemplateVector<TemplateParamSubstitution, 4> template_param_substitutions_;
	// Grouped bindings for the current member-copy substitution when retained pack boundaries are available.
	const TemplateEnvironment* current_grouped_template_environment_ = nullptr;

	// Root-local lexical bindings for one template-body substitution.
	// Capacity 8 covers typical member bodies with up to eight simultaneously
	// active local declarations without heap spill; nested scopes resize back.
	struct SubstitutedLocalBinding {
		StringHandle name{};
		DeclarationNode* declaration = nullptr;
	};
	struct SubstitutedConstexprLocal {
		std::string_view name{};
		long long value = 0;
	};
	struct TemplateBodySubstitutionState {
		TemplateVector<SubstitutedLocalBinding, 8> local_bindings;
		TemplateVector<SubstitutedConstexprLocal, 8> constexpr_locals;
		TemplateEnvironment environment;
		TypeIndex owner_type_index{};
		StringHandle owner_type_name{};
		const StructDeclarationNode* owner_declaration = nullptr;
		bool has_implicit_this = false;
	};
	// Active only for the duration of a root substitution; nested independent
	// substitutions save/restore this pointer for reentrancy.
	TemplateBodySubstitutionState* active_template_body_substitution_ = nullptr;

	// Track nesting depth of template body parsing (for template parameter reference recognition).
	// A value > 0 means we are inside one or more template definitions.
	// Use FlashCpp::TemplateDepthGuard to increment/decrement; use ScopedState to temporarily
	// suppress (set to 0) during SFINAE and lazy instantiation.
	size_t parsing_template_depth_ = 0;
	// True only while token-replaying a materialized template member body whose
	// parsed AST contains a block-scope class declaration.
	bool replaying_template_member_local_classes_ = false;

	// Phase 1 two-phase name lookup enforcement (C++20 [temp.res]/9).
	// Set to the opening-brace line of the template body being re-parsed.
	// Zero means we are NOT currently in a Phase 1 re-parse check.
	size_t phase1_cutoff_line_ = 0;
	size_t phase1_cutoff_file_idx_ = SIZE_MAX;
	std::optional<Token> phase1_violation_token_;
	const TemplateDefinitionLookupContext* current_template_definition_lookup_context_ = nullptr;
	const void* preferred_definition_bound_template_declaration_ = nullptr;

	// Add parsing depth counter to detect infinite loops
	// This is incremented/decremented in critical parsing functions
	size_t parsing_depth_ = 0;
	bool parsing_alias_type_id_ = false;
	bool parsing_parameter_declaration_type_id_ = false;
	bool parsing_extern_declaration_ = false;
	// Suppress expression diagnostics while recovering from a failed function
	// parse as a possible variable declaration.
	bool parsing_failed_function_fallback_ = false;
	// C++20 [temp.res.general]: omitted `typename` is valid in decl-specifier-seq
	// and trailing-return-type contexts (P0634R3).
	bool parsing_implicit_typename_context_ = false;
	// [dcl.type.decltype]: an unparenthesized class member access names the
	// declared type of the member, not its value-category-adjusted type. Set
	// while the decltype builder asks for that expression type so the member
	// access branch skips the value-category reference.
	bool suppress_member_access_value_category_ = false;
	static constexpr size_t MAX_PARSING_DEPTH = 500;	 // Reasonable limit for nested parsing
	std::vector<std::string_view> template_param_names_;	 // Template parameter names in current scope

	// Track if we're instantiating a lazy member function (to prevent infinite recursion)
	bool instantiating_lazy_member_ = false;
	size_t switch_statement_depth_ = 0;

	enum class TemplateInstantiationMode {
		// Ordinary instantiation request: commit cache, symbol-table, and AST/lazy-member side effects.
		HardUse,
		// SFINAE-driven probe: substitution failures are soft and SFINAE-only
		// expression validation is enabled.
		SoftProbe,
		// Speculative overload viability check started by a hard-use request.
		// Substitution failures are soft so overload resolution can continue, but
		// SFINAE-only expression validation remains disabled.
		HardUseCandidateProbe,
		// Declaration-time shape probe: used when parsing default template arguments and computing
		// type/signature shapes that do not yet require a full, committed instantiation.
		//
		// CONTRACT:
		//   - Compute types and member signatures (layout, return types, overload sets) as normal.
		//   - Suppress ALL commit-time side effects: type-map commits, symbol-table entries,
		//     AST registration, and lazy-member side-effect callbacks.
		//   - Unlike SoftProbe, substitution failures are NOT soft-failures: an error in
		//     ShapeOnly mode is still an error.  The mode only controls the commit phase.
		//   - ShapeOnly is STICKY: selectTemplateInstantiationMode() propagates ShapeOnly
		//     downward into nested instantiations so an entire shape-probe subtree stays in
		//     ShapeOnly mode.  The only sites that observe and honour the mode flag are
		//     shouldCommitTemplateInstantiationArtifacts() and selectTemplateInstantiationMode().
		ShapeOnly
	};

	TemplateInstantiationMode template_instantiation_mode_ = TemplateInstantiationMode::HardUse;

	// Parser-level instantiation context: threaded through class-template, function-template,
	// and lazy-member instantiation to carry provenance and support instantiation backtraces.
	// This is distinct from the type-owned InstantiationContext in AstNodeTypes_DeclNodes.h,
	// which stores concrete argument bindings for codegen/constexpr use.
	struct ParserInstantiationContext {
		TemplateInstantiationMode mode = TemplateInstantiationMode::HardUse;
		StringHandle origin_name;             // Name of the template being instantiated
		const ParserInstantiationContext* parent = nullptr; // Enclosing instantiation (for backtraces)
	};

	// RAII guard that pushes a ParserInstantiationContext onto the parser's context stack,
	// sets template_instantiation_mode_, and restores both on destruction.
	// On the first destructor invocation during stack unwinding, captures the instantiation
	// backtrace into g_parser_instantiation_notes for use by catch sites.
	class ScopedParserInstantiationContext {
	public:
		ScopedParserInstantiationContext(Parser& p, TemplateInstantiationMode mode, StringHandle origin)
			: parser_(p),
			  prev_ctx_(p.current_instantiation_ctx_),
			  prev_mode_(p.template_instantiation_mode_),
			  pushed_engine_frame_(false) {
			ctx_ = {mode, origin, prev_ctx_};
			parser_.current_instantiation_ctx_ = &ctx_;
			parser_.template_instantiation_mode_ = mode;
			// Mirror the chain into the diagnostic engine so diagnostics
			// reported inside this scope capture their instantiation context
			// by value at report time. Mode-only guards carry no name and are
			// skipped, matching buildInstantiationNotes().
			if (origin.isValid()) {
				parser_.context_.diagnostics().pushTemplateContext(origin, SourceLocation{});
				pushed_engine_frame_ = true;
			}
		}
		~ScopedParserInstantiationContext() {
			// Capture backtrace on the first destructor invocation during unwinding.
			// std::uncaught_exceptions() > 0 means we're inside an active exception.
			// The empty-check ensures we capture only once (innermost guard first).
			if (std::uncaught_exceptions() > 0 && g_parser_instantiation_notes.empty()) {
				g_parser_instantiation_notes = buildInstantiationNotes(parser_.current_instantiation_ctx_);
			}
			if (pushed_engine_frame_) {
				parser_.context_.diagnostics().popTemplateContext();
			}
			parser_.current_instantiation_ctx_ = prev_ctx_;
			parser_.template_instantiation_mode_ = prev_mode_;
		}
		ScopedParserInstantiationContext(const ScopedParserInstantiationContext&) = delete;
		ScopedParserInstantiationContext& operator=(const ScopedParserInstantiationContext&) = delete;
	private:
		Parser& parser_;
		const ParserInstantiationContext* prev_ctx_;
		TemplateInstantiationMode prev_mode_;
		bool pushed_engine_frame_;
		ParserInstantiationContext ctx_;
	};

	// Defers the parser-local token checkpoint guard while a frontend
	// publication journal opens and closes. Enclosing token saves stay live in
	// saved_tokens_; only their guard counter is hidden so the journal can save
	// and validate its own cursor. Token saves opened inside the transaction
	// still increment and decrement the counter normally.
	class ScopedParserCheckpointDeferral {
	public:
		explicit ScopedParserCheckpointDeferral(Parser& parser)
			: parser_(parser), checkpoint_count_(parser.active_parser_local_checkpoint_count_) {
			parser_.active_parser_local_checkpoint_count_ = 0;
		}
		~ScopedParserCheckpointDeferral() {
			parser_.active_parser_local_checkpoint_count_ = checkpoint_count_;
		}
		ScopedParserCheckpointDeferral(const ScopedParserCheckpointDeferral&) = delete;
		ScopedParserCheckpointDeferral& operator=(const ScopedParserCheckpointDeferral&) = delete;
	private:
		Parser& parser_;
		size_t checkpoint_count_;
	};

	// Declared inside the deferred region so the guard stays hidden until the
	// publication journal has committed or rolled back. The reparse can leave
	// token saves belonging to its own speculative branches; those are not
	// publication checkpoints and must not block journal validation.
	class ScopedParserCheckpointSuppression {
	public:
		explicit ScopedParserCheckpointSuppression(Parser& parser) : parser_(parser) {
			suppress();
		}
		~ScopedParserCheckpointSuppression() { suppress(); }
		ScopedParserCheckpointSuppression(const ScopedParserCheckpointSuppression&) = delete;
		ScopedParserCheckpointSuppression& operator=(const ScopedParserCheckpointSuppression&) = delete;
		void suppress() { parser_.active_parser_local_checkpoint_count_ = 0; }
	private:
		Parser& parser_;
	};

	// C++20 [temp.local]: while instantiating a member template, the injected-
	// class-name of the enclosing specialization must denote that specialization
	// in default template arguments (`template<class Myself = Pair>`). Pushes
	// member-function context without registering members into the symbol table.
	class ScopedInjectedClassOwnerContext {
	public:
		ScopedInjectedClassOwnerContext(Parser& parser, std::string_view struct_name);
		~ScopedInjectedClassOwnerContext();
		ScopedInjectedClassOwnerContext(const ScopedInjectedClassOwnerContext&) = delete;
		ScopedInjectedClassOwnerContext& operator=(const ScopedInjectedClassOwnerContext&) = delete;
		TypeIndex ownerTypeIndex() const { return owner_type_index_; }
	private:
		Parser& parser_;
		TypeIndex owner_type_index_{};
		bool pushed_ = false;
	};

	// Format an "in instantiation of …" backtrace from the given context chain.
	// Only includes frames whose origin_name is valid (mode-only guards pass StringHandle{}).
	// Returns empty string if ctx is null or no valid origin is found.
	static std::string buildInstantiationNotes(const ParserInstantiationContext* ctx) {
		if (ctx == nullptr) return {};
		std::string notes;
		const ParserInstantiationContext* c = ctx;
		while (c != nullptr) {
			if (c->origin_name.isValid()) {
				notes += "\n  note: in instantiation of '";
				notes += StringTable::getStringView(c->origin_name);
				notes += "' requested here";
			}
			c = c->parent;
		}
		return notes;
	}

	// SFINAE type substitution map: maps template parameter name handles to concrete type indices.
	// Populated during SFINAE trailing return type re-parse so the expression parser can resolve
	// template parameter types (e.g., U → WithoutFoo) for member access validation.
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual> sfinae_type_map_;

	// Active parser-level instantiation context chain (null when not inside any instantiation).
	// Managed by ScopedParserInstantiationContext RAII guards.
	const ParserInstantiationContext* current_instantiation_ctx_ = nullptr;
	// Nonzero while class-template base dependencies are pre-materialized from
	// an explicit worklist, so child instantiations do not start another walk.
	size_t template_base_worklist_preflight_depth_ = 0;

	// Last parsed trailing requires clause from caller-specific requires handling
	// skip_function_trailing_specifiers() stops before 'requires' so callers can
	// parse it themselves with proper function parameter scope setup.
	std::optional<ASTNode> last_parsed_requires_clause_;

	// Track if current scope has parameter packs (enables fold expression parsing)
	bool has_parameter_packs_ = false;

	// Track parameter pack expansions during variadic template instantiation
	struct PackParamInfo {
		std::string_view original_name;	// e.g., "rest"
		size_t start_index;				// Index of first expanded param (e.g., rest_0)
		size_t pack_size;				  // Number of expanded elements
	};
	std::vector<PackParamInfo> pack_param_info_;

	// Per-template-parameter-pack sizes set by try_instantiate_template_explicit before
	// reparsing a function body.  Allows substituteTemplateParameters to resolve
	// sizeof...(P) to the correct count even when multiple variadic packs are present
	// (the naive template_args.size()-non_variadic_count formula overcounts in that case).
	// Saved/restored around each instantiation so nesting is safe.
	std::vector<std::pair<StringHandle, size_t>> template_param_pack_sizes_;

	// Track class template parameter pack sizes for sizeof...() in member function templates
	// When a class template like tuple<int, float, double> is instantiated, the pack _Elements
	// has size 3. Member function templates need access to this info when they reference sizeof...(_Elements).
	struct ClassTemplatePackInfo {
		std::string_view pack_name;	// e.g., "_Elements"
		size_t pack_size;			  // e.g., 3 for tuple<int, float, double>
	};
	std::vector<std::vector<ClassTemplatePackInfo>> class_template_pack_stack_;

	// Persistent map: instantiated class name → class template pack sizes
	// This allows member function templates to look up their enclosing class's pack sizes
	std::unordered_map<StringHandle, std::vector<ClassTemplatePackInfo>, TransparentStringHash, std::equal_to<>> class_template_pack_registry_;

	// Get pack size from class template pack context (stack-based, for within instantiation)
	std::optional<size_t> get_class_template_pack_size(std::string_view pack_name) const {
		// First check the stack (active instantiation)
		for (auto it = class_template_pack_stack_.rbegin(); it != class_template_pack_stack_.rend(); ++it) {
			for (const auto& info : *it) {
				if (info.pack_name == pack_name) {
					return info.pack_size;
				}
			}
		}
		// Then check the persistent registry via member function context
		for (auto it = member_function_context_stack_.rbegin(); it != member_function_context_stack_.rend(); ++it) {
			auto reg_it = class_template_pack_registry_.find(it->struct_name);
			if (reg_it != class_template_pack_registry_.end()) {
				for (const auto& info : reg_it->second) {
					if (info.pack_name == pack_name) {
						return info.pack_size;
					}
				}
			}
		}
		// Also check struct_parsing_context_stack_ (for bodies parsed during class instantiation)
		// Note: struct_parsing_context_stack_ entries pushed during template instantiation
		// use the instantiated name (e.g., "tuple$hash"), so the direct lookup here
		// matches the registry key exactly.
		// Two passes: first try exact pack_name match across all entries, then fall back
		// to anonymous pack matching. This prevents an unrelated intermediate class template
		// with an anonymous pack from short-circuiting before the correct entry is reached.
		for (auto it = struct_parsing_context_stack_.rbegin(); it != struct_parsing_context_stack_.rend(); ++it) {
			auto reg_it = class_template_pack_registry_.find(StringTable::getOrInternStringHandle(it->struct_name));
			if (reg_it != class_template_pack_registry_.end()) {
				for (const auto& info : reg_it->second) {
					if (info.pack_name == pack_name) {
						return info.pack_size;
					}
				}
			}
		}
		// Second pass: handle anonymous pack names from forward declarations.
		// Only fall back if exactly one anonymous variadic pack exists in the entry.
		for (auto it = struct_parsing_context_stack_.rbegin(); it != struct_parsing_context_stack_.rend(); ++it) {
			auto reg_it = class_template_pack_registry_.find(StringTable::getOrInternStringHandle(it->struct_name));
			if (reg_it != class_template_pack_registry_.end()) {
				if (reg_it->second.size() == 1 && reg_it->second[0].pack_name.starts_with("__anon_type_")) {
					return reg_it->second[0].pack_size;
				}
			}
		}
		return std::nullopt;
	}

	// RAII guard to push/pop class template pack info
	struct ClassTemplatePackGuard {
		std::vector<std::vector<ClassTemplatePackInfo>>& stack_;
		size_t previous_size_ = 0;
		bool active_ = false;
		ClassTemplatePackGuard(std::vector<std::vector<ClassTemplatePackInfo>>& stack) : stack_(stack), previous_size_(stack.size()) {}
		void push(std::vector<ClassTemplatePackInfo> info) {
			stack_.push_back(std::move(info));
			active_ = true;
		}
		~ClassTemplatePackGuard() {
			if (active_ && stack_.size() > previous_size_)
				stack_.pop_back();
		}
	};

	using LambdaCaptureBindings = std::unordered_map<StringHandle, LambdaCaptureNode::CaptureKind>;

	struct LambdaCaptureStackGuard {
		std::vector<LambdaCaptureBindings>& stack_;
		size_t previous_size_ = 0;
		explicit LambdaCaptureStackGuard(std::vector<LambdaCaptureBindings>& stack) : stack_(stack), previous_size_(stack.size()) {}
		void push(LambdaCaptureBindings captures) {
			stack_.push_back(std::move(captures));
		}
		~LambdaCaptureStackGuard() {
			if (stack_.size() > previous_size_)
				stack_.pop_back();
		}
	};

	// Track last failed template argument parse handle to prevent infinite loops
	SaveHandle last_failed_template_arg_parse_handle_ = SIZE_MAX;
	SourceLocation last_rejected_template_owned_location_{};

	struct PublishedTemplateLookupOverride {
		StringHandle name;
		TemplateDeclId primary;
	};
	std::optional<PublishedTemplateLookupOverride> published_template_lookup_override_;

	std::span<const TemplateParameterNode> current_explicit_template_arg_target_params_{};

	class ScopedExplicitTemplateArgumentTargetParams {
	public:
		ScopedExplicitTemplateArgumentTargetParams(
			Parser& parser,
			std::span<const TemplateParameterNode> target_params)
			: parser_(parser),
			  previous_target_params_(parser.current_explicit_template_arg_target_params_) {
			parser_.current_explicit_template_arg_target_params_ = target_params;
		}

		~ScopedExplicitTemplateArgumentTargetParams() {
			parser_.current_explicit_template_arg_target_params_ = previous_target_params_;
		}

		ScopedExplicitTemplateArgumentTargetParams(const ScopedExplicitTemplateArgumentTargetParams&) = delete;
		ScopedExplicitTemplateArgumentTargetParams& operator=(const ScopedExplicitTemplateArgumentTargetParams&) = delete;

	private:
		Parser& parser_;
		std::span<const TemplateParameterNode> previous_target_params_;
	};

	// Track functions currently undergoing auto return type deduction to prevent infinite recursion
	std::unordered_set<const FunctionDeclarationNode*> functions_being_deduced_;

	// Deferred lambda return type deduction: store lambdas that need return type deduction
	// after the enclosing scope completes to avoid circular dependencies
	struct DeferredLambdaDeduction {
		LambdaExpressionNode* lambda_node;
		ASTNode* return_type_node;  // Pointer to the return type node to update
		Token lambda_token;
	};
	std::vector<DeferredLambdaDeduction> deferred_lambda_deductions_;

	// Stack tracking explicit lambda capture kinds while parsing lambda bodies.
	// Each entry maps a captured variable's StringHandle to its CaptureKind.
	// Pushed before parse_block() and popped after.
	std::vector<LambdaCaptureBindings> lambda_capture_stack_;

	// Track ASTNode addresses currently being processed in get_expression_type to prevent infinite recursion
	mutable std::unordered_set<const void*> expression_type_resolution_stack_;

	// Track template aliases currently being resolved to prevent infinite recursion
	std::unordered_set<std::string_view> resolving_aliases_;

	// Bounds recursive alias materialization so a cyclic alias graph reports an
	// implementation limit instead of overflowing the native stack.
	size_t alias_materialization_depth_ = 0;

	// Pending variable declarations from struct definitions (e.g., struct Point { ... } p, q;)
	std::vector<ASTNode> pending_struct_variables_;

	// Pending hidden friend function definitions from inline friend bodies inside class/struct.
	// These need to be added to the enclosing namespace's declaration list (or the top-level
	// AST) so the IR converter generates code for them, since they are not regular members.
	std::vector<ASTNode> pending_hidden_friend_defs_;

	template <typename T>
	std::pair<ASTNode, T&> create_node_ref(T&& node) {
		return emplace_node_ref<T>(node);
	}

	template <typename T, typename... Args>
	std::pair<ASTNode, T&> emplace_node_ref(Args&&... args) {
		ASTNode ast_node = ASTNode::emplace_node<T>(std::forward<Args>(args)...);
		return {ast_node, ast_node.as<T>()};
	}

	template <typename T, typename... Args>
	ASTNode emplace_node(Args&&... args) {
		return ASTNode::emplace_node<T>(std::forward<Args>(args)...);
	}

	class ScopedTokenPosition {
	public:
		explicit ScopedTokenPosition(class Parser& parser,
									 const std::source_location location = std::source_location::current());

		~ScopedTokenPosition();

		ParseResult success(ASTNode node = ASTNode{});

		ParseResult error(std::string_view error_message);

				// Propagate result from a sub-parser that has its own ScopedTokenPosition
				// Sub-parsers handle their own position restoration, so we just discard ours
		ParseResult propagate(ParseResult&& result);

	private:
		class Parser& parser_;
		SaveHandle saved_handle_;
		bool discarded_ = false;
		std::source_location location_;
	};

	// Report a structured Error diagnostic at the token's own source location and
	// return the matching ParseResult error, so one call both records and
	// propagates a failure. Thin wrappers over the ParseResult factory above;
	// use errorf for '{}' placeholder substitution. For another severity or a
	// different location call the engine directly.
	ParseResult error(DiagnosticId id, const Token& token, std::string_view message) const;

	// Adapt one errorf argument to a diagnostic placeholder, keeping integral
	// signedness and interned StringHandle identity. Payloads without a natural
	// mapping (constant bytes, structural values) should be passed to the engine
	// as a DiagnosticArgument directly.
	template <typename T>
	static DiagnosticArgument makeDiagnosticArgument(const T& value) {
		using Decayed = std::decay_t<T>;
		if constexpr (std::is_same_v<Decayed, StringHandle>) {
			return DiagnosticArgument::internedText(value);
		} else if constexpr (std::is_convertible_v<Decayed, std::string_view>) {
			return DiagnosticArgument::text(static_cast<std::string_view>(value));
		} else if constexpr (std::is_integral_v<Decayed> && std::is_signed_v<Decayed>) {
			return DiagnosticArgument::signedInteger(static_cast<int64_t>(value));
		} else if constexpr (std::is_integral_v<Decayed> && std::is_unsigned_v<Decayed>) {
			return DiagnosticArgument::unsignedInteger(static_cast<uint64_t>(value));
		} else {
			static_assert(!std::is_same_v<Decayed, Decayed>,
				"unsupported diagnostic formatting argument");
		}
	}

	// error() with '{}' placeholder substitution. Adapts each argument, then
	// delegates to the ParseResult factory so the message is recorded and
	// rendered in one place.
	template <typename... Args>
	ParseResult errorf(DiagnosticId id, const Token& token, std::string_view format,
		Args&&... args) const {
		const std::array<DiagnosticArgument, sizeof...(Args)> arguments{
			makeDiagnosticArgument(args)...};
		return ParseResult::error(context_.diagnostics(), lexer_, id, token, format,
			std::span<const DiagnosticArgument>(arguments));
	}

	class ScopedLexerPositionRestore {
	public:
		ScopedLexerPositionRestore(class Parser& parser, SaveHandle saved_handle)
			: parser_(parser), saved_handle_(saved_handle) {}

		~ScopedLexerPositionRestore() {
			if (active_) {
				restoreNow();
			}
		}

		void restoreNow() {
			if (!active_) {
				return;
			}
			active_ = false;
			parser_.restore_lexer_position_only(saved_handle_);
			parser_.discard_saved_token(saved_handle_);
		}

	private:
		class Parser& parser_;
		SaveHandle saved_handle_;
		bool active_ = true;
	};

	// RAII guard that saves `current_template_definition_lookup_context_`, installs a caller-supplied
	// replacement, then restores the original value on scope exit.
	//
	// When new_ctx is nullptr the field is explicitly set to nullptr (clearing any active context).
	// When a caller wants "keep old if no valid new context", compute:
	//   ctx.is_valid() ? &ctx : current_template_definition_lookup_context_
	// and pass it as new_ctx — the old value is captured before the constructor runs.
	class ScopedDefinitionLookupContext {
	public:
		ScopedDefinitionLookupContext(
			const TemplateDefinitionLookupContext*& field,
			const TemplateDefinitionLookupContext* new_ctx)
			: field_(field), previous_(field) {
			field_ = new_ctx;
		}

		~ScopedDefinitionLookupContext() {
			field_ = previous_;
		}

	private:
		const TemplateDefinitionLookupContext*& field_;
		const TemplateDefinitionLookupContext* previous_;
	};

	struct FrontendPublicationCheckpoint {
		SaveHandle token_handle = SIZE_MAX;
		uint64_t required_default_replay_segment = 0;
		size_t member_function_context_count = 0;
		size_t struct_parsing_context_count = 0;
		const FunctionDeclarationNode* current_function = nullptr;
		const StructDeclarationNode* member_function_context_top_struct_node = nullptr;
		const StructDeclarationNode* struct_parsing_context_top_struct_node = nullptr;
		std::string_view struct_parsing_context_top_name{};
		TypeIndex member_function_context_top_type_index{};
		StringHandle member_function_context_top_name{};
		NamespaceHandle struct_parsing_context_top_namespace{};
		Linkage linkage = Linkage::None;
		bool direct_linkage_specification_declaration = false;
		size_t class_template_pack_stack_count = 0;
		std::vector<ClassTemplatePackInfo> class_template_pack_stack_top;
		size_t lambda_capture_stack_count = 0;
		std::optional<LambdaCaptureBindings> lambda_capture_stack_top;
		std::optional<TemplateArgumentVector> pending_explicit_template_args;
		CallingConvention calling_convention = CallingConvention::Default;
		// Roots consumed by the pending-root drain while this publication journal
		// is open. Restored before AST truncation on rollback; on commit they are
		// handed to the parent checkpoint so an outer rollback can still restore
		// roots consumed by a provisionally committed nested probe. A measured
		// 400-file speculative/template corpus produced zero non-empty drains, so
		// the vector stays empty on the common path; inline storage would inflate
		// every checkpoint with no allocation saved.
		std::vector<ASTNode> drained_pending_roots;
		// Front insertions requested during the transaction. They are journaled
		// here and only spliced into ast_nodes_ when the outermost checkpoint
		// commits, so rollback keeps the pre-checkpoint prefix stable. On a
		// provisional nested commit they transfer to the parent checkpoint.
		std::vector<ASTNode> deferred_front_roots;
	};

	struct SavedToken {
		Token current_token_;
		Token injected_token_;  // Phase 5: Save injected token state for >> splitting
		size_t ast_nodes_size_ = 0;
		size_t pending_semantic_roots_size_ = 0;
		size_t ast_discarded_nodes_size_ = 0;
		// SIZE_MAX means no publication transaction was open at save time.
		size_t deferred_front_root_count = SIZE_MAX;
		size_t deferred_front_root_checkpoint_handle = SIZE_MAX;
		TokenPosition lexer_position_;  // Store the lexer position with each save
#if WITH_PARSER_RUNTIME_STATS
		size_t tokens_advanced_at_save_ = 0;  // Snapshot of tokens_advanced for delta tracking
#endif
	};

	// SaveHandle values are monotonically increasing dense indices during one
	// parse, so vector-indexed storage avoids hash lookup/allocation overhead in
	// speculative parser save/restore hot paths.
	std::vector<std::optional<SavedToken>> saved_tokens_;
	struct OutOfLineMemberTemplateBodyParameters {
		std::vector<StringHandle> enclosing_parameter_names;
		std::vector<TemplateParameterNode> function_parameters;
	};
	// A saved body position follows the definition through every instantiated stub.
	std::unordered_map<SaveHandle, OutOfLineMemberTemplateBodyParameters> out_of_line_member_template_body_parameters_;
	std::vector<FrontendPublicationCheckpoint> frontend_publication_checkpoints_;
	size_t active_parser_local_checkpoint_count_ = 0;
	size_t next_save_handle_ = 0;  // Auto-incrementing handle generator

	Token consume_token();

	Token peek_token();
	Token peek_token(size_t lookahead);	// Peek ahead N tokens (0 = current, 1 = next, etc.)

	// ---- New TokenKind-based API (Phase 0) ----
	// Returns the TokenKind of the current token. Returns TokenKind::eof() at end.
	TokenKind peek() const;
	// Returns the TokenKind of the token at +lookahead positions.
	TokenKind peek(size_t lookahead);
	// Returns the full Token of the current token (always valid, returns EOF token at end).
	const Token& peek_info() const;
	// Like peek(lookahead) but returns full info.
	Token peek_info(size_t lookahead);
	// Consumes the current token and returns it.
	Token advance();
	// Consumes the current token only if it matches `kind`. Returns true if consumed.
	bool consume(TokenKind kind);
	// True when the current token can end a template-argument list or a pack
	// expansion within one (`>`, `>>`, `,`, `...`).
	bool isAtTemplateArgumentTerminator() const;
	// Consumes the current token if it matches; otherwise emits a diagnostic.
	Token expect(TokenKind kind);

	// >> token splitting for nested templates (e.g., Foo<Bar<int>>)
	// When we encounter >> and need just >, this splits it by consuming first > and injecting second >
	void split_right_shift_token();	// Split >> into > and > (for nested templates)

	// Parsing functions for different constructs
	ParseResult parse_top_level_node();
	ParseResult parse_pragma_pack_inner();   // NEW: Parse the contents of pragma pack()
	ParseResult parse_type_and_name(CVQualifier leading_cv_qualifier);
	ParseResult parse_structured_binding(CVQualifier cv_qualifiers, ReferenceQualifier ref_qualifier);  // NEW: Parse structured bindings: auto [a, b] = expr; auto& [x, y] = pair;
	ParseResult parse_declarator(TypeSpecifierNode& base_type, Linkage linkage = Linkage::None);	 // NEW: Parse declarators (function pointers, arrays, etc.)
	ParseResult parse_declarator(
		TypeSpecifierNode& base_type,
		Linkage linkage,
		std::vector<ASTNode>* array_bound_expressions);
	ParseResult parse_direct_declarator(TypeSpecifierNode& base_type, Token& out_identifier, Linkage linkage);  // NEW: Helper for direct declarators
	ParseResult parse_postfix_declarator(
		TypeSpecifierNode& base_type,
		const Token& identifier,
		Linkage linkage,
		CallingConvention calling_convention); // Helper for postfix declarators
	// Parse the parameter-type-list inside a function pointer declarator.
	// Used for both standalone function pointer declarators and function declarations
	// whose return type is itself a function pointer.
	ParseResult parse_function_pointer_parameter_types(std::vector<FunctionType>& out_param_types, bool& out_is_variadic);
	ParseResult parse_nested_function_pointer_type(TypeSpecifierNode& type_spec);
	bool startsBareFunctionParameterType(const TypeSpecifierNode& return_type);
	ParseResult parseAdjustedFunctionParameterType(TypeSpecifierNode& type_spec, CallingConvention calling_convention);
	ParseResult finishAdjustedFunctionParameterType(FunctionType& type, std::vector<FunctionType>& parameters, bool is_variadic,
		CallingConvention calling_convention);
	bool parse_type_alias_function_type(TypeSpecifierNode& type_spec, std::string_view log_context);
	void bindLocalTypeAlias(
		const Token& alias_token,
		const TypeCreationResult& alias_type,
		const TypeSpecifierNode& resolved_type_spec);
	ParseResult parse_member_function_declarator_result(ParseResult& member_result, FunctionDeclarationNode*& out_func_decl, DeclarationNode*& out_decl);
	ParseResult validateOperatorSignature(const FunctionDeclarationNode& func_decl, bool is_member) const;
	ParseResult validateMemberOperatorSignature(const FunctionDeclarationNode& func_decl) const;
	// A function that may carry a valid '= default': a special member function
	// (constructor, destructor, copy/move assignment) or a comparison operator
	// ([dcl.fct.def.default]). `class_simple_name` is the unqualified class name.
	bool isDefaultableMemberFunction(const FunctionDeclarationNode& func_decl,
		std::string_view class_simple_name) const;
	ParseResult parse_namespace();
	ParseResult parse_using_directive_or_declaration();	// Parse using directive/declaration/alias
	ParseResult parse_type_specifier();
	bool canLeaveClassTemplateTypeIncomplete();
	bool isDeclarationOnlyClassTemplateUse();
	void diagnoseAmbiguousCallablePartialIfCompleteTypeRequired(const ResolvedAliasTypeInfo& alias);
	ParseResult parse_decltype_specifier();	// NEW: Parse decltype(expr) type specifier

	// Helper function to parse members of anonymous struct/union (handles recursive nesting)
	// Returns the StructMember info for each member parsed
	// out_members: vector to add parsed members to
	// parent_name_prefix: prefix for generating unique anonymous type names
	ParseResult parse_anonymous_struct_union_members(StructTypeInfo* out_struct_info, std::string_view parent_name_prefix);

	// Helper function to try parsing a function pointer member in struct/union context
	// Pattern: type (*name)(params);
	// Returns std::optional<StructMember> - empty if not a function pointer pattern
	// Advances token position if successful, restores on failure
	std::optional<StructMember> try_parse_function_pointer_member(TypeSpecifierNode return_type_spec);

	// Helper function to get Type and size for built-in type keywords
	std::optional<std::pair<TypeCategory, unsigned char>> get_builtin_type_info(std::string_view type_name);

	struct AliasTemplateMaterializationResult;
	// Helper function to parse functional-style cast: Type(expression)
	// Returns ParseResult with StaticCastNode on success
	ParseResult parse_functional_cast(std::string_view type_name, const Token& type_token);
	bool templateArgMatchesCurrentInstantiationSlot(
		const TemplateTypeArg& parsed_arg,
		StringHandle current_param_name,
		const TypeInfo::TemplateArgInfo* concrete_arg) const;
	bool templateArgumentsMatchCurrentInstantiation(
		std::span<const TemplateTypeArg> parsed_args,
		const TypeInfo* current_type_info) const;
	// May materialize the concrete current-instantiation owner name from active template bindings,
	// so this helper is intentionally non-const.
	std::optional<AliasTemplateMaterializationResult> tryResolveCurrentInstantiationTemplateOwner(
		std::string_view primary_template_name,
		std::span<const TemplateTypeArg> template_args);

	// Helper function to parse cv-qualifiers (const/volatile) from token stream
	// Returns combined CVQualifier flags (None, Const, Volatile, or ConstVolatile)
	CVQualifier parse_cv_qualifiers();

	// Helper function to parse reference qualifiers (& or &&) from token stream
	// Returns ReferenceQualifier: None, LValueReference, or RValueReference
	ReferenceQualifier parse_reference_qualifier();

	// Unified declaration parsing
	// This is the single entry point for parsing all declarations (variables and functions)
	// Context determines what forms are legal and how they're interpreted
	ParseResult parse_declaration(FlashCpp::DeclarationContext context = FlashCpp::DeclarationContext::Auto);

	// Legacy functions - now implemented as wrappers around parse_declaration()
	ParseResult parse_declaration_or_function_definition();
	ParseResult parse_out_of_line_constructor_or_destructor(std::string_view class_name, bool is_destructor, const FlashCpp::DeclarationSpecifiers& specs);	// NEW: Parse out-of-line constructor/destructor
	ParseResult parse_function_declaration(DeclarationNode& declaration_node, CallingConvention calling_convention = CallingConvention::Default, bool is_member = false);
	ParseResult parse_function_declaration_with_storage_specs(DeclarationNode& declaration_node, CallingConvention calling_convention, bool is_member, const FlashCpp::StorageSpecifiers& storage_specs);
	ParseResult parse_parameter_list(FlashCpp::ParsedParameterList& out_params, CallingConvention calling_convention = CallingConvention::Default);	// Phase 1: Unified parameter list parsing
	FlashCpp::ParsedFunctionArguments parse_function_arguments(const FlashCpp::FunctionArgumentContext& ctx = {});  // Unified function call argument parsing
	std::vector<TypeSpecifierNode> apply_lvalue_reference_deduction(const ChunkedVector<ASTNode>& args, std::span<const TypeSpecifierNode> arg_types);  // For template deduction: marks lvalue args with lvalue_reference for T&& forwarding
	ReferenceQualifier expressionValueCategoryQualifier(const ASTNode& expr);
	struct CppAttributeInfo {
		bool has_no_unique_address = false;
		bool has_noreturn = false;
	};
	bool parseExplicitSpecifier(ExprId& retained_condition);
	FlashCpp::MemberLeadingSpecifiers parse_member_leading_specifiers(ExprId* retained_explicit_condition);
	CppAttributeInfo consume_cpp_attribute_blocks();	 // Consume consecutive [[...]] blocks and return detected flags
	ParseResult parse_function_trailing_specifiers(FlashCpp::MemberQualifiers& out_quals, FlashCpp::FunctionSpecifiers& out_specs);	// Phase 2: Unified trailing specifiers
	ParseResult parse_function_trailing_specifiers(FlashCpp::MemberQualifiers& out_quals, FlashCpp::FunctionSpecifiers& out_specs, std::span<const ASTNode> params);
	ParseResult parse_function_type_qualifiers(FlashCpp::MemberQualifiers& out_quals, FlashCpp::FunctionSpecifiers& out_specs);
	ParseResult parse_function_type_qualifiers(FlashCpp::MemberQualifiers& out_quals, FlashCpp::FunctionSpecifiers& out_specs, std::span<const ASTNode> params);
	void apply_parsed_function_type_qualifiers(FunctionSignature& signature, const FlashCpp::MemberQualifiers& qualifiers, const FlashCpp::FunctionSpecifiers& specifiers);
	// Effective value and optional retained operand of a parsed noexcept
	// specifier after applying the [except.spec]/7 constant-expression rule.
	struct ParsedNoexceptResolution {
		bool is_noexcept = false;
		std::optional<ExpressionHandle> expression;
	};
	// Fold a parsed noexcept operand, retaining a dependent operand for later
	// substitution. A dependent operand is treated as potentially throwing until
	// instantiation re-evaluates it. A non-constant operand outside a dependent
	// template context throws the located NoexceptSpecifierNotConstant diagnostic.
	ParsedNoexceptResolution resolveParsedNoexcept(const FlashCpp::FunctionSpecifiers& specifiers);
	// Apply a parsed noexcept specifier to any function-like node exposing
	// set_noexcept/set_noexcept_expression/clear_noexcept_expression. `specifiers`
	// must come from parse_function_trailing_specifiers or
	// parse_function_type_qualifiers.
	template <typename Node>
	void applyParsedNoexcept(Node& node, const FlashCpp::FunctionSpecifiers& specifiers) {
		if (!specifiers.is_noexcept) {
			return;
		}
		const ParsedNoexceptResolution resolved = resolveParsedNoexcept(specifiers);
		node.set_noexcept(resolved.is_noexcept);
		if (resolved.expression.has_value()) {
			node.set_noexcept_expression(*resolved.expression);
		} else {
			node.clear_noexcept_expression();
		}
	}
	// Apply a parsed noexcept specifier to a destructor. An explicit specifier
	// makes the destructor's own answer authoritative and marks
	// has_noexcept_specifier; an absent specifier leaves the implicit noexcept(true)
	// default for isStructNothrowDestructible to refine from the subobjects.
	void applyParsedDestructorNoexcept(DestructorDeclarationNode& destructor, const FlashCpp::FunctionSpecifiers& specifiers);
	FunctionType makeFunctionType(const TypeSpecifierNode& type_spec) const;
	ParseResult parse_function_header(const FlashCpp::FunctionParsingContext& ctx, FlashCpp::ParsedFunctionHeader& out_header);	// Phase 4: Unified function header parsing
	ParseResult create_function_from_header(const FlashCpp::ParsedFunctionHeader& header, const FlashCpp::FunctionParsingContext& ctx);	// Phase 4: Create FunctionDeclarationNode from header
	void setup_member_function_context(StructDeclarationNode* struct_node, StringHandle struct_name, TypeIndex struct_type_index, bool inject_this);  // Phase 5: Helper for member function scope setup
	CVQualifier currentMemberFunctionThisCv() const;  // cv of the implied object parameter from current_function_
	void register_member_functions_in_scope(StructDeclarationNode* struct_node, TypeIndex struct_type_index);  // Phase 5: Register member functions in symbol table
	void register_parameters_in_scope(std::span<const ASTNode> params);  // Phase 5: Register function parameters in symbol table
	StructMemberFunction* find_member_function_by_signature(StructTypeInfo& struct_info, StringHandle name, const FlashCpp::MemberQualifiers& quals, size_t param_count);  // Priority 4: Lookup regular member function by name, cv-qualifiers, and parameter count
	StructMemberFunction* find_ctor_dtor_for_definition(StructTypeInfo& struct_info, bool is_destructor, const FlashCpp::ParsedParameterList& params);  // Priority 4: Lookup constructor/destructor matching the given parameter list
	ParseResult parse_delayed_function_body(DelayedFunctionBody& delayed, std::optional<ASTNode>& out_body);	 // Phase 5: Unified delayed body parsing
	ParseResult flushDelayedFunctionBodies();	 // Parse queued class member bodies, clear the queue and restore the token position
	FlashCpp::SignatureValidationResult validate_signature_match(const FunctionDeclarationNode& declaration, const FunctionDeclarationNode& definition);	 // Phase 7: Unified signature validation
	void copy_function_properties(FunctionDeclarationNode& dest, const FunctionDeclarationNode& src);  // Copy semantic properties needed before signature finalization/mangling
	// Copy properties and re-evaluate a retained dependent noexcept operand under
	// a class-template specialization's arguments.
	void copy_function_properties(FunctionDeclarationNode& dest, const FunctionDeclarationNode& src,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	ASTNode create_defaulted_member_function_body(const FunctionDeclarationNode& func_node);	 // Synthesize parser-owned bodies for defaulted member functions
	void finalize_function_signature_after_definition(FunctionDeclarationNode& func_node);  // Materialize return type and other body-dependent signature data
	void finalize_function_after_definition(FunctionDeclarationNode& func_node, bool force_recompute_mangled_name = false);	// Finalize signature, then mangle
	void compute_and_set_mangled_name(FunctionDeclarationNode& func_node, bool force_recompute = false);	 // Phase 6 (mangling): Generate and set mangled name
	ParseResult parse_struct_declaration();	// Add struct declaration parser (entry point)
	ParseResult parseNestedClassDeclaration(StructDeclarationNode& enclosing, StructTypeInfo& enclosing_info, StringHandle owner, AccessSpecifier access);
	ParseResult parse_anonymous_union_member_body(StructDeclarationNode& struct_ref, bool is_union_keyword, AccessSpecifier current_access);
	ParseResult parse_struct_declaration_with_specs(bool pre_is_constexpr, bool pre_is_inline);	// With pre-parsed specifiers
	ParseResult validate_bitfield_declaration(const TypeSpecifierNode& type_spec, std::string_view member_name,
		std::optional<size_t> bitfield_width, const Token& token);
	ParseResult parse_member_type_alias(std::string_view keyword, StructDeclarationNode* struct_ref, AccessSpecifier current_access);  // Helper: Parse typedef/using in struct/template
	bool tryParsePointerToArrayTypedefDeclarator(
		TypeSpecifierNode& type_spec,
		Token& alias_token);
	// Publish a class-scope typedef under its simple name and struct-relative /
	// namespace-qualified spellings so Nested::Alias resolves to the TypeInfo that
	// carries mop/MFP owner TypeId authority.
	void publishMemberTypedefAlias(
		StructDeclarationNode& struct_ref,
		StringHandle alias_name,
		ASTNode type_node,
		const TypeSpecifierNode& type_spec,
		AccessSpecifier current_access);
	ParseResult parse_enum_declaration();	  // Add enum declaration parser
	ParseResult parse_typedef_declaration(); // Add typedef declaration parser
	ParseResult parse_static_assert();	   // NEW: Parse static_assert declarations
	ParseResult parse_friend_declaration();	// NEW: Parse friend declarations
	ParseResult parse_template_friend_declaration(StructDeclarationNode& struct_node);  // NEW: Parse template friend declarations
	// Shared component-wise parse and identity-first resolution for a friend
	// class / class-template name. The caller has consumed 'friend' and any
	// 'class' / 'struct'; owner template arguments are a type-system lookup key
	// only, the member primary spelling drops them, and the resolved declaration,
	// primary template spelling, and member specialization arguments are returned
	// for the friend node. Reports MalformedFriendClassDeclaration /
	// FriendClassNotDeclared for a rejected name.
	struct FriendClassSpec {
		StringHandle selected_name;
		StringHandle selected_template_name;
		const StructDeclarationNode* selected_declaration = nullptr;
		TypeIndex selected_type_index{};
		bool has_dependent_owner_arguments = false;
		bool has_owner_template_arguments = false;
		TemplateArgumentVector template_arguments;
	};
	ParseResult parseFriendClassSpec(FriendClassSpec& out);
	// C++20 [temp.friend]/1 / [temp.inst]: materialize hidden friend function
	// definitions for a class-template specialization from the pattern friends.
	void materializeHiddenFriendsForClassTemplateInstantiation(
		const StructDeclarationNode& pattern_struct,
		StructDeclarationNode& instantiated_struct,
		StructTypeInfo* struct_info,
		StringHandle instantiated_name,
		TypeIndex instantiated_type_index,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	enum class ExternTemplateDeclarationKind {
		Normal,
		Extern
	};
	ParseResult parse_template_declaration();  // NEW: Parse template declarations
	ParseResult parse_extern_template_declaration();
	ParseResult parse_template_declaration_impl(ExternTemplateDeclarationKind declaration_kind);
	ParseResult parse_explicit_function_or_member_instantiation(bool is_extern);
	bool instantiateNamedMemberExplicitInstantiation(
		std::string_view owner_name,
		std::string_view member_name,
		std::span<const TemplateTypeArg> owner_template_args,
		std::span<const TypeSpecifierNode> param_types);
	ParseResult parse_concept_declaration();	 // NEW: Parse C++20 concept declarations
	ParseResult parse_requires_expression();	 // NEW: Parse C++20 requires expressions
	ParseResult parse_member_function_template(StructDeclarationNode& struct_node, AccessSpecifier access);	// NEW: Parse member function templates
	ParseResult parse_member_template_alias(StructDeclarationNode& struct_node, AccessSpecifier access);	 // NEW: Parse member template aliases
	ParseResult parse_member_struct_template(StructDeclarationNode& struct_node, AccessSpecifier access);  // NEW: Parse member struct/class templates
	ParseResult parse_member_variable_template(StructDeclarationNode& struct_node, AccessSpecifier access);	// NEW: Parse member variable templates
	TemplateDefinitionLookupContext buildDefinitionLookupContextFromToken(
		const Token& definition_token,
		StringHandle current_instantiation_name) const;
	TemplateDefinitionLookupContext buildVariableTemplateInitializerDefinitionLookupContext(
		const Token& variable_name_token,
		StringHandle current_instantiation_name) const;
	std::pair<TemplateDefinitionLookupContext, TemplateReplayParameterState> buildDeferredBaseReplayMetadata(
		const Token& definition_token,
		StringHandle current_instantiation_name) const;
	TemplateDefinitionLookupContext ensureReplayDefinitionLookupContext(
		TemplateDefinitionLookupContext definition_lookup_context,
		const Token& fallback_definition_token,
		NamespaceHandle fallback_definition_namespace,
		StringHandle fallback_current_instantiation_name) const;
	ParseResult parse_member_template_or_function(StructDeclarationNode& struct_node, AccessSpecifier access);  // Helper: Detect and parse member template alias or function
	StringHandle getStructQualifiedNameForRegistration(const StructDeclarationNode& struct_node) const;

	ParseResult parse_bitfield_width(std::optional<size_t>& out_width, std::optional<ASTNode>* out_expr = nullptr);	// Helper: Parse ': <const-expr>' for bitfields
	// Shared helper for template function declaration parsing
	// Parses: type_and_name + function_declaration + body handling (semicolon or skip braces)
	// Returns the TemplateFunctionDeclarationNode in out_template_node
	ParseResult parse_template_function_declaration_body(
		TemplateParameterVector& template_params,
		std::optional<ASTNode> requires_clause,
		ASTNode& out_template_node);
	struct TemplateParameterMetadata {
		TemplateParamNameVector names;
		TemplateParameterKindVector kinds;
		TemplateTypeCategoryVector non_type_categories;
		bool has_packs = false;
	};
	ParseResult parse_template_parameter_list(TemplateParameterVector& out_params);	 // NEW: Parse template parameter list
	ParseResult parse_template_parameter();	// NEW: Parse a single template parameter
	TypeInfo& ensureTemplateParameterTypeRegistration(TemplateParameterNode& tparam);
	TemplateParameterMetadata registerTemplateParametersInScope(
		TemplateParameterVector& template_params,
		FlashCpp::TemplateParameterScope& template_scope);
	bool parseDeferredAliasTargetTemplateId(
		StringHandle& out_target_template_name,
		TemplateAstNodeVector& out_target_template_arg_nodes,
		TemplateVector<DeferredAliasMemberTemplateSegment, 4>& out_target_member_template_segments,
		bool consume_dependent_member_suffix);
	// Simple struct to hold constant expression evaluation results
	// Public members are intentional for this lightweight data structure
	struct ConstantValue {
		int64_t value;
		TypeCategory type;
		TypeIndex type_index{};
		FlashCpp::NonTypeValueIdentity identity{};
	};

	enum TokenDestroyPattern {
		Discard,
		Restore,
	};
	struct TemplateTypeArgParsingResult
	{
	protected:
		TemplateArgumentVector template_type_args_;	// use read_template_type_args() or move_template_type_args() to access

	public:
		Parser* parser_ = nullptr;
		SaveHandle original_token_ = 0;
		mutable TokenDestroyPattern destroy_pattern_ = TokenDestroyPattern::Discard;

		TemplateTypeArgParsingResult() = default;

		TemplateTypeArgParsingResult(Parser* p, TemplateArgumentVector args, SaveHandle save, TokenDestroyPattern destroy_pattern)
			: template_type_args_(std::move(args)), parser_(p), original_token_(save), destroy_pattern_(destroy_pattern) {}

		TemplateTypeArgParsingResult(TemplateTypeArgParsingResult&& other) noexcept
			: template_type_args_(std::move(other.template_type_args_)), parser_(other.parser_),
			  original_token_(other.original_token_), destroy_pattern_(other.destroy_pattern_) {
			other.original_token_ = 0;  // Prevent destructor from restoring
		}

		TemplateTypeArgParsingResult& operator=(TemplateTypeArgParsingResult&& other) noexcept {
			if (this != &other) {
				parser_ = other.parser_;
				template_type_args_ = std::move(other.template_type_args_);
				original_token_ = other.original_token_;
				destroy_pattern_ = other.destroy_pattern_;
				other.original_token_ = 0;
			}
			return *this;
		}

		void restore_token_position() {
			if (parser_ && original_token_) {
				parser_->restore_token_position(original_token_);
				parser_->discard_saved_token(original_token_);
				original_token_ = 0;
			}
		}

		~TemplateTypeArgParsingResult() {
			if (destroy_pattern_ == Restore) {
				restore_token_position();
			} else if (parser_ && original_token_) {
				parser_->discard_saved_token(original_token_);
			}
		}

		operator bool() const { return (parser_ != nullptr && original_token_ != 0); }
		const TemplateArgumentVector& read_template_type_args() const {	// If we use the arguments, we change to discard
			destroy_pattern_ = TokenDestroyPattern::Discard;
			return template_type_args_;
		}
		TemplateArgumentVector&& move_template_type_args() {	// If we use the arguments, we change to discard
			destroy_pattern_ = TokenDestroyPattern::Discard;
			return std::move(template_type_args_);
		}
	};

	ParseResult parse_template_template_parameter_forms(TemplateParameterVector& out_params);  // NEW: Parse template<template<typename> class T> forms
	ParseResult parse_template_template_parameter_form();  // NEW: Parse single template<template<typename> class T> form
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments();	// NEW: Parse explicit template arguments like <int, float>
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments(std::vector<ASTNode>* out_type_nodes);
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments(TemplateAstNodeVector* out_type_nodes);
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments(
		std::span<const TemplateParameterNode> target_template_params,
		std::vector<ASTNode>* out_type_nodes);
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments(
		std::span<const TemplateParameterNode> target_template_params,
		TemplateAstNodeVector* out_type_nodes);
	std::optional<TemplateArgumentVector> parse_explicit_template_arguments(
		const TemplateNameLookupResult& template_lookup,
		TemplateAstNodeVector* out_type_nodes);
	std::optional<StringHandle> tryConsumePublishedTemplateTemplateArgumentName(Token& resolved_token);
	std::optional<StringHandle> tryConsumePublishedTemplateOwnedArgumentName(Token& resolved_token, PublishedTemplateArgumentIdentity& resolved_identity);
	const TypeInfo* tryResolvePublishedTemplateInstantiationOwner(
		std::string_view owner_template_name, std::span<const TemplateTypeArg> owner_args, bool global_qualified);
	const TypeInfo* tryResolvePublishedNestedTemplateOwner(
		const TypeInfo& enclosing_owner_info, StringHandle member_name, std::span<const TemplateTypeArg> owner_args,
		std::vector<TemplateTypeArg>& segment_args_scratch);
	std::optional<StringHandle> tryResolvePublishedTemplateOwnedArgumentOwner(
		std::string_view owner_template_name, std::span<const TemplateTypeArg> owner_args,
		StringHandle member_name, bool global_qualified);
	std::optional<StringHandle> tryResolvePublishedTemplateTemplateArgumentInScope(std::span<const StringHandle> components, bool global_qualified);
	enum class PublishedTemplateTemplateArgumentParseResult : uint8_t { NotMatched, Continue, Done, Invalid };
	PublishedTemplateTemplateArgumentParseResult tryParsePublishedTemplateTemplateArgument(
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes);
	enum class ExplicitSimpleTemplateArgKind : uint8_t { NotSimple, TypeLike, ValueLike, Unknown };
	enum class ExplicitTemplateArgParseStep : uint8_t { NotMatched, Continue, Done, Failed, ParseAsType };
	std::pair<ExplicitSimpleTemplateArgKind, std::optional<TemplateTypeArg>> classifyExplicitSimpleTemplateArgName(StringHandle name_handle);
	ExplicitSimpleTemplateArgKind classifyExplicitSimpleTemplateArg(const ExpressionNode& expr);
	std::optional<TypeCategory> dependentIdentifierValueCategory(StringHandle name_handle);
	TypeCategory dependentExpressionValueCategory(const ExpressionNode& expr, std::optional<StringHandle> dependent_name);
	bool qualifiedIdNamesVariableTemplate(const QualifiedIdentifierNode& qi);
	bool hasConcreteSubstitutionForName(StringHandle name) const;
	bool expressionHasUnsubstitutedDependency(const ASTNode& node);
	bool explicitTemplateArgumentSourceSpellsTemplateId();
	bool explicitTemplateArgumentSourceNamesVariableTemplate();
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentIdentifier(TemplateArgumentVector& template_args,
		TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos, SaveHandle arg_saved_pos, StringHandle dependent_member_probe);
	ExplicitTemplateArgParseStep tryParseExplicitTemplateArgumentAliasTemplate(TemplateArgumentVector& template_args,
		SaveHandle saved_pos, SaveHandle arg_saved_pos, SaveHandle identifier_saved_pos, StringHandle identifier_handle,
		StringHandle dependent_member_probe);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentSimpleIdentifier(const Token& identifier_token,
		StringHandle identifier_handle, SaveHandle identifier_saved_pos, TemplateArgumentVector& template_args,
		TemplateAstNodeVector* out_type_nodes, SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentExpression(TemplateArgumentVector& template_args,
		TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos, SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep finishExplicitTemplateArgumentExpression(const ParseResult& expr_result,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep tryParseExplicitTemplateArgumentBoolLiteral(const ParseResult& expr_result,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep tryParseExplicitTemplateArgumentNumericLiteral(const ParseResult& expr_result,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentConstantExpression(const ParseResult& expr_result,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentDependentExpression(const ParseResult& expr_result,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep tryParseExplicitTemplateArgumentVariableTemplateValue(TemplateArgumentVector& template_args,
		TemplateAstNodeVector* out_type_nodes, SaveHandle arg_saved_pos);
	ExplicitTemplateArgParseStep finishExplicitTemplateArgumentType(TypeSpecifierNode& type_node, ASTNode type_ast_node,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		StringHandle dependent_member_probe, bool source_spells_template_id);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentParenthesizedType(TypeSpecifierNode& type_node,
		bool parsed_reference_to_array_type, CallingConvention direct_function_calling_convention);
	void parseExplicitTemplateArgumentParenthesizedDeclarator(TypeSpecifierNode& type_node, bool parsed_reference_to_array_type);
	ExplicitTemplateArgParseStep parseExplicitTemplateArgumentArraySuffixes(TypeSpecifierNode& type_node,
		std::span<const ASTNode> type_id_array_bound_expressions,
		TemplateParamNameVector& parsed_array_dimension_parameter_names, SaveHandle saved_pos);
	ExplicitTemplateArgParseStep classifyExplicitTemplateArgumentType(TypeSpecifierNode& type_node, ASTNode type_ast_node,
		TemplateArgumentVector& template_args, TemplateAstNodeVector* out_type_nodes, SaveHandle saved_pos,
		StringHandle dependent_member_probe, bool source_spells_template_id,
		TemplateParamNameVector parsed_array_dimension_parameter_names, MemberPointerKind member_pointer_kind);
	void classifyExplicitTemplateArgumentsAgainstParameters(
		std::span<const TemplateParameterNode> target_template_params,
		TemplateArgumentVector& template_args,
		std::span<const ASTNode> argument_syntax_nodes);
	bool looksLikeDependentMemberTemplateWithoutKeyword();
	StringHandle extractDependentMemberProbeFromCurrentTemplateArg();
	TemplateTypeArgParsingResult parse_explicit_template_arguments_as_result(TokenDestroyPattern destroy_pattern);	// NEW: Lookahead to check if '<' starts template arguments (Phase 1 of C++20 disambiguation)
	ConstructorLookaheadResult consume_constructor_or_destructor_prefix(std::string_view class_name);  // Priority 3: Consume ClassName[<...>]::[~] prefix and detect ClassName( pattern (advances token position)
	ConstructorLookaheadResult lookahead_constructor_or_destructor(std::string_view class_name);	 // Priority 3: Detect ClassName[<...>]::[~]ClassName( pattern with save/restore

		// Phase 2: Unified Qualified Identifier Parser (Sprint 3-4)
	std::optional<QualifiedIdParseResult> parse_qualified_identifier_with_templates();  // NEW: Unified parser for all qualified identifier contexts

	enum class ConstantEvaluationMode : uint8_t { Ordinary, Speculative };
	std::optional<ConstantValue> tryEvaluateConstantExpression(const ASTNode& expr_node, ConstantEvaluationMode mode);
	std::optional<ASTNode> try_instantiate_template(std::string_view template_name, std::span<const TypeSpecifierNode> arg_types);  // NEW: Try to instantiate a template
	std::optional<ASTNode> try_instantiate_single_template(const ASTNode& template_node, std::string_view template_name,
		std::span<const TypeSpecifierNode> arg_types, int& recursion_depth, FunctionTemplateInstantiation instantiation);
	const FunctionDeclarationNode* tryInstantiateOperatorTemplateForBinary(
		std::string_view op_symbol,
		const TypeSpecifierNode& left_type_spec,
		const TypeSpecifierNode& right_type_spec,
		const ASTNode& left_argument,
		const ASTNode& right_argument);
	std::optional<ASTNode> try_instantiate_template_explicit(std::string_view template_name, std::span<const TemplateTypeArg> explicit_types, size_t call_arg_count = SIZE_MAX);	// NEW: Instantiate with explicit args
	std::optional<ASTNode> try_instantiate_template_explicit(std::string_view template_name, std::span<const TemplateTypeArg> explicit_types, std::span<const TypeSpecifierNode> arg_types);
	TemplateNameLookupRequest buildTemplateNameLookupRequest(
		StringHandle template_name,
		TemplateNameLookupKind lookup_kind,
		bool is_dependent) const;
	TemplateNameLookupRequest buildFunctionTemplateLookupRequest(
		StringHandle template_name,
		TemplateNameLookupKind lookup_kind,
		bool is_dependent) const;
	std::vector<TemplateNameLookupCandidate> lookupFunctionTemplateCandidatesForInstantiation(
		std::string_view template_name,
		int recursion_depth);
	TemplateNameLookupRequest buildMemberFunctionTemplateLookupRequest(
		StringHandle owner_name,
		StringHandle member_name,
		bool is_dependent) const;
	TemplateNameLookupCandidateVector lookupMemberFunctionTemplateCandidatesForInstantiation(
		std::string_view struct_name,
		std::string_view member_name);
	std::vector<ASTNode> materializeFunctionTemplateCandidateDeclarations(
		std::span<const TemplateNameLookupCandidate> candidates) const;
	
	using DeducedTemplateArgPackMap =
		std::unordered_map<StringHandle, TemplateArgumentVector, StringHash, StringEqual>;
	using NamedTemplateTypeDeductionVector =
		std::vector<NamedTemplateTypeDeduction>;
	using NamedTemplateArgPackDeductionVector =
		std::vector<NamedTemplateArgPackDeduction>;

	struct CallArgDeductionInfo {
		std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual> param_name_to_arg;
		DeducedTemplateArgPackMap param_name_to_pack_args;
		std::unordered_set<size_t> pre_deduced_arg_indices;
		std::vector<size_t> func_param_to_call_arg_index;
		size_t function_pack_call_arg_start = SIZE_MAX;
		size_t function_pack_call_arg_end = SIZE_MAX;
		// Name of the template-parameter pack that the function-parameter pack expands.
		// Used by try_instantiate_template_explicit to gate the call-arg-slice deduction
		// check on the correct template pack (not e.g. a non-type pack that sits in the
		// template parameter list but has no function-parameter counterpart).
		StringHandle function_pack_template_param_name;
		// All template-parameter pack names that appear as dependent positions in the
		// function-parameter pack's element type.  For simple "Ts... args" this is {Ts}.
		// For template-specialisation element types like "Box<Ts>... args" this is {Ts}.
		// For multi-dependent types like "Pair<Ts,Us>... args" this is {Ts, Us}.
		// Used by deduceTemplateArgsFromCall to allow each matching pack param to consume
		// its corresponding position from every pack call argument.
		std::unordered_set<StringHandle, StringHash, StringEqual> function_pack_dependent_param_names;
		// TypeIndex of the function-parameter pack's element type.
		// Set when the pack parameter has a type (e.g. for "Box<Ts>... boxes" this holds
		// the TypeIndex for Box<Ts>).  Used by deduceTemplateArgsFromCall to extract inner
		// template arguments (e.g. Ts→int) from pack call arguments (e.g. Box<int>) rather
		// than deducing the outer type (Box<int>) directly.
		TypeIndex function_pack_element_type_index;
		// The original declarator of the function-parameter pack, retained so pack
		// elements can be deduced against `const T&`, `T&&`, or by-value patterns.
		std::optional<TypeSpecifierNode> function_pack_element_pattern;
		std::unordered_set<StringHandle, StringHash, StringEqual> positional_deducible_param_names;
	};
	static void collectDependentTemplateParamNamesFromType(
		TypeIndex pattern_type_index,
		const std::unordered_map<StringHandle, const TemplateParameterNode*, StringHash, StringEqual>&
			tparam_nodes_by_name,
		StringHandle& primary_name,
		std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_param_names);
	static std::optional<TemplateTypeArg> extractNestedTemplateArgForDependentName(
		TypeIndex pattern_type_index,
		TypeIndex concrete_type_index,
		StringHandle dependent_name);
	static std::optional<bool> preDeduceTemplateArgsFromMatchingTypes(
		const TypeSpecifierNode& pattern_type,
		const TypeSpecifierNode& concrete_type,
		std::span<const TemplateParameterNode> template_params,
		std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>& param_name_to_arg,
		DeducedTemplateArgPackMap& param_name_to_pack_args,
		int recursion_depth);
	static std::optional<bool> preDeduceTemplateArgsFromMatchingTypes(
		const TypeSpecifierNode& pattern_type,
		const TypeSpecifierNode& concrete_type,
		std::span<const TemplateParameterNode> template_params,
		NamedTemplateTypeDeductionVector& param_name_to_arg,
		DeducedTemplateArgPackMap& param_name_to_pack_args,
		int recursion_depth);
	static std::optional<bool> preDeduceTemplateArgsFromMatchingTypes(
		const TypeSpecifierNode& pattern_type,
		const TypeSpecifierNode& concrete_type,
		std::span<const TemplateParameterNode> template_params,
		NamedTemplateTypeDeductionVector& param_name_to_arg,
		NamedTemplateArgPackDeductionVector& param_name_to_pack_args,
		int recursion_depth);
	bool tryAppendDefaultTemplateArg(
		const TemplateParameterNode& param,
		std::span<const TemplateParameterNode> template_params,
		TemplateArgumentVector& template_args,
		NamespaceHandle source_namespace);
	bool tryAppendMemberDefaultTemplateArg(
		const TemplateParameterNode& param,
		const TemplateParameterVector& template_params,
		const OuterTemplateBinding* outer_binding,
		TemplateArgumentVector& template_args,
		TypeIndex injected_class_owner_type);
	void appendOuterBindingSubstitutionInputs(
		const OuterTemplateBinding& outer_binding,
		TemplateAstNodeVector& out_params,
		TemplateArgumentVector& out_args);
	ASTNode substituteNonTypeDefaultExpression(
		const ASTNode& default_node,
		const TemplateParameterVector& template_params,
		std::span<const TemplateTypeArg> template_args);
	std::optional<TemplateTypeArg> substituteAndEvaluateNonTypeDefault(
		const ASTNode& default_node,
		const TemplateParameterVector& template_params,
		std::span<const TemplateTypeArg> template_args);
	std::optional<TemplateTypeArg> substituteAndEvaluateNonTypeDefault(
		const ASTNode& default_node,
		const TemplateParameterVector& template_params,
		std::span<const TemplateTypeArg> template_args,
		std::span<const std::string_view> template_param_names);
	std::optional<TemplateArgumentVector> deduceTemplateArgsFromCall(
		const TemplateParameterVector& template_params,
		std::span<const TypeSpecifierNode> arg_types,
		const CallArgDeductionInfo& deduction_info,
		size_t function_pack_arg_start,
		int recursion_depth,
		NamespaceHandle source_namespace);
	std::optional<TemplateArgumentVector> tryDeduceFunctionTemplateAddressArguments(
		const TemplateFunctionDeclarationNode& function_template,
		std::span<const TypeSpecifierNode> target_parameter_types,
		const TypeSpecifierNode& target_return_type,
		TypeId target_return_type_id,
		bool& return_type_deduced);
	static std::optional<TemplateTypeArg> tryMaterializeCanonicalTemplateTypeBinding(CanonicalTypeTable& canonical_types,
		const TypeSpecifierNode& target_type, TypeId target_type_id, TypeId target_binding);
	const FunctionDeclarationNode* resolveFreeFunctionAddressForTarget(ASTNode& argument, const TypeSpecifierNode& target_type);
	struct TemplateDeductionCandidate {
		TemplateArgumentVector template_args;
		CallArgDeductionInfo deduction_info;
		size_t function_pack_arg_start = SIZE_MAX;
	};
	std::optional<TemplateDeductionCandidate> deduceTemplateCandidateViability(
		const TemplateParameterVector& template_params,
		std::span<const ASTNode> func_params,
		std::span<const TypeSpecifierNode> arg_types,
		NamespaceHandle source_namespace,
		int recursion_depth);
	std::optional<TemplateDeductionCandidate> deduceTemplateCandidateViability(
		const TemplateParameterVector& template_params,
		const FunctionDeclarationNode& func_decl,
		std::span<const TypeSpecifierNode> arg_types,
		int recursion_depth);
	std::optional<TemplateDeductionCandidate> deduceTemplateCandidateViability(
		const TemplateParameterVector& template_params,
		const ConstructorDeclarationNode& ctor_decl,
		std::span<const TypeSpecifierNode> arg_types,
		int recursion_depth);
	// Shared pre-deduction helper for matching function-parameter slots to call-argument
	// types. The returned metadata also carries the canonical function-param → call-arg
	// mapping so deduction sites can reuse one pack-aware view of the call shape.
	std::optional<CallArgDeductionInfo> buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	std::span<const ASTNode> func_params,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	const std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>* prebound_template_args);
std::optional<CallArgDeductionInfo> buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	std::span<const ASTNode> func_params,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	std::span<const NamedTemplateTypeDeduction> prebound_template_args);
std::optional<CallArgDeductionInfo> buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	const std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>* prebound_template_args);
std::optional<CallArgDeductionInfo> buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	std::span<const NamedTemplateTypeDeduction> prebound_template_args);
	// Function-parameter packs are defined by the declarator ellipsis
	// (DeclarationNode::is_parameter_pack). Type structure alone is not enough:
	// Wrap<Ts>... xs is a pack, while const Node<U, Others...>& other is not.
	bool isTemplateFunctionParameterPack(const DeclarationNode& func_param_decl);
	bool functionTemplateAcceptsCallArgumentCount(
		const FunctionDeclarationNode& func_decl,
		size_t argument_count);
	bool tryCollectFunctionCallArgTypes(
		const ChunkedVector<ASTNode>& arguments,
		std::vector<TypeSpecifierNode>& arg_types_out);
	bool tryCollectPointOfInstantiationFunctionCallArgTypes(
		const ChunkedVector<ASTNode>& arguments,
		std::vector<TypeSpecifierNode>& arg_types_out);
	std::optional<TemplateArgumentVector> materializeConcreteCallTemplateArguments(
		std::span<const ASTNode> template_argument_nodes);
	std::optional<TypeSpecifierNode> tryBuildFunctionTemplateAddressType(
		const QualifiedIdentifierNode& function_id);
	std::optional<ASTNode> resolveDependentUnqualifiedCallAtPointOfInstantiation(
		const DependentUnqualifiedCallLookupRecord& record,
		const ChunkedVector<ASTNode>& arguments,
		std::span<const TypeSpecifierNode> arg_types);
	std::optional<ASTNode> tryInstantiateTemplateFromCallArguments(
		std::string_view qualified_name,
		std::string_view simple_name,
		const ChunkedVector<ASTNode>& arguments);
	std::optional<ASTNode> tryInstantiateFunctionTemplateFromArgTypes(
		std::string_view qualified_name,
		std::string_view simple_name,
		std::span<const TypeSpecifierNode> arg_types);
	std::optional<ASTNode> tryInstantiateAdlTemplateCandidates(
		StringHandle callee_name,
		bool argument_dependent_lookup_included,
		std::span<const TypeSpecifierNode> arg_types,
		std::span<const ASTNode> overload_candidates = {});
	void appendFunctionCallArgType(const ASTNode& arg_node, std::vector<TypeSpecifierNode>* arg_types_out);
	bool tryCollectOrdinaryDirectCallArgTypes(
		const ChunkedVector<ASTNode>& args,
		std::vector<TypeSpecifierNode>* arg_types_out);
	std::optional<FunctionCallDefinitionLookupRecord>
	tryBuildCurrentFunctionCallDefinitionLookupRecord(
		const Token& callee_token,
		std::span<const TypeSpecifierNode> arg_types,
		bool has_deferred_template_call_args,
		const FunctionDeclarationNode& func_decl,
		bool ordinary_lookup_included,
		bool argument_dependent_lookup_included);
	ExpressionNode makeDeferredOrdinaryDirectCallExpr(
		const ASTNode& resolved_decl,
		ChunkedVector<ASTNode>&& arguments,
		Token called_from_token);
	ExpressionNode makeDeferredDependentQualifiedCallExpr(
		std::string_view qualified_call_name,
		const Token& called_from_token,
		ChunkedVector<ASTNode>&& arguments,
		const TypeInfo::DependentQualifiedNameRecord* dependent_record,
		std::vector<ASTNode>&& template_argument_nodes,
		const TypeSpecifierNode* parser_return_type_hint);
	std::optional<ASTNode> resolveDefinitionBoundOrdinaryCall(
		const FunctionCallDefinitionLookupRecord& record,
		std::span<const TypeSpecifierNode> arg_types, const ChunkedVector<ASTNode>& arguments);
	std::optional<ASTNode> resolveDefinitionBoundQualifiedTemplateCall(
		const FunctionCallDefinitionLookupRecord& record,
		std::string_view qualified_name,
		std::span<const ASTNode> template_argument_nodes,
		const ChunkedVector<ASTNode>& arguments,
		std::span<const TypeSpecifierNode> arg_types);
	std::optional<ASTNode> resolveDeferredQualifiedTemplateCall(
		std::string_view qualified_name,
		std::span<const ASTNode> template_argument_nodes,
		const ChunkedVector<ASTNode>& arguments,
		std::span<const TypeSpecifierNode> arg_types);
	// Shared helper: re-parse a template function body with concrete argument substitution.
	// Called from both try_instantiate_template_explicit and try_instantiate_single_template
	// after cycle detection has already passed.  Sets new_func_ref's definition.
	// Pack-parameter state (pack_param_info_, has_parameter_packs_) and cycle detection
	// remain entirely in the callers.  The callers must set pack_param_info_ to the
	// already-expanded pack info before the call and restore it afterwards.
	// This function does not touch pack_param_info_ so that complex pack types such as
	// std::pair<Args,int>... work correctly (the type-name matching done by the old
	// internal rebuild only worked for simple Args... cases).
	void reparse_template_function_body(
		FunctionDeclarationNode& new_func_ref,
		const FunctionDeclarationNode& func_decl,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		TemplateDeclId template_decl_id);
	struct FunctionTemplateInstantiationContext {
		std::string_view template_name;
		const TemplateFunctionDeclarationNode& template_func;
		const FunctionDeclarationNode& func_decl;
		std::span<const TemplateParameterNode> template_params;
		std::span<const TemplateTypeArg> template_args;
		const FlashCpp::TemplateInstantiationKey& key;
		uintptr_t overload_id;
		int recursion_depth;
	};
	struct FunctionTemplateBindingData {
		const std::span<const TypeSpecifierNode>* arg_types;
		const std::span<const size_t>* template_param_arg_starts;
		const std::span<const size_t>* template_param_arg_counts;
		const std::optional<CallArgDeductionInfo>* deduction_info;
		const std::optional<TypeSpecifierNode>* reparsed_trailing_return_type;
	};
	enum class FunctionTemplateInstantiationFlags : uint16_t {
		None = 0,
		ExplicitMaterialization = 1u << 0,
		CacheableInstantiation = 1u << 1,
		CommitInstantiation = 1u << 2,
		RegisterInstantiation = 1u << 3,
		MemoizeBodyReparseFailure = 1u << 4,
		RunInlineHeuristic = 1u << 5,
		SkipBodyMaterialization = 1u << 6
	};
	static constexpr FunctionTemplateInstantiationFlags mergeInstantiationFlags(
		FunctionTemplateInstantiationFlags lhs,
		FunctionTemplateInstantiationFlags rhs) {
		return static_cast<FunctionTemplateInstantiationFlags>(
			static_cast<uint16_t>(lhs) | static_cast<uint16_t>(rhs));
	}
	static constexpr bool hasInstantiationFlag(
		FunctionTemplateInstantiationFlags flags,
		FunctionTemplateInstantiationFlags flag) {
		return (static_cast<uint16_t>(flags) & static_cast<uint16_t>(flag)) != 0;
	}
	bool materializeTemplateFunctionParameters(
		FunctionDeclarationNode& new_func_ref,
		const FunctionTemplateInstantiationContext& instantiation_context,
		const FunctionTemplateBindingData& binding_data,
		FunctionTemplateInstantiationFlags instantiation_flags);
	std::optional<ASTNode> finalizeInstantiatedFunction(
		ASTNode new_func_node,
		FunctionDeclarationNode& new_func_ref,
		const FunctionTemplateInstantiationContext& instantiation_context,
		std::string_view mangled_name,
		FunctionTemplateInstantiationFlags instantiation_flags);
	std::optional<ASTNode> instantiateBoundFunctionTemplate(
		const FunctionTemplateInstantiationContext& instantiation_context,
		const FunctionTemplateBindingData& binding_data,
		FunctionTemplateInstantiationFlags instantiation_flags);
	// Populate template_param_substitutions_ from a normalized template environment
	// for body-reparse paths so non-type params (e.g. int N → 4) are resolved in parse_block().
	void populateTemplateParamSubstitutions(
		TemplateVector<TemplateParamSubstitution, 4>& subs,
		const TemplateEnvironment& environment);
	// RAII guard that installs parse-time PACK bindings for replayed
	// initializer/body parsing so a `<Pack...>` expansion resolves its arity
	// from the active binding environment instead of re-classifying token text:
	// - template_param_substitutions_ gains variadic-pack-only entries bound to
	//   N elements; an empty pack binds to zero args so the expansion yields no
	//   arguments,
	// - template_param_pack_sizes_ gains the authoritative per-pack sizes.
	// Pre-existing substitution entries are preserved untouched: replay parsing
	// keeps whatever binding context its caller installed, and non-pack
	// parameters stay dependent here so replay produces the same AST shape as
	// the original declaration parse for exactly one later substitution pass.
	class ReplayTemplateBindings {
	public:
		ReplayTemplateBindings(
			Parser& parser,
			std::span<const TemplateParameterNode> template_params,
			std::span<const TemplateTypeArg> template_args,
			const TemplateEnvironment& environment)
			: parser_(parser),
			  substitutions_base_size_(parser.template_param_substitutions_.size()),
			  pack_sizes_base_size_(parser.template_param_pack_sizes_.size()) {
			bool environment_has_packs = false;
			for (const TemplateEnvironment* env = &environment;
				 env != nullptr;
				 env = env->parent) {
				for (const TemplateBinding& binding : env->bindings) {
					if (!binding.is_pack) {
						continue;
					}
					environment_has_packs = true;
					TemplateParamSubstitution pack_substitution;
					pack_substitution.param_name = binding.name;
					pack_substitution.is_pack = true;
					pack_substitution.pack_args.assign(
						binding.args.begin(),
						binding.args.end());
					parser_.template_param_substitutions_.push_back(
						std::move(pack_substitution));
				}
			}
			bool params_have_variadic = false;
			for (const TemplateParameterNode& param : template_params) {
				if (!param.is_variadic()) {
					continue;
				}
				params_have_variadic = true;
				parser_.template_param_pack_sizes_.emplace_back(
					param.nameHandle(),
					Parser::countPackSizeFromParams(param.name(), template_params, template_args.size())
						.value_or(0));
			}
			installed_ = environment_has_packs || params_have_variadic;
		}

		~ReplayTemplateBindings() {
			if (!installed_) {
				return;
			}
			auto truncate_to_base_size = [](auto& container, size_t base_size) {
				if (container.size() > base_size) {
					container.resize(base_size);
				}
			};
			truncate_to_base_size(parser_.template_param_pack_sizes_, pack_sizes_base_size_);
			truncate_to_base_size(parser_.template_param_substitutions_, substitutions_base_size_);
		}

		ReplayTemplateBindings(const ReplayTemplateBindings&) = delete;
		ReplayTemplateBindings& operator=(const ReplayTemplateBindings&) = delete;

	private:
		Parser& parser_;
		size_t substitutions_base_size_;
		size_t pack_sizes_base_size_;
		bool installed_;
	};
	// Build outer-template binding data from the AST template parameter list so
	// parameter names and args stay index-aligned even if the parameter list
	// ever stops being a pure TemplateParameterNode sequence.
	template <typename ParamContainer, typename ArgContainer, typename OutArgContainer>
	void collectOuterTemplateBindings(
		const ParamContainer& template_params,
		const ArgContainer& template_args,
		TemplateParamNameVector& out_param_names,
		OutArgContainer& out_args) const {
		out_param_names.clear();
		out_args.clear();
		out_param_names.reserve(template_args.size());
		out_args.reserve(template_args.size());
		size_t argument_index = 0;
		for (size_t parameter_index = 0; parameter_index < template_params.size(); ++parameter_index) {
			const TemplateParameterNode* parameter = tryGetTemplateParameterNode(template_params[parameter_index]);
			if (parameter == nullptr) continue;
			const size_t count = parameter->is_variadic() ? countTemplatePackArguments(template_params, template_args, parameter_index, argument_index)
				: static_cast<size_t>(argument_index < template_args.size());
			for (size_t index = 0; index < count; ++index) {
				out_param_names.push_back(parameter->nameHandle());
				out_args.push_back(template_args[argument_index++]);
			}
		}
	}
	template <typename ParamContainer, typename ArgContainer>
	void collectOuterTemplateBinding(
		const ParamContainer& template_params,
		const ArgContainer& template_args,
		OuterTemplateBinding& out_binding) const {
		out_binding.param_names.clear();
		out_binding.bindings.clear();
		out_binding.param_args.clear();
		out_binding.params.clear();
		out_binding.all_args.clear();
		out_binding.param_names.reserve(template_params.size());
		out_binding.param_args.reserve(template_params.size());
		out_binding.params.reserve(template_params.size());
		out_binding.all_args.reserve(template_args.size());

		TemplateParameterVector normalized_params;
		normalized_params.reserve(template_params.size());
		for (size_t i = 0; i < template_params.size(); ++i) {
			const TemplateParameterNode* tparam = tryGetTemplateParameterNode(template_params[i]);
			if (tparam == nullptr) {
				continue;
			}
			if constexpr (std::is_same_v<std::decay_t<decltype(template_params[i])>, ASTNode>) {
				out_binding.params.push_back(template_params[i]);
			} else {
				out_binding.params.push_back(ASTNode::emplace_node<TemplateParameterNode>(*tparam));
			}
			normalized_params.push_back(*tparam);
		}

		const TemplateEnvironment environment = buildTemplateEnvironment(
			std::span<const TemplateParameterNode>(normalized_params.data(), normalized_params.size()),
			std::span<const TemplateTypeArg>(template_args.data(), template_args.size()),
			nullptr);

		for (const TemplateBinding& binding : environment.bindings) {
			out_binding.bindings.push_back(binding);
			out_binding.param_names.push_back(binding.name);
			if (binding.is_pack) {
				if (!binding.args.empty()) {
					out_binding.param_args.push_back(binding.args.front());
				} else {
					out_binding.param_args.push_back(TemplateTypeArg());
				}
				for (const TemplateTypeArg& pack_arg : binding.args) {
					out_binding.all_args.push_back(pack_arg);
				}
				continue;
			}
			if (!binding.args.empty()) {
				out_binding.param_args.push_back(binding.args.front());
				out_binding.all_args.push_back(binding.args.front());
			} else {
				out_binding.param_args.push_back(TemplateTypeArg());
			}
		}
	}
	template <typename NodeT, typename ParamContainer, typename ArgContainer>
	void setOuterTemplateBindingsFromParams(
		NodeT& node,
		const ParamContainer& template_params,
		const ArgContainer& template_args) {
		TemplateParamNameVector outer_template_param_names;
		std::vector<std::decay_t<decltype(template_args[0])>> filtered_template_args;
		collectOuterTemplateBindings(template_params, template_args, outer_template_param_names, filtered_template_args);

		if (!outer_template_param_names.empty()) {
			node.set_outer_template_bindings(outer_template_param_names, filtered_template_args);
		}
	}
	static void copyDefinitionParameterIdentifiers(
		std::span<ASTNode> instantiated_params,
		std::span<const ASTNode> definition_params);
	static void copyDefinitionParameterTypes(
		std::span<ASTNode> instantiated_params,
		std::span<const ASTNode> definition_params);
	static void syncOutOfLineConstructorTemplateParameters(
		std::span<ASTNode> instantiated_params,
		std::span<const ASTNode> definition_params);
	static StringHandle computeInstantiatedLookupName(
		StringHandle original_name,
		OverloadableOperator op_kind,
		const TypeSpecifierNode& substituted_return_type);
	SubstitutedMemberFunctionShell createSubstitutedMemberFunctionShell(
		const FunctionDeclarationNode& original_func,
		const ASTNode& original_return_type_node,
		const Token& fallback_return_token,
		StringHandle parent_struct_name,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		const StructDeclarationNode* owner_decl,
		TypeIndex instantiated_owner_type_index, // Rewrite self-references (e.g. W<T>& -> W<int>&)
		TypeIndex override_return_type_index,	  // Force return TypeIndex when caller already resolved aliases
		OverloadableOperator operator_kind,
		StringHandle effective_name_override,	   // Use precomputed lookup name instead of recomputing
		StringHandle partial_pattern_owner_name,  // Enable partial-pattern pointer-depth clamp when valid
		bool apply_bound_metadata_to_full_substitution, // Apply bound arg pointer/ref metadata on substituted node
		bool apply_resolved_index_to_full_substitution); // Force substituted TypeIndex onto full AST substitutions
	void substituteAndCopyMemberFunctionParameters(
		std::span<const ASTNode> original_params,
		FunctionDeclarationNode& target_node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		const StructDeclarationNode* owner_decl,
		TypeIndex instantiated_owner_type_index, // Rewrite self-referential parameter type indices
		TypeIndex self_type_from_index,		   // Optional explicit self-type rewrite source (invalid = disabled)
		TypeIndex self_type_to_index,			   // Optional explicit self-type rewrite target
		SubstitutedDefaultArgumentPolicy default_argument_policy, // Default-arg substitution strategy
		bool preserve_parameter_cv_qualifier, // Keep declared cv qualifier; false reproduces decl-only legacy behavior
		bool apply_bound_metadata_to_full_substitution, // Apply bound arg pointer/ref metadata on substituted node
		bool apply_resolved_index_to_full_substitution, // Force substituted TypeIndex onto full AST substitutions
		bool preserve_dependent_member_template_signature_identity); // Preserve member-template dependent placeholders when replay needs exact identity
	template <typename TemplateParamsContainer, typename TemplateArgsContainer>
	StringHandle resolveBaseInitializerNameForTemplateArgs(
		StringHandle base_name,
		const TemplateParamsContainer& template_params,
		const TemplateArgsContainer& template_args) {
		for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
			const TemplateParameterNode* param = tryGetTemplateParameterNode(template_params[i]);
			if (param == nullptr) {
				continue;
			}

			if (param->kind() != TemplateParameterKind::Type || param->nameHandle() != base_name) {
				continue;
			}

			const TemplateTypeArg& concrete_arg = template_args[i];
			if (concrete_arg.is_value || !concrete_arg.type_index.is_valid()) {
				break;
			}

			const TypeInfo* base_type_info = tryGetTypeInfo(concrete_arg.type_index);
			if (!base_type_info) {
				break;
			}

			if (base_type_info->isTemplateInstantiation() &&
				(!base_type_info->getStructInfo() || !base_type_info->getStructInfo()->total_size.is_set())) {
				std::string_view base_template_name = StringTable::getStringView(base_type_info->baseTemplateName());
				std::vector<TemplateTypeArg> concrete_base_args =
					materializeTemplateArgs(*base_type_info, template_params, template_args,
						[this](const ASTNode& expr, std::span<const ASTNode> params, std::span<const TemplateTypeArg> args) {
							return this->evaluateDependentNTTPExpression(expr, params, args);
						});
				auto instantiated_base = try_instantiate_class_template(base_template_name, concrete_base_args, false);
				if (instantiated_base.declaration) {
					registerAndNormalizeLateMaterializedTopLevelNode(*instantiated_base.declaration);
				}
				if (instantiated_base.name().isValid()) {
					return instantiated_base.name();
				}
				std::string_view instantiated_base_name =
					get_instantiated_class_name(base_template_name, concrete_base_args);
				auto instantiated_base_it =
					getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_base_name));
				if (instantiated_base_it != getTypesByNameMap().end()) {
					return instantiated_base_it->second->name();
				}
			}

			return base_type_info->name();
		}

		return base_name;
	}
	template <typename TemplateParamsContainer, typename TemplateArgsContainer, typename OutputContainer>
	void materializePlaceholderTemplateArgsInto(
		const TypeInfo& placeholder_info,
		const TemplateParamsContainer& template_params,
		const TemplateArgsContainer& template_args,
		OutputContainer& concrete_args) {
		concrete_args.clear();
		concrete_args.reserve(placeholder_info.templateArgs().size());
		auto appendExpandedPackArgs =
			[&](const TypeInfo::TemplateArgInfo& arg_info,
				OutputContainer& out_args) -> bool {
			if (!arg_info.dependent_name.isValid()) {
				return false;
			}

			size_t arg_index = 0;
			for (size_t i = 0; i < template_params.size(); ++i) {
				const TemplateParameterNode* param = tryGetTemplateParameterNode(template_params[i]);
				if (param == nullptr) {
					continue;
				}

				if (param->is_variadic()) {
					size_t remaining_args = arg_index < template_args.size()
						? template_args.size() - arg_index
						: 0;
					size_t required_after =
						countRequiredTemplateArgsAfter<
							TemplateParamsContainer,
							TemplateArgsContainer>(template_params, i + 1);
					size_t pack_size = remaining_args > required_after
						? remaining_args - required_after
						: 0;

					if (param->nameHandle() == arg_info.dependent_name) {
						for (size_t pack_index = 0;
							 pack_index < pack_size &&
							 (arg_index + pack_index) < template_args.size();
							 ++pack_index) {
							out_args.push_back(rebindDependentTemplateTypeArg(
								template_args[arg_index + pack_index],
								arg_info));
						}
						return true;
					}

					arg_index += pack_size;
					continue;
				}

				if (arg_index >= template_args.size()) {
					break;
				}
				++arg_index;
			}

			return false;
		};

		for (const auto& arg_info : placeholder_info.templateArgs()) {
			if (appendExpandedPackArgs(arg_info, concrete_args)) {
				continue;
			}
			concrete_args.push_back(
				materializeTemplateArg(arg_info, template_params, template_args,
					[this](const ASTNode& expr, std::span<const ASTNode> params, std::span<const TemplateTypeArg> args) {
						return this->evaluateDependentNTTPExpression(expr, params, args);
					}));
		}

		const auto resolveConcreteBaseHandle = [&](std::string_view base_name) -> StringHandle {
			auto base_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(base_name));
			if (base_it == getTypesByNameMap().end() || base_it->second == nullptr) {
				return {};
			}

			const TypeInfo* base_info = base_it->second;
			if (!base_info->isTemplateInstantiation()) {
				return base_info->name();
			}

			std::string_view nested_template_name =
				StringTable::getStringView(base_info->baseTemplateName());
			if (nested_template_name.empty()) {
				return base_info->name();
			}

			std::vector<TemplateTypeArg> nested_args =
				materializeTemplateArgs(*base_info, template_params, template_args,
					[this](const ASTNode& expr, std::span<const ASTNode> params, std::span<const TemplateTypeArg> args) {
						return this->evaluateDependentNTTPExpression(expr, params, args);
					});
			auto nested_result = try_instantiate_class_template(nested_template_name, nested_args, false);
			if (nested_result.name().isValid()) {
				return nested_result.name();
			}
			std::string_view instantiated_nested_name =
				get_instantiated_class_name(nested_template_name, nested_args);
			if (instantiated_nested_name.empty()) {
				return base_info->name();
			}

			return StringTable::getOrInternStringHandle(instantiated_nested_name);
		};

		const auto apply_constant = [](TemplateTypeArg& argument, const ConstantValue& constant, TypeIndex declared) {
			if (declared.category() == TypeCategory::Invalid || declared.category() == TypeCategory::Auto || declared.category() == TypeCategory::DeclTypeAuto) {
				declared = constant.type_index;
			}
			if (constant.identity.kind == FlashCpp::NonTypeValueIdentityKind::Integral) {
				argument.setIntegralValue(constant.value, declared);
			} else {
				argument.setValueIdentity(constant.identity);
			}
		};

		for (auto& concrete_arg : concrete_args) {
			if (!concrete_arg.dependent_name.isValid()) {
				continue;
			}

			std::string_view dep_name = StringTable::getStringView(concrete_arg.dependent_name);
			size_t scope_pos = dep_name.rfind("::");
			if (scope_pos == std::string_view::npos) {
				continue;
			}

			StringHandle concrete_base_handle =
				resolveConcreteBaseHandle(dep_name.substr(0, scope_pos));
			if (!concrete_base_handle.isValid()) {
				continue;
			}

			std::string_view member_name = dep_name.substr(scope_pos + 2);
			Token member_token(Token::Type::Identifier, member_name, 0, 0, 0);
			NamespaceHandle member_ns = gNamespaceRegistry.getOrCreateNamespace(
				NamespaceRegistry::GLOBAL_NAMESPACE,
				concrete_base_handle);
			QualifiedIdentifierNode& member_qual_id =
				gChunkedAnyStorage.emplace_back<QualifiedIdentifierNode>(member_ns, member_token);
			ExpressionNode& member_expr =
				gChunkedAnyStorage.emplace_back<ExpressionNode>(member_qual_id);
			if (auto value = tryEvaluateConstantExpression(ASTNode(&member_expr), ConstantEvaluationMode::Speculative)) {
				apply_constant(concrete_arg, *value, value->type_index);
				continue;
			}

			auto concrete_type_it = getTypesByNameMap().find(concrete_base_handle);
			if (concrete_type_it == getTypesByNameMap().end() || concrete_type_it->second == nullptr) {
				continue;
			}

			const TypeInfo* concrete_type_info = concrete_type_it->second;
			if (concrete_type_info->isTemplateInstantiation()) {
				std::string_view base_template_name =
					StringTable::getStringView(concrete_type_info->baseTemplateName());
				if (!base_template_name.empty()) {
					std::vector<TemplateTypeArg> exact_args =
						materializeTemplateArgs(*concrete_type_info, template_params, template_args,
							[this](const ASTNode& expr, std::span<const ASTNode> params, std::span<const TemplateTypeArg> args) {
								return this->evaluateDependentNTTPExpression(expr, params, args);
							});
					auto specialization_ast =
						lookupExactClassSpecializationForReader(*this, base_template_name, exact_args);
					if (!specialization_ast.has_value()) {
						specialization_ast =
							gTemplateRegistry.matchSpecializationPattern(base_template_name, exact_args, *this);
					}
					if (specialization_ast.has_value() && specialization_ast->is<StructDeclarationNode>()) {
						const auto& specialization_struct =
							specialization_ast->as<StructDeclarationNode>();
						for (const auto& static_member_decl : specialization_struct.static_members()) {
							if (StringTable::getStringView(static_member_decl.name) != member_name ||
								!static_member_decl.initializer.has_value()) {
								continue;
							}
							if (auto value = tryEvaluateConstantExpression(*static_member_decl.initializer, ConstantEvaluationMode::Speculative)) {
								apply_constant(concrete_arg, *value, static_member_decl.type_index);
								break;
							}
						}
						if (!concrete_arg.is_dependent) {
							continue;
						}
					}
				}
			}

			const StructTypeInfo* concrete_struct = concrete_type_info->getStructInfo();
			if (!concrete_struct) {
				continue;
			}
			auto [static_member, owner_struct] = concrete_struct->findStaticMemberRecursive(
				StringTable::getOrInternStringHandle(member_name));
			(void)owner_struct;
			if (!static_member || !static_member->initializer.has_value()) {
				continue;
			}
			if (auto value = tryEvaluateConstantExpression(*static_member->initializer, ConstantEvaluationMode::Speculative)) {
				apply_constant(concrete_arg, *value, static_member->type_index);
			}
		}

	}
	template <typename TemplateParamsContainer, typename TemplateArgsContainer>
	std::vector<TemplateTypeArg> materializePlaceholderTemplateArgs(
		const TypeInfo& placeholder_info,
		const TemplateParamsContainer& template_params,
		const TemplateArgsContainer& template_args) {
		std::vector<TemplateTypeArg> concrete_args;
		materializePlaceholderTemplateArgsInto(
			placeholder_info,
			template_params,
			template_args,
			concrete_args);
		return concrete_args;
	}
	template <typename TemplateParamsContainer, typename TemplateArgsContainer, typename ConcreteBaseInstantiator>
	const TypeInfo* materializeDeferredBasePlaceholderIfNeeded(
		const TypeInfo* base_type,
		const TemplateParamsContainer& template_params,
		const TemplateArgsContainer& template_args,
		ConcreteBaseInstantiator&& instantiate_concrete_base) {
		if (base_type == nullptr ||
			!base_type->is_incomplete_instantiation_ ||
			!base_type->isTemplateInstantiation()) {
			return base_type;
		}

		std::vector<TemplateTypeArg> concrete_base_args =
			materializePlaceholderTemplateArgs(*base_type, template_params, template_args);
		std::string_view concrete_base_template_name =
			StringTable::getStringView(base_type->baseTemplateName());
		std::string_view concrete_base_name =
			instantiate_concrete_base(concrete_base_template_name, concrete_base_args);
		auto concrete_base_it = getTypesByNameMap().find(
			StringTable::getOrInternStringHandle(concrete_base_name));
		if (concrete_base_it != getTypesByNameMap().end()) {
			return concrete_base_it->second;
		}

		return base_type;
	}
	std::string_view instantiateAndResolveBaseName(std::string_view base_template_name, std::span<TemplateTypeArg> base_args,
		bool force_eager_instantiation);
	void replayDeferredTemplateBasesForPattern(const StructDeclarationNode& pattern_struct, std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args_for_member_copy, std::span<const TemplateTypeArg> template_args, StructTypeInfo& struct_info);

	// Try the primary deferred-base type-argument materialization path: first
	// substitute template parameters into the type specifier, then materialize any
	// incomplete template-instantiation placeholder through the provided concrete
	// instantiator callback. Returns the resolved TemplateTypeArg when the type
	// became more concrete, or std::nullopt when no authoritative improvement was
	// available and callers should keep their existing fallback behavior. Use this
	// in current-instantiation/deferred-base flows that need full materialization;
	// choose this over tryResolveDeferredBaseTypeArgFromMap(...) when placeholder
	// instantiations may need concrete materialization, and keep the lighter
	// helper for plain substitution-map lookups in pattern/member-chain code.
	template <typename TemplateParamsContainer, typename TemplateArgsContainer, typename ConcreteBaseInstantiator>
	std::optional<TemplateTypeArg> tryMaterializeDeferredBaseTypeArg(
		const TypeSpecifierNode& type_spec,
		const TemplateParamsContainer& template_params,
		const TemplateArgsContainer& template_args,
		ConcreteBaseInstantiator&& instantiate_concrete_base) {
		TypeIndex substituted_type_index =
			substitute_template_parameter(type_spec, template_params, template_args);
		if (substituted_type_index.is_valid()) {
			if (const TypeInfo* substituted_type_info = tryGetTypeInfo(substituted_type_index)) {
				if (const TypeInfo* resolved_type_info = materializeDeferredBasePlaceholderIfNeeded(
						substituted_type_info,
						template_params,
						template_args,
						instantiate_concrete_base)) {
					TypeIndex resolved_type_index =
						resolved_type_info->registeredTypeIndex().withCategory(resolved_type_info->typeEnum());
					// Success means either the placeholder fully materialized, or the
					// rebound type identity changed even if the result is still marked
					// incomplete. In both cases callers learned more than the original
					// TypeSpecifierNode carried and should use the resolved argument.
					if (!resolved_type_info->is_incomplete_instantiation_ ||
						resolved_type_index != type_spec.type_index()) {
						// resolveTypeInfoToTemplateArg preserves the use-site modifiers
						// from type_spec while keeping any newly materialized concrete
						// type identity discovered above.
						return resolveTypeInfoToTemplateArg(*resolved_type_info, type_spec);
					}
				}
			}
		}

		if (!substituted_type_index.is_valid() ||
			substituted_type_index == type_spec.type_index()) {
			return std::nullopt;
		}

		TemplateTypeArg substituted_arg(type_spec);
		substituted_arg.type_index = substituted_type_index;
		return substituted_arg;
	}
	bool isReachableVirtualBaseInitializer(const StructTypeInfo* struct_info, std::string_view candidate_name) const;
	StringHandle resolveAliasBaseInitializerName(
		const StructTypeInfo* struct_info,
		StringHandle candidate_name,
		TypeIndex owner_type_index);
	struct ClassInstantiationResult {
		std::optional<ASTNode> declaration;
		TypeIndex class_type;

		const TypeInfo* typeInfo() const {
			return tryGetTypeInfo(class_type);
		}

		StringHandle name() const {
			if (const TypeInfo* type = typeInfo()) {
				return type->name();
			}
			if (declaration && declaration->is<StructDeclarationNode>()) {
				return declaration->as<StructDeclarationNode>().name();
			}
			return {};
		}
	};
	[[nodiscard]] ClassInstantiationResult try_instantiate_class_template(std::string_view template_name, std::span<const TemplateTypeArg> template_args,
		bool force_eager);
	std::optional<ASTNode> try_instantiate_class_template_body(std::string_view template_name, std::span<const TemplateTypeArg> template_args, bool force_eager,
		bool skip_dependency_worklist, TypeIndex& result_type);
	bool preinstantiate_class_template_dependencies(std::string_view template_name, std::span<const TemplateTypeArg> filled_args);
	std::optional<ASTNode> instantiate_full_specialization(std::string_view template_name, std::span<const TemplateTypeArg> template_args, ASTNode& spec_node,
		TypeIndex& result_type);
	std::optional<ASTNode> try_instantiate_variable_template(
		std::string_view template_name,
		std::span<const TemplateTypeArg> template_args,
		const OuterTemplateBinding* explicit_outer_binding);
	std::optional<OuterTemplateBinding> buildOuterBindingForOwner(StringHandle owner_name);
	std::optional<TemplateTypeArg> materializeDeferredAliasTemplateArg(
		const ASTNode& arg_node,
		const TemplateParameterVector& template_parameters,
		const TemplateParamNameVector& param_names,
		std::span<const TemplateTypeArg> template_args,
		const TemplateParameterNode* target_template_param);
	std::optional<TemplateTypeArg> materializeDeferredAliasTemplateArg(
		const ASTNode& arg_node,
		const TemplateAstNodeVector& template_parameters,
		const TemplateParamNameVector& param_names,
		std::span<const TemplateTypeArg> template_args,
		const TemplateParameterNode* target_template_param);
	std::optional<TemplateArgumentVector> materializeDeferredAliasTemplateArgs(
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> template_args,
		const OuterTemplateBinding* outer_binding);
	StringHandle getDeferredMemberAliasHandle(
		StringHandle member_name,
		std::string_view instantiated_name,
		bool require_owner_qualified);
	std::optional<QualifiedTypeMemberAccess> materializeDeferredAliasMemberTemplateSegment(
		const TemplateAliasNode& alias_node,
		const DeferredAliasMemberTemplateSegment& segment,
		std::span<const TemplateTypeArg> template_args,
		StringHandle owner_qualified_handle);
	const TypeInfo* materializeDeferredAliasMemberTemplateChain(
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> template_args,
		std::string_view instantiated_name);
	StringHandle getAliasTargetNameHandle(const TypeSpecifierNode& alias_target) const;
	std::optional<size_t> findDirectAliasTargetParameterIndex(
		const TemplateAliasNode& alias_node) const;
	std::optional<size_t> findAliasTargetTemplateParamIndex(
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> concrete_args) const;
	std::optional<TemplateTypeArg> tryRebindAliasTargetTemplateArg(
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> concrete_args) const;
	std::optional<TemplateTypeArg> tryRebindAliasTargetTemplateArg(
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> concrete_args,
		std::span<const TemplateParameterNode> substitution_params,
		std::span<const TemplateTypeArg> substitution_args) const;
	TypeSpecifierNode buildDependentDirectAliasTypeSpecifier(
		std::string_view alias_name,
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> template_args,
		std::span<const ASTNode> argument_syntax_nodes,
		const Token& source_token,
		CVQualifier cv_qualifier);
	// Like buildDependentDirectAliasTypeSpecifier, but for any alias template
	// (including deferred `conditional_t`-style aliases). Preserves call-site
	// template arguments on a DependentArgs placeholder so later class-template
	// instantiation can rematerialize the alias.
	TypeSpecifierNode buildDependentAliasTemplateTypeSpecifier(
		std::string_view alias_name,
		const TemplateAliasNode& alias_node,
		std::span<const TemplateTypeArg> template_args,
		std::span<const ASTNode> argument_syntax_nodes,
		const Token& source_token,
		CVQualifier cv_qualifier);
	std::optional<TypeSpecifierNode> tryMaterializeDependentAliasTypeSpecifier(
		const TypeSpecifierNode& type_spec,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	// Substitute template parameters in an expression.
	// substitution_owner: when valid, member aliases of that instantiation are resolved for sizeof/alignof.
	ASTNode substitute_template_params_in_expression(
		const ASTNode& expr,
		const std::unordered_map<TypeIndex, TemplateTypeArg>& type_substitution_map,
		const std::unordered_map<std::string_view, int64_t>& nontype_substitution_map,
		StringHandle substitution_owner);
	// Helper: resolve sizeof(member_alias) for a given substitution owner.
	// Returns a concrete sizeof(resolved_type) node, or nullopt if not found.
	std::optional<ASTNode> tryResolveSizeofMemberAlias(
		StringHandle substitution_owner,
		std::string_view type_name,
		const Token& sizeof_token);
	// Evaluate a dependent NTTP expression (e.g., sizeof(T), alignof(T)) with concrete template arguments.
	// Builds substitution maps, substitutes the expression, then evaluates via ConstExpr::Evaluator.
// Returns the evaluated value and its category, or nullopt if evaluation fails.
	std::optional<TemplateTypeArg> evaluateDependentNTTPExpression(
		const ASTNode& dependent_expr,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	std::optional<TemplateTypeArg> evaluateDependentNTTPExpression(
		const ASTNode& dependent_expr,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		StringHandle substitution_owner);
	std::optional<TemplateTypeArg> evaluateDependentNTTPExpression(
		const ASTNode& dependent_expr,
		std::span<const ASTNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	// Resolve retained function-parameter array bound expressions after
	// substitution. Outer decay has already happened; inner extents become
	// pointee_array_dimensions. Unresolvable or non-positive bounds fail closed.
	void applySubstitutedFunctionParameterArrayBounds(
		DeclarationNode& param_decl,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	template <typename ParamContainer, typename ArgContainer>
	void applySubstitutedFunctionParameterArrayBounds(
		DeclarationNode& param_decl,
		const ParamContainer& template_params,
		const ArgContainer& template_args) {
		TemplateParameterVector typed_params;
		typed_params.reserve(template_params.size());
		for (const auto& param : template_params) {
			if (const TemplateParameterNode* typed = tryGetTemplateParameterNode(param)) {
				typed_params.push_back(*typed);
			}
		}
		applySubstitutedFunctionParameterArrayBounds(
			param_decl,
			std::span<const TemplateParameterNode>(typed_params.data(), typed_params.size()),
			std::span<const TemplateTypeArg>(template_args.data(), template_args.size()));
	}
	ConstraintSatisfaction memberFunctionTemplateConstraintState(const TemplateFunctionDeclarationNode& declaration,
		const OuterTemplateBinding* outer_binding, const TemplateArgumentVector& arguments);
	std::optional<ASTNode> try_instantiate_member_function_template(std::string_view struct_name, std::string_view member_name,
		std::span<const TypeSpecifierNode> arg_types, std::optional<ValueCategory> receiver_value_category, bool* is_ambiguous);
	std::optional<ASTNode> try_instantiate_member_function_template_explicit(std::string_view struct_name, std::string_view member_name,
		std::span<const TemplateTypeArg> template_type_args, std::optional<ValueCategory> receiver_value_category);
	std::optional<ASTNode> try_instantiate_member_function_template_explicit_candidate(std::string_view struct_name, std::string_view member_name,
		std::span<const TemplateTypeArg> template_type_args, FunctionTemplateInstantiation instantiation,
		const TemplateFunctionDeclarationNode* selected_template,
		std::optional<ValueCategory> receiver_value_category);
		// Core logic shared by both try_instantiate_member_function_template and _explicit.
		// Given a resolved template node and template arguments, performs type substitution,
		// body parsing, scope management, and AST registration.
	std::optional<ASTNode> instantiate_member_function_template_core(
		std::string_view struct_name, std::string_view member_name,
		StringHandle requested_qualified_name,
		StringHandle qualified_name,
		const ASTNode& template_node,
		std::span<const TemplateTypeArg> template_args,
		const FlashCpp::TemplateInstantiationKey& key,
		std::span<const TypeSpecifierNode> call_arg_types,
		bool materialize_body);
	bool buildSubstitutionForPackElement(
		StringHandle pack_param_name,
		size_t pack_element_offset,
		const std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_pack_names,
		std::span<const TemplateParameterNode> template_params,
		std::span<const size_t> template_param_arg_starts,
		std::span<const size_t> template_param_arg_counts,
		std::span<const TemplateTypeArg> template_args,
		TemplateAstNodeVector& subst_params,
		TemplateArgumentVector& subst_args);
	ASTNode buildMaterializedParamType(
		const TypeSpecifierNode& original_param_type,
		const TemplateAstNodeVector& materialized_template_params,
		const TemplateArgumentVector& materialized_template_args);
	bool enqueuePendingSemanticRoot(const ASTNode& node) {
		if (!node.has_value()) {
			return false;
		}

		const void* root_key = node.raw_pointer();
		if (!root_key) {
			return false;
		}

		if (pending_semantic_root_keys_.find(root_key) != pending_semantic_root_keys_.end()) {
			return false;
		}

		pending_semantic_roots_.push_back(node);
		try {
			const auto [_, inserted] = pending_semantic_root_keys_.insert(root_key);
			if (!inserted) {
				pending_semantic_roots_.pop_back();
				return false;
			}
		} catch (...) {
			pending_semantic_roots_.pop_back();
			throw;
		}
		return true;
	}
	// Returns true when the current instantiation mode permits committing artifacts.
	// "Artifacts" are any globally-visible side effects produced during instantiation:
	//   - type-map commits (getTypesByNameMap() insertions)
	//   - symbol-table entries (gSymbolTable insertions)
	//   - AST registration (registerLateMaterializedTopLevelNode calls)
	//   - lazy-member side-effect callbacks
	// In ShapeOnly mode all of these must be suppressed so that repeated shape probes
	// remain idempotent and do not pollute the global compiler state.
	bool shouldCommitTemplateInstantiationArtifacts() const {
		return template_instantiation_mode_ != TemplateInstantiationMode::ShapeOnly;
	}
	StructEntityParticipation currentStructEntityParticipation(bool is_nested) const {
		switch (template_instantiation_mode_) {
		case TemplateInstantiationMode::HardUse:
			return is_nested
				? StructEntityParticipation::NestedProgramEntity
				: StructEntityParticipation::ProgramEntity;
		case TemplateInstantiationMode::SoftProbe:
		case TemplateInstantiationMode::HardUseCandidateProbe:
			return StructEntityParticipation::LookupProbe;
		case TemplateInstantiationMode::ShapeOnly:
			return StructEntityParticipation::ShapeOnly;
		}
		throw InternalError("Unhandled template instantiation mode for struct participation");
	}
	void promoteCachedClassTemplateInstantiationForCurrentUse(TypeIndex class_type, const ASTNode* cached_node);
	struct ClassTemplateReuseTrace {
		std::string_view complete_layout;
		std::string_view upgrade_shape_only;
		std::string_view reuse;
	};
	struct ClassTemplateFlatCacheResult {
		bool reusable = false;
		bool return_declaration = false;
		std::optional<ASTNode> declaration;
	};
	ClassTemplateFlatCacheResult reuseFlatCachedClassTemplateInstantiation(const FlashCpp::TemplateInstantiationKey& cache_key,
		bool current_wants_full, TypeIndex& class_result_type, std::string_view template_name, size_t argument_count,
		std::string_view hit_label, bool log_shape_only_reentry);
	bool reuseExistingClassTemplateInstantiation(StringHandle instantiated_name, StringHandle alias_source_name,
		const ClassInstantiationCache& cache, bool current_wants_full,
		TypeIndex& class_result_type, const ClassTemplateReuseTrace& trace);
	bool isHardUseLikeInstantiationMode() const;
	bool isTemplateInstantiationFailureProbeMode() const;
	TemplateSubstitutionFailurePolicy currentTemplateSubstitutionFailurePolicy() const;
	std::optional<ASTNode> failTemplateInstantiation(
		std::string_view reason,
		const FlashCpp::TemplateInstantiationKey* key,
		std::optional<uintptr_t> overload_id);
	// A hard template-instantiation failure that names its rejected rule with a
	// stable DiagnosticId. Probe modes stay soft and return nullopt; a
	// force-eager caller always reports. Used by the out-of-line member/template
	// attachment choke points, which previously threw an unlocated CompileError.
	std::optional<ASTNode> failTemplateInstantiationDiagnosed(
		DiagnosticId id,
		const Token& token,
		bool force_eager,
		std::string_view reason,
		const FlashCpp::TemplateInstantiationKey* key,
		std::optional<uintptr_t> overload_id);
	// Select the instantiation mode to use for a nested instantiation triggered from
	// the current context.
	//
	// ShapeOnly is STICKY: once the outer instantiation is in ShapeOnly mode, every
	// nested instantiation it triggers must also stay in ShapeOnly mode, regardless of
	// the outer_sfinae_context flag.  This ensures that an entire shape-probe subtree
	// (e.g. default-template-argument parsing) never commits artifacts to global state.
	//
	// Outside of ShapeOnly mode, the mode is determined by the caller's SFINAE context:
	// outer_sfinae_context == true  → SoftProbe (soft substitution failures)
	// outer_sfinae_context == false → HardUse (full commit)
	TemplateInstantiationMode selectTemplateInstantiationMode(bool outer_sfinae_context) const {
		if (template_instantiation_mode_ == TemplateInstantiationMode::ShapeOnly) {
			return TemplateInstantiationMode::ShapeOnly;
		}
		if (outer_sfinae_context) {
			return TemplateInstantiationMode::SoftProbe;
		}
		return TemplateInstantiationMode::HardUse;
	}
	TemplateInstantiationMode selectTemplateCandidateProbeMode() const {
		if (template_instantiation_mode_ == TemplateInstantiationMode::ShapeOnly) {
			return TemplateInstantiationMode::ShapeOnly;
		}
		if (template_instantiation_mode_ == TemplateInstantiationMode::SoftProbe) {
			return TemplateInstantiationMode::SoftProbe;
		}
		return TemplateInstantiationMode::HardUseCandidateProbe;
	}
	std::optional<ASTNode> lookupLateMaterializedOwningStructRoot(StringHandle struct_name) const {
		std::string_view struct_name_view = StringTable::getStringView(struct_name);
		if (struct_name_view.empty()) {
			return std::nullopt;
		}

		const auto as_struct_root = [](const std::optional<ASTNode>& symbol) -> std::optional<ASTNode> {
			if (symbol.has_value() && symbol->is<StructDeclarationNode>()) {
				return symbol;
			}
			return std::nullopt;
		};

		const auto find_nested_struct = [](const ASTNode& root,
											 std::span<const std::string_view> components,
											 size_t start_index) -> std::optional<ASTNode> {
			ASTNode current = root;
			for (size_t i = start_index; i < components.size(); ++i) {
				if (!current.is<StructDeclarationNode>()) {
					return std::nullopt;
				}

				std::optional<ASTNode> next_nested;
				const auto& struct_decl = current.as<StructDeclarationNode>();
				StringHandle nested_name_handle = StringTable::getOrInternStringHandle(components[i]);
				for (const ASTNode& nested_node : struct_decl.nested_classes()) {
					if (!nested_node.is<StructDeclarationNode>()) {
						continue;
					}

					if (nested_node.as<StructDeclarationNode>().name() == nested_name_handle) {
						next_nested = nested_node;
						break;
					}
				}

				if (!next_nested.has_value()) {
					return std::nullopt;
				}

				current = *next_nested;
			}

			return current;
		};

		const std::vector<std::string_view> components = splitQualifiedNamespace(struct_name_view);
		if (components.empty()) {
			return std::nullopt;
		}

		for (size_t namespace_component_count = components.size() - 1;;) {
			NamespaceHandle namespace_handle = NamespaceRegistry::GLOBAL_NAMESPACE;
			bool namespace_path_valid = true;
			for (size_t i = 0; i < namespace_component_count; ++i) {
				namespace_handle = gNamespaceRegistry.lookupNamespace(
					namespace_handle,
					StringTable::getOrInternStringHandle(components[i]));
				if (!namespace_handle.isValid()) {
					namespace_path_valid = false;
					break;
				}
			}

			if (namespace_path_valid && namespace_component_count < components.size()) {
				if (auto root_symbol = as_struct_root(
						gSymbolTable.lookup_qualified(namespace_handle, components[namespace_component_count]));
					root_symbol.has_value()) {
					if (namespace_component_count + 1 == components.size()) {
						return root_symbol;
					}

					if (auto nested_symbol = find_nested_struct(
							*root_symbol,
							components,
							namespace_component_count + 1);
						nested_symbol.has_value()) {
						return nested_symbol;
					}
				}
			}

			if (namespace_component_count == 0) {
				break;
			}
			--namespace_component_count;
		}

		StringHandle root_name_handle = StringTable::getOrInternStringHandle(components[0]);
		for (const ASTNode& root_node : ast_nodes_) {
			if (!root_node.is<StructDeclarationNode>()) {
				continue;
			}
			if (root_node.as<StructDeclarationNode>().name() != root_name_handle) {
				continue;
			}
			if (components.size() == 1) {
				return root_node;
			}
			if (auto nested_symbol = find_nested_struct(root_node, components, 1);
				nested_symbol.has_value()) {
				return nested_symbol;
			}
		}

		return std::nullopt;
	}

public:
	// ====================================================================
	// Late Materialization Lifecycle Contract (Phase 3)
	// ====================================================================
	//
	// When template instantiation creates a new AST root (class, function,
	// variable, etc.), it must flow through the following lifecycle:
	//
	//   1. **Materialize** - Create the AST node via emplace_node<T> or similar.
	//   2. **Register** - Call registerLateMaterializedTopLevelNode() to:
	//      - Add the node to ast_nodes_ (so codegen can find it)
	//      - Enqueue it in pending_semantic_roots_ (so sema can normalize it)
	//   3. **Normalize** - Call normalizePendingSemanticRoots() to:
	//      - Let SemanticAnalysis process all pending roots
	//      - Resolve forward declarations, auto types, etc.
	//
	// **Single-Node Instantiation** (immediate lookup needs normalized result):
	//   Call `registerAndNormalizeLateMaterializedTopLevelNode(node)` which
	//   combines registration and normalization in one step.
	//
	// **Batched Instantiation** (multiple members of same class):
	//   Call `registerLateMaterializedTopLevelNode(node)` for each member,
	//   then call `normalizePendingSemanticRoots()` once at the
	//   end. This is more efficient than normalizing after each node.
	//
	// **Callers of parser materialization helpers** (from codegen/constexpr):
	//   If the helper returns a newly-instantiated node but doesn't normalize,
	//   the caller must call the appropriate normalize function:
	//   - Parser callers: normalizePendingSemanticRoots()
	//   - AstToIr callers: normalizePendingSemanticRoots()
	//   - ConstExpr callers: context.normalizePendingSemanticRoots()
	//
	// This contract ensures that late-materialized templates are normalized
	// consistently, regardless of whether they were triggered by parser
	// lookup, constexpr evaluation, or codegen-side lazy generation.

	// Resolve a qualified member class-template-id to its published pattern by
	// identity: the owner chain resolves to a class EntityId (the owner
	// spelling is a type-system lookup key only), the member name plus the
	// class-owned OwnerId find the TemplateDeclId, and the anchored pattern
	// node under that id is returned. Fail-closed: every miss returns nullopt
	// and the caller falls back to the registry lookup.
	std::optional<ASTNode> findClassTemplatePatternByIdentityChain(
		std::string_view template_name);

	// Resolve a spelled class-template name to its primary pattern node for
	// type-id parsing and Spec stamping. Qualified member class-template
	// spellings resolve through identity first (published EntityId chain to
	// TemplateDeclId), so no owner-chain registry alias key is consulted; the
	// registry lookup remains the fail-closed fallback for namespace/global
	// primaries and forms identity cannot answer yet.
	std::optional<ASTNode> findClassTemplatePatternBySpelling(
		std::string_view template_name);

	// Resolve a qualified member alias-template-id to its published alias
	// node by identity: the owner chain resolves to a class EntityId (the
	// owner spelling is a type-system lookup key only), the member name plus
	// the class-owned OwnerId find the TemplateDeclId, and the anchored alias
	// node under that id is returned. Fail-closed: every miss returns nullopt
	// and the caller falls back to the registry lookup.
	std::optional<ASTNode> findAliasTemplateByIdentityChain(
		std::string_view alias_template_name);

	// Resolve a spelled alias-template name to its TemplateAliasNode for
	// type-id parsing and materialization. Qualified member alias-template
	// spellings resolve through identity first, including instantiated-owner
	// chains whose specialization TypeInfo injects the primary pattern; the
	// registry alias lookup remains the fail-closed fallback for
	// namespace/global aliases and forms identity cannot answer yet (dependent
	// families, alias partial specializations).
	std::optional<ASTNode> findAliasTemplateBySpelling(
		std::string_view alias_template_name);

	// Resolve the owner chain of a qualified member template spelling to the
	// class-owned OwnerId of its published class EntityId. The owner spelling
	// is a type-system lookup key only; every miss returns nullopt and
	// callers fall back to the registry lookup fail-closed. Shared by the
	// class-, alias-, and variable-template identity chains and the
	// instance-key stems.
	std::optional<OwnerId> resolveOwnerChainClassOwner(std::string_view owner_chain);

	// Resolve a qualified member variable-template-id to its published node
	// by identity: the owner chain resolves to a class EntityId (the owner
	// spelling is a type-system lookup key only), the member name plus the
	// class-owned OwnerId find the TemplateDeclId, and the anchored variable
	// node under that id is returned. Fail-closed: every miss returns nullopt
	// and the caller falls back to the registry lookup.
	std::optional<ASTNode> findVariableTemplateByIdentityChain(
		std::string_view variable_template_name);

	// Resolve a spelled variable-template name to its
	// TemplateVariableDeclarationNode for instantiation and gating. Qualified
	// member variable-template spellings resolve through identity first,
	// including instantiated-owner chains whose specialization TypeInfo
	// injects the primary pattern; the registry variable lookup remains the
	// fail-closed fallback for namespace/global variable templates and forms
	// identity cannot answer yet (partial specializations, dependent
	// families).
	std::optional<ASTNode> findVariableTemplateBySpelling(
		std::string_view variable_template_name);

	// Shared `<` / dependent-member gate resolution: identity-first full
	// spelling, then simple-name registry fallback (when simple_member_name
	// is non-empty). Preferring the qualified spelling matters when the
	// returned pattern drives parameter-aware argument parsing — unqualified
	// names can collide across owners. `lookupTemplate` may yield class or
	// function templates; both count as known for `<` disambiguation.
	// Variable/alias probes stay fail-closed (InternalError on kind mismatch).
	// Callers that need parameters branch on Class/Alias and `.as<>()`;
	// Function falls through to generic argument parsing.
	enum class KnownMemberTemplateKind : std::uint8_t {
		Class,
		Variable,
		Alias,
		Function,
	};
	struct KnownMemberTemplate {
		KnownMemberTemplateKind kind = KnownMemberTemplateKind::Class;
		ASTNode pattern;
	};
	std::optional<KnownMemberTemplate> findKnownQualifiedMemberTemplate(
		std::string_view qualified_name,
		std::string_view simple_member_name);
	// True when a qualified member template is published under the owner's
	// canonical OwnerId, either directly or through a published base class.
	// Layout completeness is irrelevant; an unresolvable owner or an ambiguous
	// base declaration stays unpublished so the caller keeps the lookup deferred.
	bool hasPublishedQualifiedMemberTemplate(std::string_view qualified_name);

	// Shared Spec-stamping choke point: resolve the spelled primary template
	// name to its published pattern node, or null when the name is invalid,
	// unresolvable, or not a published class template (fail-closed).
	const TemplateClassDeclarationNode* findPrimaryClassTemplateForStamping(
		StringHandle primary_template_name);

	// Resolve the primary that owns a specialization from its published
	// qualified identity. The unqualified spelling collides across namespaces and
	// must not key the context-owned specialization identity registry.
	const TemplateClassDeclarationNode* findPrimaryForSpecializationIdentity(
		QualifiedIdentifier qi);

	// ====================================================================

	/// Append a user-written (non-instantiated) top-level AST node. Maintains
	/// the parallel `ast_node_is_instantiated_` vector in lockstep. Callers
	/// that currently use `ast_nodes_.push_back(...)` during initial parsing
	/// should migrate to this helper.
	void appendUserNode(const ASTNode& node) {
		assertTopLevelNodeTrackingSynchronized();
		ast_node_is_instantiated_.push_back(0);
		try {
			ast_nodes_.push_back(node);
		} catch (...) {
			ast_node_is_instantiated_.pop_back();
			throw;
		}
	}

	/// Erase the top-level AST node at `index`, keeping the parallel
	/// instantiation-tag vector in sync. Used by token-save rollback.
	void eraseTopLevelNodeAt(size_t index) {
		requireTopLevelRootEraseSupported(index);
		assertTopLevelNodeTrackingSynchronized();
		if (index >= ast_nodes_.size()) {
			return;
		}
		if (const void* key = ast_nodes_[index].raw_pointer()) {
			instantiated_node_keys_.erase(key);
		}
		ast_nodes_.erase(ast_nodes_.begin() + static_cast<std::ptrdiff_t>(index));
		if (index < ast_node_is_instantiated_.size()) {
			ast_node_is_instantiated_.erase(
				ast_node_is_instantiated_.begin() + static_cast<std::ptrdiff_t>(index));
		}
	}

	/// Register a late-materialized AST node for codegen and sema processing.
	/// Does NOT normalize immediately - use for batched registration.
	/// After batched registration, call normalizePendingSemanticRoots().
	///
	/// Idempotent: if `node` has already been registered as a late-materialized
	/// top-level node (same ASTNode::raw_pointer()), this is a no-op. Multiple
	/// instantiation paths (partial-spec success, primary-template success,
	/// base-class helper recursion) may reach the same freshly-created struct;
	/// silently double-pushing would produce LNK2005 at codegen time.
	void registerLateMaterializedTopLevelNode(const ASTNode& node) {
		assertTopLevelNodeTrackingSynchronized();
		validateLateMaterializedTopLevelNode(node);
		const void* key = node.raw_pointer();
		if (key != nullptr && instantiated_node_keys_.find(key) != instantiated_node_keys_.end()) {
			// Still make sure sema sees it (enqueuePendingSemanticRoot is
			// itself dedup'd, so this is safe).
			enqueuePendingSemanticRoot(node);
			return;
		}
		ast_nodes_.push_back(node);
		try {
			ast_node_is_instantiated_.push_back(1);
		} catch (...) {
			ast_nodes_.pop_back();
			throw;
		}
		bool inserted_key = false;
		try {
			if (key != nullptr) {
				const auto [_, inserted] = instantiated_node_keys_.insert(key);
				if (!inserted) {
					ast_node_is_instantiated_.pop_back();
					ast_nodes_.pop_back();
					enqueuePendingSemanticRoot(node);
					return;
				}
				inserted_key = true;
			}
			enqueuePendingSemanticRoot(node);
		} catch (...) {
			if (inserted_key) {
				instantiated_node_keys_.erase(key);
			}
			ast_node_is_instantiated_.pop_back();
			ast_nodes_.pop_back();
			throw;
		}
	}

	/// Register a late-materialized AST node at the front of the node list.
	/// Does NOT normalize immediately - use for dependencies that must be processed first.
	/// Idempotent by raw_pointer() identity (see registerLateMaterializedTopLevelNode).
	void registerLateMaterializedTopLevelNodeFront(const ASTNode& node) {
		assertTopLevelNodeTrackingSynchronized();
		validateLateMaterializedTopLevelNode(node);
		if (frontendPublicationTransactionOpen()) {
			bool inserted_key = false;
			const void* key = node.raw_pointer();
			if (key != nullptr) {
				const auto [_, inserted] = instantiated_node_keys_.insert(key);
				if (!inserted) {
					enqueuePendingSemanticRoot(node);
					return;
				}
				inserted_key = true;
			}
			FrontendPublicationCheckpoint& checkpoint = frontend_publication_checkpoints_.back();
			const size_t deferred_count_before = checkpoint.deferred_front_roots.size();
			try {
				checkpoint.deferred_front_roots.push_back(node);
				enqueuePendingSemanticRoot(node);
			} catch (...) {
				if (checkpoint.deferred_front_roots.size() > deferred_count_before) {
					checkpoint.deferred_front_roots.pop_back();
				}
				if (inserted_key) {
					instantiated_node_keys_.erase(key);
				}
				throw;
			}
			return;
		}
		if (const void* key = node.raw_pointer()) {
			auto [_, inserted] = instantiated_node_keys_.insert(key);
			if (!inserted) {
				enqueuePendingSemanticRoot(node);
				return;
			}
		}
		ast_nodes_.insert(ast_nodes_.begin(), node);
		ast_node_is_instantiated_.insert(ast_node_is_instantiated_.begin(), 1);
		enqueuePendingSemanticRoot(node);
	}

	/// Register AND normalize a single late-materialized AST node.
	/// Use this when the node must be immediately visible to subsequent lookups.
	/// This is the preferred entry point for single-node instantiation.
	void registerAndNormalizeLateMaterializedTopLevelNode(const ASTNode& node) {
		registerLateMaterializedTopLevelNode(node);
		normalizePendingSemanticRoots();
	}

	/// Register AND normalize a single late-materialized AST node at the front.
	/// Use for dependencies that must be processed first and immediately visible.
	void registerAndNormalizeLateMaterializedTopLevelNodeFront(const ASTNode& node) {
		registerLateMaterializedTopLevelNodeFront(node);
		normalizePendingSemanticRoots();
	}

private:
	void requireNoOpenFrontendPublicationTransaction(std::string_view operation) const;
	void requireTopLevelRootEraseSupported(size_t index) const;
	bool frontendPublicationTransactionOpen() const;
	void journalDrainedPendingRoots(const std::vector<ASTNode>& roots) {
		if (roots.empty() || frontend_publication_checkpoints_.empty()) {
			return;
		}
		std::vector<ASTNode>& drained = frontend_publication_checkpoints_.back().drained_pending_roots;
		drained.insert(drained.end(), roots.begin(), roots.end());
	}

	void assertTopLevelNodeTrackingSynchronized() const {
		if (ast_nodes_.size() != ast_node_is_instantiated_.size()) {
			throw InternalError("AST top-level node tracking vectors are out of sync");
		}
	}

	void validateLateMaterializedTopLevelNode(const ASTNode& node) const {
		if (!node.has_value()) {
			throw InternalError("Cannot register an empty late-materialized AST root");
		}

		const auto rejectParserOwnedRoot = [](AstOwnershipPhase phase) {
			return phase == AstOwnershipPhase::ParserPattern ||
				phase == AstOwnershipPhase::ParserDeferredBody;
		};
		if (node.is<FunctionDeclarationNode>() &&
			rejectParserOwnedRoot(node.as<FunctionDeclarationNode>().ownership_phase())) {
			throw InternalError("Parser-owned function root entered late-materialization registration");
		}
		if (node.is<ConstructorDeclarationNode>() &&
			rejectParserOwnedRoot(node.as<ConstructorDeclarationNode>().ownership_phase())) {
			throw InternalError("Parser-owned constructor root entered late-materialization registration");
		}
		if (node.is<DestructorDeclarationNode>() &&
			rejectParserOwnedRoot(node.as<DestructorDeclarationNode>().ownership_phase())) {
			throw InternalError("Parser-owned destructor root entered late-materialization registration");
		}
		// Shape-only and forward class-template instantiations are registered so
		// their stable identity can be upgraded later. Their parser-owned phase
		// keeps the boundary checker and sema from consuming them prematurely.
	}

public:
	void registerLateMaterializedOwningStructRoot(StringHandle struct_name) {
		if (!struct_name.isValid()) {
			return;
		}

		if (auto symbol = lookupLateMaterializedOwningStructRoot(struct_name); symbol.has_value()) {
			enqueuePendingSemanticRoot(*symbol);
		}
	}
	std::optional<ASTNode> instantiateLazyMemberFunction(const LazyMemberFunctionInfo& lazy_info, bool materialize_body);  // NEW: Instantiate lazy member function on-demand
	std::optional<ASTNode> instantiateLazyMemberIfNeeded(const LazyMemberKey& member_key);
	std::optional<ASTNode> try_instantiate_constructor_template(StringHandle instantiated_struct_name, const ConstructorDeclarationNode& ctor_decl, std::span<const TypeSpecifierNode> arg_types, bool materialize_body);
	const ConstructorDeclarationNode* materializeMatchingConstructorTemplate(
		StringHandle instantiated_struct_name,
		const StructTypeInfo& struct_info,
		std::span<const TypeSpecifierNode> arg_types,
		const ConstructorDeclarationNode* preferred_ctor,
		bool& is_ambiguous);
	bool instantiateLazyStaticMember(StringHandle instantiated_class_name, StringHandle member_name);  // NEW: Instantiate lazy static member on-demand
private:
	bool instantiateLazyClassToPhase(StringHandle instantiated_name, ClassInstantiationPhase target_phase);	// Phase 2: Instantiate lazy class to specified phase
	std::optional<TypeIndex> evaluateLazyTypeAlias(StringHandle instantiated_class_name, StringHandle member_name);	// Phase 3: Evaluate lazy type alias on-demand
	std::optional<TypeIndex> instantiateLazyNestedType(StringHandle parent_class_name, StringHandle nested_type_name);  // Phase 4: Instantiate lazy nested type on-demand
	struct AliasTemplateMaterializationResult {
		std::string_view instantiated_name{};
		const TypeInfo* resolved_type_info = nullptr;
		std::optional<TypeSpecifierNode> resolved_type_specifier;
		std::optional<ASTNode> instantiated_struct_node{};  // Set when try_instantiate_class_template returns a StructDeclarationNode
		bool hasTarget() const { return resolved_type_specifier.has_value() || resolved_type_info != nullptr || !instantiated_name.empty(); }
		StringHandle canonicalNameHandle() const {
			if (resolved_type_info != nullptr &&
				resolved_type_info->name().isValid()) {
				return resolved_type_info->name();
			}
			if (!instantiated_name.empty()) {
				return StringTable::getOrInternStringHandle(instantiated_name);
			}
			return StringHandle{};
		}
		std::string_view canonicalName() const {
			StringHandle canonical_name = canonicalNameHandle();
			return canonical_name.isValid()
				? StringTable::getStringView(canonical_name)
				: std::string_view{};
		}
	};
	struct ResolvedQualifiedOwner {
		std::string_view requested_name{};
		std::string_view lookup_name{};
		const TypeInfo* type_info = nullptr;
		bool resolved_from_current_context = false;
		bool resolved_as_nested_owner_extension = false;

		StringHandle lookupNameHandle() const {
			if (type_info != nullptr &&
				type_info->name().isValid()) {
				return type_info->name();
			}
			if (!lookup_name.empty()) {
				return StringTable::getOrInternStringHandle(lookup_name);
			}
			return StringHandle{};
		}
	};
	// The legacy type-map and instantiation cache still need a spelling key.
	// A class-template owner is relevant when deciding whether that key can use
	// raw, unfilled arguments.
	bool hasTemplatedClassOwner(std::string_view template_name);
	std::string_view getClassTemplateInstanceKeyStem(std::string_view template_name);
	std::string_view getVariableTemplateInstanceKeyStem(std::string_view template_name);
	std::string_view get_instantiated_class_name(std::string_view template_name, std::span<const TemplateTypeArg> template_args);	 // NEW: Get mangled name for instantiated class
	// Non-authoritative label for a namespace-owned full specialization. The
	// qualified primary spelling keeps same-spelled, same-argument
	// specializations in distinct namespaces from sharing a generated name;
	// canonical identity still decides every lookup.
	std::string_view get_namespace_qualified_specialization_name(StringHandle qualified_primary_name, std::span<const TemplateTypeArg> template_args);
	std::string_view instantiate_and_register_base_template(std::string_view& base_class_name, std::span<const TemplateTypeArg> template_args);  // Helper: Instantiate base class template and add to AST
	AliasTemplateMaterializationResult materializeTemplateInstantiationForLookup(
		std::string_view template_name,
		std::span<const TemplateTypeArg> template_args);
	AliasTemplateMaterializationResult materializePublishedTemplateInstantiationForLookup(
		std::string_view template_name,
		TemplateDeclId published_primary,
		std::span<const TemplateTypeArg> template_args);
	AliasTemplateMaterializationResult materializeCanonicalOwnerTypeForLookup(
		const TypeInfo& owner_type_info,
		std::span<const TemplateTypeArg> owner_template_args);
	AliasTemplateMaterializationResult materializeCanonicalOwnerTypeForLookup(
		const TemplateTypeArg& owner_type_arg);
	AliasTemplateMaterializationResult resolveCanonicalInstantiatedOwnerForLookup(
		std::string_view owner_name);
	AliasTemplateMaterializationResult resolveCanonicalInstantiatedOwnerForLookup(
		std::string_view owner_name,
		std::span<const TemplateTypeArg> owner_template_args);
	OuterTemplateBinding buildAccumulatedOuterTemplateBinding(
		const TypeInfo* owner_type_info,
		const OuterTemplateBinding* inherited_binding,
		StringHandle fallback_binding_lookup_name);
	// Populate empty caller-owned storage to avoid a large binding temporary on recursive lookup paths.
	void buildAccumulatedOuterTemplateBindingInto(const TypeInfo* owner_type_info, const OuterTemplateBinding* inherited_binding,
		StringHandle fallback_binding_lookup_name, OuterTemplateBinding& binding);
	std::optional<ASTNode> instantiateLazyMemberForCanonicalOwner(
		std::string_view& owner_name,
		std::string_view member_name,
		std::span<const TemplateTypeArg> owner_template_args);
	AliasTemplateMaterializationResult materializePrimaryTemplateOwnerForLookup(
		std::string_view primary_template_name,
		std::string_view fallback_template_name,
		std::span<const TemplateTypeArg> template_args);
	AliasTemplateMaterializationResult materializePrimaryTemplateOwnerForConstructorLookup(
		std::string_view primary_template_name,
		std::string_view fallback_template_name,
		std::span<const TemplateTypeArg> template_args);
	std::optional<AliasTemplateMaterializationResult> tryResolveQualifiedTypeOwnerFromCurrentContext(
		std::string_view owner_name);
	ResolvedQualifiedOwner resolveQualifiedOwnerForLookup(
		std::string_view owner_name);
	ParseResult parseMaterializedTemplateFunctionalCast(
		const AliasTemplateMaterializationResult& materialized_owner,
		const Token& source_token);
	const TypeInfo* materializeInstantiatedMemberAliasTarget(
		const TypeSpecifierNode& alias_type_spec,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	// Rewrite a dependent-member alias target whose record still spells the
	// alias body's own parameter names (e.g. `remove_cv<T>::type` captured when
	// the alias was declared) into a cloned placeholder that spells the
	// use-site arguments (e.g. `remove_cv<Ty>::type`) so later instantiation-
	// time substitution can resolve it through the active environment.
	// Returns nullopt when nothing rebinds or the target is not a
	// dependent-member placeholder.
	std::optional<TypeSpecifierNode> rewriteDependentMemberTypeSpellings(
		const TypeSpecifierNode& dependent_type_spec,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		const Token& result_token,
		CVQualifier cv_qualifier);
	// Materialize a class-member typedef/alias whose pattern is an alias-template
	// specialization (e.g. `using Selected = conditional_t<Trait_v<T>, A, B>`).
	// Evaluates dependent NTTP arguments against the active class-template
	// substitution before selecting the alias target.
	const TypeInfo* tryMaterializeMemberAliasTemplateSpecialization(
		const TypeSpecifierNode& alias_type_spec,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		const StructTypeInfo* instantiated_struct_info);
	// Fold `Owner$hash::static_member` dependent NTTP markers against the
	// active class-template substitution (e.g. `IsSimpleAlloc$...::value`).
	std::optional<TemplateTypeArg> tryFoldDependentQualifiedStaticMemberNTTP(
		StringHandle dependent_name,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	std::optional<TemplateTypeArg> tryFoldDependentQualifiedStaticMemberNTTPFromExpression(
		const ExpressionNode& expression,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		bool require_owner_type_argument);
	AliasTemplateMaterializationResult materializeAliasTemplateInstantiation(
		std::string_view alias_template_name,
		std::span<const TemplateTypeArg> template_args);
	AliasTemplateMaterializationResult materializeAliasTemplateInstantiation(
		std::string_view alias_template_name,
		std::span<const TemplateTypeArg> template_args,
		const ASTNode* resolved_alias_pattern);
	void normalizeDependentNonTypeTemplateArgs(
		std::span<const TemplateParameterNode> template_parameters,
		std::vector<TemplateTypeArg>& template_args);
	void normalizeDependentNonTypeTemplateArgs(
		std::span<const TemplateParameterNode> template_parameters,
		TemplateArgumentVector& template_args);
	void normalizeDependentNonTypeTemplateArgs(
		const TemplateAstNodeVector& template_parameters,
		std::vector<TemplateTypeArg>& template_args);
	void normalizeDependentNonTypeTemplateArgs(
		const TemplateAstNodeVector& template_parameters,
		TemplateArgumentVector& template_args);
	bool resolveAliasTemplateInstantiation(
		TypeSpecifierNode& type_spec,
		std::string_view alias_template_name,
		std::span<const TemplateTypeArg> template_args);
	bool resolveAliasTemplateInstantiation(TypeSpecifierNode& type_spec);
	// Shared alias-target capture helper: parses the template-id that forms the
	// right-hand side of an alias declaration from the current token position.
	// Skips leading cv-qualifiers, optional `typename`, and an optional global
	// `::` prefix, then parses a possibly-qualified identifier followed by any
	// `<template-args>`. Populates `out_args` with the parsed argument nodes,
	// `out_concrete_args` with the evaluated `TemplateTypeArg` values, and sets
	// `out_has_template_args` to true when a `<...>` argument list was present
	// (even if empty). Returns an interned handle for the parsed name (invalid
	// handle if no identifier is found). Does NOT restore the token position;
	// callers must save/restore if needed.
	StringHandle parseRawAliasTargetTemplateId(
		std::vector<ASTNode>& out_args,
		std::vector<TemplateTypeArg>& out_concrete_args,
		bool& out_has_template_args);
	StringHandle parseRawAliasTargetTemplateId(std::vector<ASTNode>& out_args, bool& out_has_template_args);

	// After consuming a class-name identifier for a pointer-to-member owner,
	// consume an optional class-template specialization (`Class<Args>`).
	struct MemberPointerOwnerParse {
		StringHandle spelling;
		std::optional<ASTNode> specialization_node;
		// Class owner TypeId for a template-id or decltype-specifier owner.
		TypeId specialization_type_id{};
		Token owner_token{};
	};
	MemberPointerOwnerParse parseMemberPointerOwnerAfterName(Token class_name_token);

	// One nested-name-specifier component: `name`, `name<template-args>`, or a
	// `decltype-specifier` followed by `::`. `has_template_keyword` records an
	// explicit `::template` disambiguator. Template arguments are kept in parsed
	// form so callers can materialize a class-template owner without re-reading
	// the token stream.
	// Whether the shared nested-name-specifier parse retains the parsed
	// template-argument syntax nodes. Only the member-pointer owner hook
	// consumes them; every other caller skips the transient vector allocation.
	enum class NestedNameSyntaxNodes : uint8_t {
		Skip = 0,
		Collect = 1,
	};

	struct NestedNameSpecifierSegment {
		Token identifier{};
		StringHandle name{};
		TemplateArgumentVector template_arguments;
		// Type-syntax nodes parsed for `template_arguments`; the owner hook needs
		// them to stamp a template-id component's specialization identity.
		std::vector<ASTNode> template_argument_syntax_nodes;
		// Resolved decltype-specifier syntax for `decltype(expr)::` components;
		// the owner hook imports its canonical class identity.
		ASTNode decltype_specifier{};
		bool has_template_keyword = false;
		bool has_template_arguments = false;
		bool is_decltype_specifier = false;
	};

	// A parsed `::? segment (`::` segment)*` followed by the unqualified name it
	// qualifies. `segments` are the specifier components; `terminal` is the
	// declarator-id after the final `::`. `has_terminal` is false when the token
	// after the last `::` is not an identifier, which lets the out-of-line path
	// keep handling `operator` names.
	struct NestedNameSpecifierParse {
		std::vector<NestedNameSpecifierSegment> segments;
		bool has_leading_global = false;
		Token terminal{};
		bool has_terminal = false;
		StringHandle ownerSpelling() const;
	};

	// Parses a nested-name-specifier at the current token. Pass the first
	// identifier as `already_consumed_head` when the caller has already consumed
	// it; the helper then owns its optional template-id arguments and every
	// following `::segment`. The terminal unqualified name is consumed and
	// returned, so one parse supplies both the owner and the member name.
	// `syntax_nodes` retains the parsed template-argument syntax only for the
	// member-pointer owner hook; other consumers pass `Skip` so the transient
	// syntax vector is not allocated.
	NestedNameSpecifierParse parseNestedNameSpecifier(std::optional<Token> already_consumed_head, NestedNameSyntaxNodes syntax_nodes);

	// Interns the canonical owner spelling used as the type-table lookup key.
	// Template-id segments are materialized so `N::S<int>` becomes the
	// instantiated class name rather than an unresolved spelling.
	StringHandle resolveNestedNameSpecifierOwner(const NestedNameSpecifierParse& parsed);
	// The same canonical spelling, also handing the final template-id segment's
	// materialization to `last_materialization` (when non-null) so an owner
	// keeps its specialization identity without materializing it twice.
	StringHandle resolveNestedNameSpecifierOwnerWithMaterialization(const NestedNameSpecifierParse& parsed,
		AliasTemplateMaterializationResult* last_materialization);

	// True at `decltype(...)` or the GCC `__typeof__`/`__typeof(...)` spelling.
	bool startsDecltypeSpecifier() const;

	// Resolve the owner of the last nested-name-specifier segment into the same
	// shape parseMemberPointerOwnerAfterName produces: joined canonical spelling,
	// template-id specialization identity where one materializes, and the owner
	// token for diagnostics.
	MemberPointerOwnerParse resolveMemberPointerOwner(const NestedNameSpecifierParse& parsed);

	// Resolve an out-of-line declarator owner spelling to the published class
	// OwnerId. The spelling is a type-system lookup key only; a dependent or
	// not-yet-published owner yields an invalid id.
	OwnerId resolveDeclaratorOwnerId(StringHandle owner_spelling) const;

	// Publish mop/mfp owner identity from a resolved owner parse: TypeId for
	// specializations and decltype-specifier owners, else EntityId via tryBind.
	// Spelling is retained only as a lexical projection for has_member_class().
	void applyMemberPointerOwner(TypeSpecifierNode& type_spec, const MemberPointerOwnerParse& parsed);

	// parseMemberPointerOwnerAfterName + applyMemberPointerOwner.
	void bindMemberPointerOwner(TypeSpecifierNode& type_spec, Token class_name_token);

	struct MemberPointerPtrOperator {
		MemberPointerOwnerParse owner;
		CVQualifier cv;
	};

	// [dcl.mptr]: consume one `nested-name-specifier * cv-qualifier-seq(opt)`
	// ptr-operator. `already_consumed_head` is the first nested-name-specifier
	// component when the caller consumed it. Save `failure_position` before that component. Restores
	// `failure_position` and returns nullopt when the tokens are not a member
	// pointer. The caller applies the owner after capturing any existing pointee shape.
	std::optional<MemberPointerPtrOperator> tryConsumeMemberPointerPtrOperator(std::optional<Token> already_consumed_head, SaveHandle failure_position);
	void applyMemberObjectPointerPtrOperator(TypeSpecifierNode& type_spec, const MemberPointerPtrOperator& member_pointer, bool ordered);

	// [dcl.mptr]: consume one member-pointer ptr-operator and extend the type
	// specifier's declarator. Restores the token position and returns false
	// when the next tokens are not one.
	bool tryConsumeMemberPointerDeclarator(TypeSpecifierNode& type_spec);

		// Template name extraction helpers - extract base template names from mangled/instantiated names
	std::string_view extract_base_template_name(std::string_view mangled_name);	// Extract by searching for underscores left-to-right
	std::string_view extract_base_template_name_by_stripping(std::string_view instantiated_name);  // Extract by stripping suffixes right-to-left

		// Template instantiation helper methods (extracted from try_instantiate_class_template)
	std::optional<ASTNode> substitute_nontype_template_param(
		std::string_view param_name,
		std::span<const TemplateTypeArg> args,
		std::span<const TemplateParameterNode> params);	 // Substitute non-type template parameter in initializer
	void synthesize_implicit_copy_constructor_if_needed(
		StructTypeInfo& struct_info,
		TypeIndex self_type_index,
		const TypeInfo& self_type_info,
		StringHandle instantiated_name);
	bool synthesize_implicit_assignment_operators_if_needed(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
		TypeIndex self_type_index, const TypeInfo& self_type_info, StringHandle instantiated_name);
	void createImplicitCopyAssignmentOperator(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
		TypeIndex self_type_index, int size_in_bits, StringHandle qualified_struct_name, const Token& name_token);
	void createImplicitMoveAssignmentOperator(StructTypeInfo& struct_info, StructDeclarationNode* struct_ref,
		TypeIndex self_type_index, int size_in_bits, StringHandle qualified_struct_name, const Token& name_token);
	// Parse a constructor declaration inside a class body. Shared by the normal
	// class member loop and the typedef inline struct/union member loop so both
	// paths agree on `= default`, `= delete`, initializer lists and delayed bodies.
	ParseResult parseConstructorMemberDeclaration(
		StructDeclarationNode& struct_ref,
		StructTypeInfo& struct_info,
		StringHandle struct_name,
		StringHandle qualified_struct_name,
		const Token& ctor_name_token,
		AccessSpecifier current_access,
		FlashCpp::MemberLeadingSpecifiers member_specs,
		ExprId member_explicit_condition,
		bool register_with_struct_info);
	// Synthesize C++20 implicit special members for a class that has no user-declared
	// constructors/assignment/destructor yet (e.g. typedef struct/union { ... } Alias).
	void synthesize_implicit_special_members_for_aggregate(
		StructTypeInfo& struct_info,
		StructDeclarationNode& struct_ref,
		TypeIndex struct_type_index,
		StringHandle qualified_struct_name,
		const Token& name_token);

	std::optional<bool> try_parse_out_of_line_template_member(const TemplateParameterVector& template_params, const TemplateParamNameVector& template_param_names,
		const TemplateParameterVector& inner_template_params, const TemplateParamNameVector& inner_template_param_names,
		const std::optional<ASTNode>& head_requires_clause); // NEW: Parse out-of-line template member function
	bool try_apply_deduction_guides(TypeSpecifierNode& type_specifier, const InitializerListNode& init_list);
	bool deduce_template_arguments_from_guide(const DeductionGuideNode& guide,
											  std::span<const TypeSpecifierNode> argument_types,
											  std::vector<TemplateTypeArg>& out_template_args) const;
	bool match_template_parameter_type(TypeSpecifierNode param_type,
									   TypeSpecifierNode argument_type,
									   const std::unordered_map<std::string_view, const TemplateParameterNode*>& template_params,
									   std::unordered_map<std::string_view, TypeSpecifierNode>& bindings) const;
	std::optional<std::string_view> extract_template_param_name(const TypeSpecifierNode& type_spec,
																const std::unordered_map<std::string_view, const TemplateParameterNode*>& template_params) const;
	bool types_equivalent(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) const;
	bool instantiate_deduced_template(std::string_view class_name,
									  std::span<const TemplateTypeArg> template_args,
									  TypeSpecifierNode& type_specifier);

public:	// Public methods for template instantiation
	std::optional<ASTNode> tryInstantiateFreeFunctionTemplateForAddress(
		const TemplateFunctionDeclarationNode& function_template,
		std::span<const TypeSpecifierNode> target_parameter_types,
		const TypeSpecifierNode& target_return_type,
		TypeId target_return_type_id);
	std::optional<ASTNode> tryInstantiateMemberFunctionTemplateForAddress(
		const StructTypeInfo& owner,
		const QualifiedIdentifierNode& member_id,
		std::span<const TypeSpecifierNode> target_parameter_types,
		const TypeSpecifierNode& target_return_type,
		TypeId target_return_type_id,
		bool& return_type_deduced);
	std::optional<ASTNode> tryInstantiateMemberFunctionTemplateCandidateForAddress(
		const StructTypeInfo& owner,
		const QualifiedIdentifierNode& member_id,
		const TemplateFunctionDeclarationNode& function_template,
		std::span<const TypeSpecifierNode> target_parameter_types,
		const TypeSpecifierNode& target_return_type,
		TypeId target_return_type_id,
		bool& return_type_deduced);
	// Parse a template function body with concrete type bindings (for template instantiation)
	std::optional<ASTNode> parseTemplateBody(
		SaveHandle body_pos,
		std::span<const std::string_view> template_param_names,
		std::span<const TypeCategory> concrete_types,
		StringHandle struct_name,  // Optional: for member functions
		TypeIndex struct_type_index = TypeIndex{}	  // Optional: for member functions
	);

	// Substitute template parameters in an AST node with concrete types/values
	ASTNode substituteTemplateParameters(
		const ASTNode& node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	ASTNode substituteTemplateParameters(
		const ASTNode& node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		TypeIndex current_owner_type_index,
		bool has_implicit_this);
	ASTNode substituteTemplateParameters(
		const ASTNode& node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		TypeIndex current_owner_type_index,
		bool has_implicit_this,
		const StructDeclarationNode* owner_declaration);
	ASTNode substituteTemplateParameters(
		const ASTNode& node,
		const TemplateInstantiationContext& context);
	FunctionSignature substituteTemplateFunctionSignature(
		FunctionSignature signature,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	void foldInstantiatedNoexceptSpecification(
		FunctionSignature& signature,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	// Re-evaluate a class-template constructor's retained dependent noexcept
	// operand under a specialization's arguments and set the effective value.
	void materializeInstantiatedConstructorNoexcept(ConstructorDeclarationNode& target, const ConstructorDeclarationNode& pattern,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	void copyInstantiatedConstructorDeclarationFlags(const ConstructorDeclarationNode& pattern, ConstructorDeclarationNode& target,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	// Re-evaluate a class-template member function's retained dependent noexcept
	// operand under a specialization's arguments and set the effective value.
	void materializeInstantiatedFunctionNoexcept(FunctionDeclarationNode& target, const FunctionDeclarationNode& pattern,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	// Re-evaluate a retained dependent explicit(condition) operand under a
	// function-template specialization's arguments and set the effective value.
	void materializeInstantiatedFunctionExplicit(FunctionDeclarationNode& target, const FunctionDeclarationNode& pattern,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	// Re-evaluate a class-template destructor's retained dependent noexcept
	// operand under a specialization's arguments and set the effective value.
	void materializeInstantiatedDestructorNoexcept(DestructorDeclarationNode& target, const DestructorDeclarationNode& pattern,
		std::span<const TemplateParameterNode> template_params, std::span<const TemplateTypeArg> template_args);
	ASTNode instantiateClassTemplateDestructor(const StructMemberFunctionDecl& member, const StructDeclarationNode& pattern_owner, const TypeInfo& owner,
		std::span<const TemplateParameterNode> params, std::span<const TemplateTypeArg> args);
	ASTNode materializeDeferredDestructor(const LazyMemberFunctionInfo& lazy_info, TypeIndex owner_type_index);

	// Helper to substitute template parameters in lazy member function/constructor/destructor bodies
	// Uses the stored outer template environment snapshot from lazy_info
	ASTNode substituteLazyMemberBody(
		const ASTNode& body,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		const TemplateEnvironmentSnapshot& outer_snapshot,
		TypeIndex instantiated_owner_type_index,
		bool has_implicit_this,
		const StructDeclarationNode* owner_declaration);

	// Helper to extract type from an expression for overload resolution.
	// Public so codegen/constexpr consumers can reuse the parser's type deduction.
	std::optional<TypeSpecifierNode> get_expression_type(const ASTNode& expr_node);
	std::optional<TypeSpecifierNode> probeExplicitMemberTemplateAddressType(std::string_view struct_name, std::string_view member_name,
		std::span<const TemplateTypeArg> template_args);
	TypeSpecifierNode probeLazyMemberFunctionAddressType(const FunctionDeclarationNode& resolved_function, const LazyMemberFunctionInfo& lazy_info);
	void annotateConcreteBinaryOperatorOverload(BinaryOperatorNode& binary_operator_node);

	// Returns the current parser-level instantiation context chain (null when not inside any instantiation).
	// The chain is linked via ParserInstantiationContext::parent for backtrace traversal.
	const ParserInstantiationContext* currentInstantiationContext() const { return current_instantiation_ctx_; }

	// Public wrapper around the private buildTemplateNameLookupRequest so that
	// non-friend, non-parser code (e.g. free functions in ConstExprEvaluator_Members)
	// can build semantically-correct lookup requests.  Unlike the convenience
	// wrappers in TemplateRegistry (which always use PointOfDefinition timing),
	// this method propagates PointOfInstantiation timing, the current namespace
	// context via gSymbolTable, and the definition-namespace from any active
	// current_template_definition_lookup_context_, ensuring name lookup during
	// template instantiation respects the correct scope.
	TemplateNameLookupRequest makeTemplateNameLookupRequest(
		StringHandle template_name,
		TemplateNameLookupKind lookup_kind,
		bool is_dependent) const {
		return buildTemplateNameLookupRequest(template_name, lookup_kind, is_dependent);
	}
	TemplateNameLookupResult lookupTemplateName(const TemplateNameLookupRequest& request) const {
		return gTemplateRegistry.lookupTemplateName(request);
	}
	std::optional<size_t> resolveSizeofPackCount(std::string_view pack_name) const {
		if (auto pack_size = get_template_param_pack_size(pack_name)) {
			return *pack_size;
		}
		if (auto pack_size = get_pack_size(pack_name)) {
			return *pack_size;
		}
		if (auto pack_size = get_class_template_pack_size(pack_name)) {
			return *pack_size;
		}
		return std::nullopt;
	}
	std::vector<QualifiedTypeMemberAccess> buildQualifiedTypeMemberChainForLookup(
		std::string_view member_chain) const {
		return buildQualifiedTypeMemberChain(member_chain);
	}
	const TypeInfo* resolveBaseClassMemberTypeChainForLookup(
		std::string_view base_class_name,
		std::span<const QualifiedTypeMemberAccess> member_type_chain) {
		return resolveBaseClassMemberTypeChain(base_class_name, member_type_chain);
	}
	std::optional<ASTNode> instantiateClassTemplateForSignatureReplay(
		std::string_view template_name,
		std::span<const TemplateTypeArg> template_args,
		bool force_eager = false) {
		return try_instantiate_class_template(template_name, template_args, force_eager).declaration;
	}

private:	 // Resume private methods


	void register_builtin_functions();  // Register compiler builtin functions
	ParseResult parse_block();
	ParseResult parse_statement_or_declaration();
	ParseResult parse_variable_declaration();
	ParseResult duplicateVariableDeclarationError(const Token& identifier_token);
	FlashCpp::DeclarationSpecifiers parse_declaration_specifiers();	//  Shared specifier parsing
	bool looks_like_function_parameters();  // Detect if '(' starts function params vs direct init
	// True when the qualified-id at the current token denotes a non-type or an ambiguous member.
	bool bareQualifiedTerminalIsValue(const TypeInfo* owner);
	bool qualifiedTypeNameDenotesNonType(std::string_view type_name) const;
	bool looks_like_elaborated_type_variable_declaration();  // Disambiguate 'struct Foo f = ...' from 'struct Foo { ... }'

	ParseResult parse_direct_initialization();  // Parse Type var(args) - returns initializer node
	ParseResult parse_copy_initialization(DeclarationNode& decl_node, TypeSpecifierNode& type_specifier);	 // Parse Type var = expr or Type var = {args}
	void prepareArrayTypeForBraceInitializer(const DeclarationNode& decl_node, TypeSpecifierNode& type_specifier);
	void inferUnsizedArraySizeFromInitializer(const DeclarationNode& decl_node,
											 TypeSpecifierNode& type_specifier,
											 const std::optional<ASTNode>& initializer);
	ParseResult parse_extern_block(Linkage linkage);	 // Parse extern "C" { ... } block
	ParseResult parse_brace_initializer_clause_list(std::vector<ASTNode>& elements,
													const TypeSpecifierNode* nested_type_specifier,
													bool allow_nested_braces);
	std::optional<TypeSpecifierNode> get_initializer_list_element_type_spec(const TypeSpecifierNode& type_specifier,
																			const Token& token) const;
	ParseResult parse_brace_initializer(const TypeSpecifierNode& type_specifier);  // Add brace initializer parser
	ParseResult parse_array_brace_initializer(const TypeSpecifierNode& type_specifier, const Token& brace_token);
	ParseResult try_parse_simple_struct_brace_chain(const StructTypeInfo& struct_info, InitializerListNode& init_list, bool& handled);
	static bool isFoldOperatorToken(std::string_view op);
	ParseResult parse_for_loop();
	ParseResult parse_while_loop();
	ParseResult parse_do_while_loop();
	ParseResult parse_if_statement();
	ParseResult parse_switch_statement();
	ParseResult parse_label_body_statement();
	ParseResult parse_case_label_statement();
	ParseResult parse_default_label_statement();
	ParseResult parse_return_statement();
	ParseResult parse_break_statement();
	ParseResult parse_continue_statement();
	ParseResult parse_goto_statement();
	ParseResult parse_label_statement();
	ParseResult parse_lambda_expression();
	ParseResult parse_try_statement();
	ParseResult parse_throw_statement();
	ParseResult parse_function_body(bool is_ctor_or_dtor = false);  // Parse function body: '{...}' or function-try-block 'try {...} catch...'
	bool replayOutOfLineMemberBody(
		FunctionDeclarationNode& inst_func,
		StructDeclarationNode* instantiated_struct_decl,
		StringHandle instantiated_name,
		TypeIndex instantiated_type_index,
		std::span<const ASTNode> definition_scope_params,
		SaveHandle body_start,
		const TemplateDefinitionLookupContext& recorded_lookup_context,
		const Token& declaration_token,
		std::span<const TemplateParameterNode> substitution_template_params,
		std::span<const TemplateTypeArg> substitution_template_args,
		const StructDeclarationNode* pattern_owner_struct_node,
		std::string_view log_context,
		std::string_view function_name);
	// Parse one catch clause at the current token position into catch_clauses.
	// Returns an error ParseResult on failure, or an empty success otherwise.
	ParseResult parse_one_catch_clause(std::vector<ASTNode>& catch_clauses);
	// Wrap try_body + catch_clauses into a BlockNode containing a single TryStatementNode.
	// Both parse_function_body() and parse_delayed_function_body() use this.
	// Set is_ctor_or_dtor=true for constructor/destructor function-try-blocks so that the IR
	// generator can emit the C++20 [except.handle]/15 implicit rethrow at each handler end.
	ASTNode make_try_block_body(ASTNode try_body, std::vector<ASTNode> catch_clauses, Token try_token, bool is_ctor_or_dtor = false);

	// Windows SEH (Structured Exception Handling) parsers
	ParseResult parse_seh_try_statement();  // Parse __try/__except or __try/__finally
	ParseResult parse_seh_leave_statement();	 // Parse __leave statement

	// Helper functions for auto type deduction
	enum class ExpressionTypeDeductionStatus {
		Deduced,
		StillDependent,
		Failed
	};

	struct ExpressionTypeDeductionResult {
		ExpressionTypeDeductionStatus status = ExpressionTypeDeductionStatus::Failed;
		TypeCategory type = TypeCategory::Invalid;
	};

	bool currentImplicitObjectTypeIsDependent() const;
	bool isTypeDependentExpression(const ASTNode& expr);
	bool expressionTypeDeductionIsStillDependent(const ASTNode& expr);
	std::optional<TypeSpecifierNode> lookupSubstitutedLocalBindingType(
		StringHandle name) const;
	const TypeInfo* lookupSubstitutedTypeParameter(StringHandle name) const;
	TemplateBodySubstitutionState makeTemplateBodySubstitutionState(
		TypeIndex owner_type_index,
		bool has_implicit_this) const;
	ASTNode substituteTemplateParametersWithState(
		const ASTNode& node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		TemplateBodySubstitutionState& state);
	ExpressionTypeDeductionResult deduce_type_from_expression(const ASTNode& expr);
	void deduce_and_update_auto_return_type(FunctionDeclarationNode& func_decl);
	std::optional<TypeSpecifierNode> deduce_lambda_return_type(const LambdaExpressionNode& lambda);
	std::optional<TypeSpecifierNode> build_function_pointer_type_from_lambda(const LambdaExpressionNode& lambda);
	std::optional<TypeSpecifierNode> build_function_pointer_type_from_struct(const StructTypeInfo& struct_info, const Token& source_token);
	void process_deferred_lambda_deductions();  // Process deferred lambda return type deductions
	bool are_types_compatible(const TypeSpecifierNode& type1, const TypeSpecifierNode& type2) const;	 // Check if two types are compatible
	std::string type_to_string(const TypeSpecifierNode& type) const;	 // Convert type to string for error messages
	std::string describeUnsupportedStaticMemberType(
		const TypeSpecifierNode& type,
		std::string_view member_name) const;
	std::optional<TypeId> tryImportCanonicalStaticMemberType(
		TypeSpecifierNode& type);
	// Note: Use global ::get_type_size_bits() from AstNodeTypes.h for type sizes
	int getStructTypeSizeBits(TypeIndex type_index) const;

	// Helper functions for std::initializer_list support
	// Check if a type is std::initializer_list<T>, returns element type index if so
	std::optional<TypeIndex> is_initializer_list_type(const TypeSpecifierNode& type_spec) const;
	// Find a constructor that takes std::initializer_list<T> as its parameter
	std::optional<std::pair<const StructMemberFunction*, TypeIndex>>
	find_initializer_list_constructor(const StructTypeInfo& struct_info) const;

	// Helper function for counting pack elements in template parameter packs
	size_t count_pack_elements(std::string_view pack_name) const;
	static bool static_initializer_requires_replay_metadata(
		const std::optional<ASTNode>& initializer,
		std::span<const TemplateParameterNode> template_params_for_substitution);
	enum class StaticInitializerLookupOutcome : uint8_t {
		Bound,
		Deferred,
		Error,
	};
	enum class QualifiedMemberLookupState : uint8_t {
		Type,
		Value,
		Ambiguous,
		Unknown,
	};
	struct StaticInitializerLookupClassification {
		StaticInitializerLookupOutcome outcome = StaticInitializerLookupOutcome::Bound;
		const QualifiedIdentifierNode* failed_qualified_id = nullptr;
		DiagnosticId failure_id = DiagnosticId::UndeclaredQualifiedIdentifier;
	};
	QualifiedMemberLookupState classifyQualifiedMemberForLookup(const TypeInfo* owner, StringHandle member_name);
	StaticInitializerLookupClassification classify_qualified_identifier_lookup(const QualifiedIdentifierNode& qualified_id);
	StaticInitializerLookupClassification classify_static_initializer_lookup(const ASTNode& initializer,
		std::span<const TemplateParameterNode> template_params_for_substitution);
	std::optional<ASTNode> substitute_static_member_initializer_structurally(const std::optional<ASTNode>& initializer,
		std::span<const TemplateParameterNode> template_params_for_substitution, std::span<const TemplateTypeArg> template_args_for_substitution,
		StringHandle owning_instantiated_name, TypeIndex owning_type_index, const StructDeclarationNode* owning_declaration,
		StructTypeInfo* owning_struct_info, const DeclarationNode* member_declaration, NamespaceHandle fallback_definition_namespace,
		const TemplateDefinitionLookupContext& member_definition_lookup_context);
	std::optional<ASTNode> substitute_static_member_initializer_if_bound(const std::optional<ASTNode>& initializer,
		std::span<const TemplateParameterNode> template_params_for_substitution, std::span<const TemplateTypeArg> template_args_for_substitution,
		StringHandle owning_instantiated_name, TypeIndex owning_type_index, const StructDeclarationNode* owning_declaration,
		StructTypeInfo* owning_struct_info, const DeclarationNode* member_declaration, NamespaceHandle fallback_definition_namespace,
		const TemplateDefinitionLookupContext& member_definition_lookup_context);
	[[noreturn]] void throwStaticInitializerLookupError(const StaticInitializerLookupClassification& classification);

	// Get pack size from pack_param_info_ (more reliable than count_pack_elements during nested instantiation)
	// Returns std::nullopt if pack name is not found (unknown pack)
	std::optional<size_t> get_pack_size(std::string_view pack_name) const {
		for (const auto& info : pack_param_info_) {
			if (info.original_name == pack_name) {
				return info.pack_size;
			}
		}
		return std::nullopt;
	}
	bool expressionReferencesKnownEmptyFunctionParameterPack(
		const ASTNode& expression) const;

	// Get the per-template-parameter-pack element count set by try_instantiate_template_explicit.
	// This is the authoritative count for sizeof...(P) when multiple packs are present,
	// since the naive "total_args - non_variadic_count" fallback overcounts in that case.
	std::optional<size_t> get_template_param_pack_size(std::string_view pack_name) const {
		for (const auto& [handle, count] : template_param_pack_sizes_) {
			if (StringTable::getStringView(handle) == pack_name) {
				return count;
			}
		}
		return std::nullopt;
	}

	// Count the number of template arguments attributed to the named variadic pack parameter.
	// Walks template_params in order, advancing arg_cursor past each non-variadic parameter,
	// and computes pack_size = remaining_args - required_non_variadic_after.
	// With multiple packs, each pack consumes only what remains after reserving
	// required non-variadic parameters to its right. If total_args are
	// insufficient, pack_size is set to 0 for that pack.
	// Returns std::nullopt when the pack name is not found in template_params.
	static std::optional<size_t> countPackSizeFromParams(
		std::string_view pack_name,
		std::span<const TemplateParameterNode> template_params,
		size_t total_args) {
		if (auto pack_range = findPackArgRangeFromParams(pack_name, template_params, total_args)) {
			return pack_range->second;
		}
		return std::nullopt;
	}
	// Static helper for deferred materialization and substitution paths.
	// Returns {start_index, count} for the concrete arguments attributed to
	// the named variadic parameter pack in `template_params`.
	static std::optional<std::pair<size_t, size_t>> findPackArgRangeFromParams(
		std::string_view pack_name,
		std::span<const TemplateParameterNode> template_params,
		size_t total_args) {
		size_t total_non_variadic = 0;
		for (const TemplateParameterNode& param : template_params) {
			if (!param.is_variadic()) {
				++total_non_variadic;
			}
		}

		size_t arg_cursor = 0;
		size_t non_variadic_seen = 0;
		for (size_t pi = 0; pi < template_params.size(); ++pi) {
			const TemplateParameterNode& param = template_params[pi];
			if (!param.is_variadic()) {
				++arg_cursor;
				++non_variadic_seen;
				continue;
			}
			size_t required_after = total_non_variadic - non_variadic_seen;
			size_t remaining = arg_cursor < total_args ? total_args - arg_cursor : 0;
			size_t pack_size = remaining > required_after ? remaining - required_after : 0;
			if (param.name() == pack_name) {
				return std::pair<size_t, size_t>{arg_cursor, pack_size};
			}
			arg_cursor += pack_size;
		}
		return std::nullopt;
	}
	static TemplateParameterVector collectTemplateParameterNodes(
		std::span<const ASTNode> template_parameters) {
		TemplateParameterVector typed_template_parameters;
		typed_template_parameters.reserve(template_parameters.size());
		for (const ASTNode& template_param : template_parameters) {
			const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(template_param);
			if (typed_param == nullptr) {
				continue;
			}
			typed_template_parameters.push_back(*typed_param);
		}
		return typed_template_parameters;
	}

	TemplateAstNodeVector expandPackExpressionArgument(const ASTNode& pattern);

	// Replace a pack parameter identifier in an expression pattern with its expanded name
	// e.g., replace "args" with "args_0" in a pattern like identity(args)
	ASTNode replacePackIdentifierInExpr(const ASTNode& expr, std::string_view pack_name, size_t element_index);

	// Expand a PackExpansionExprNode into substituted call arguments.
	// Returns true when the node was recognized and consumed; empty packs
	// legitimately contribute zero arguments.
	bool expandPackExpansionArgs(
		const PackExpansionExprNode& pack_expansion,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		ChunkedVector<ASTNode>& out_args);
	bool expandPackExpansionArgs(
		const PackExpansionExprNode& pack_expansion,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		std::span<const PackParamInfo> function_pack_infos,
		ChunkedVector<ASTNode>& out_args);

	void substituteArgWithPackExpansion(
		const ASTNode& arg,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		TemplateBodySubstitutionState& state,
		ChunkedVector<ASTNode>& out);

		// Phase 3: Expression context tracking for template disambiguation
	enum class ExpressionContext {
		Normal,				// Regular expression context
		Decltype,			  // Inside decltype() - strictest template-first rules
		TemplateTypeArg,	 // Template argument context
		RequiresClause,		// Requires clause expression
		ConceptDefinition	  // Concept definition context
	};

	// Minimum precedence to accept all operators (assignment has lowest precedence = 3)
	static constexpr int MIN_PRECEDENCE = 0;
	// Default precedence excludes comma operator (precedence 1) to prevent it from being
	// treated as an operator in contexts where it's a separator (declarations, arguments, etc.)
	static constexpr int DEFAULT_PRECEDENCE = 2;
	// NOTE: ExpressionContext is required (no default) to prevent bugs where context
	// is accidentally not passed in recursive calls (e.g., ternary branch parsing).
	// Use ExpressionContext::Normal for most cases; TemplateTypeArg when inside <...>.
	ParseResult parse_expression(int precedence, ExpressionContext context);
	ParseResult parse_expression_statement() { return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal); }	 // Wrapper for keyword map
	ASTNode buildTemplateMemberPointerExpression(StringHandle owner, StringHandle member, const Token& source);
	ASTNode buildTemplateCallbackCall(const FlashCpp::NonTypeValueIdentity& identity, ChunkedVector<ASTNode>&& args, const Token& token);
	bool trySubstituteValueTemplateParameterExpression(
		StringHandle param_name,
		const Token& source_token,
		std::optional<ASTNode>& result);
	ParseResult parse_primary_expression(ExpressionContext context);
	ParseResult parse_postfix_expression(ExpressionContext context);	 // Phase 3: New postfix operator layer
	ParseResult apply_postfix_operators(ASTNode& result);  // Apply postfix operators (., ->, [], (), ++, --) to existing result
	// C++ [expr.mptr.oper]: pm-expression sits between cast/unary and multiplicative.
	// Applies left-associative .* / ->* with cast-expression RHS (parse_unary_expression).
	ParseResult apply_pointer_to_member_operators(ASTNode start_result, ExpressionContext context);
	// True when peek is '.' or '->' immediately followed by '*' (.* / ->*).
	bool peek_is_pointer_to_member_operator();
	std::optional<ASTNode> try_synthesize_atomic_builtin_overload(std::string_view builtin_name, std::span<const TypeSpecifierNode> arg_types, const Token& call_token);
	// Finalize `expr(args)` after parentheses are parsed. In SoftProbe/SFINAE contexts,
	// a concrete no-match / ambiguous operator() must not hard-error: requires-expressions
	// need a deferred placeholder so constraint checking can re-resolve after substitution.
	ParseResult finalizePostfixCallExpression(
		std::optional<ASTNode>& result,
		const Token& paren_token,
		ChunkedVector<ASTNode>&& args,
		std::vector<TypeSpecifierNode>&& arg_types);
	struct ConcreteCallOperatorResolution {
		enum class State : uint8_t {
			Unavailable,
			Resolved,
			NoViableMatch,
			Ambiguous,
		};

		State state = State::Unavailable;
		const FunctionDeclarationNode* function = nullptr;
	};
	const FunctionDeclarationNode* tryResolveConcreteMemberFunction(const std::optional<ASTNode>& object_expr, std::string_view member_name);
	bool concreteOwnerHasMemberFunctionTemplate(
		const TypeInfo& type_info,
		StringHandle member_name_handle);
	ConcreteCallOperatorResolution tryResolveConcreteCallOperator(
		const std::optional<ASTNode>& object_expr,
		std::span<const TypeSpecifierNode> arg_types,
		const ChunkedVector<ASTNode>& argument_nodes,
		size_t argument_count,
		bool all_arg_types_known);
	// SoftProbe/ShapeOnly must not hard-fail on concrete operator() miss/ambiguity;
	// clear *function and return nullopt so callers can emit a deferred placeholder.
	// HardUse returns a diagnostic message that callers should surface as an error.
	std::optional<std::string_view> consumeConcreteCallOperatorFailure(
		ConcreteCallOperatorResolution::State state,
		const FunctionDeclarationNode*& function);
	const FunctionDeclarationNode* tryResolveQualifiedCallableObjectTemplateOperator(
		const QualifiedIdentifierNode& receiver,
		std::span<const TypeSpecifierNode> arg_types);
	std::optional<ASTNode> tryResolveMemberFunctionTemplate(const std::optional<ASTNode>& object_expr, std::string_view member_name,
		const std::optional<TemplateArgumentVector>& explicit_template_args, std::span<const TypeSpecifierNode> arg_types, bool* is_ambiguous);
	// Shared member-template call dispatch once the caller knows whether arguments were
	// syntactically present and whether any of them stayed dependent while collecting types.
	std::optional<ASTNode> tryInstantiateMemberFunctionTemplateCall(std::string_view struct_name, std::string_view member_name,
		const std::optional<TemplateArgumentVector>& explicit_template_args, std::span<const TypeSpecifierNode> call_arg_types, bool has_call_args,
		bool has_dependent_call_args, std::optional<ValueCategory> receiver_value_category, bool* is_ambiguous);
	ParseResult parse_member_postfix(std::optional<ASTNode>& result, const Token& operator_start_token);
	ASTNode makeUnresolvedMemberCallExpr(
		ASTNode receiver,
		ChunkedVector<ASTNode>&& args,
		const Token& member_name_token);
	bool callArgumentsRequireDelayedOverloadResolution(
		const ChunkedVector<ASTNode>& args);
	std::optional<ParseResult> diagnoseConstIncompatibleConcreteReceiverMember(
		const ASTNode& receiver,
		std::string_view member_name,
		const Token& error_token);
	std::optional<ParseResult> diagnoseHardUseConcreteReceiverNamedMember(
		const ASTNode& receiver,
		std::string_view member_name,
		const Token& error_token);
	ParseResult parse_unary_expression(ExpressionContext context);
	ParseResult parse_qualified_operator_call(const Token& context_token, std::span<const StringType<32>> namespaces);  // Parse operator symbol + call after 'operator' keyword consumed
	// Shared helper: parse operator symbol/name after the 'operator' keyword has been consumed.
	// Handles all operator forms: symbols (+, =, <<, etc.), (), [], new/delete, user-defined literals, and conversion operators.
	// On success returns std::nullopt and sets operator_name_out; on error returns a ParseResult with the error.
	std::optional<ParseResult> parse_operator_name(const Token& operator_keyword_token, std::string_view& operator_name_out);

	// C++ cast operators helper
	enum class CppCastKind {
		Static,
		Dynamic,
		Const,
		Reinterpret
	};
	ParseResult parse_cpp_cast_expression(CppCastKind kind, std::string_view cast_name, const Token& cast_token);

	ParseResult parse_qualified_identifier_after_template(const Token& template_base_token, bool* had_template_keyword);  // Parse Template<T>::member
	std::optional<ParseResult> materializeQualifiedTemplateStaticFunctionDesignator(
		const TypeInfo* owner_type_info,
		const StructDeclarationNode* owner_struct_node,
		const Token& member_token);

	// Helper to parse template brace initialization: Template<Args>{}
	// Returns ParseResult with ConstructorCallNode on success
	ParseResult parse_template_brace_initialization(
		std::span<const TemplateTypeArg> template_args,
		std::string_view template_name,
		const Token& identifier_token);
	// Parse construction after lookup has resolved the destination class type.
	ParseResult parseResolvedClassConstruction(const Token& type_token, TypeIndex type_index, SizeInBits type_size);
	ParseResult tryParseExplicitTemplateBraceInitialization(
		const Token& identifier_token,
		const TemplateArgumentVector& explicit_template_args);

	// C++20 [expr.type.conv] / [temp.names] / [temp.local]:
	// A template-id that names a class or alias template (including the injected-class-name
	// of a class template used as a template-name) followed by ( or { is type construction.
	// A function-template template-id followed by ( is a call. One shared expression gate.
	enum class ExplicitTemplateConstructionDelimiter : uint8_t {
		Paren,
		Brace
	};
	// True when `name` is the injected-class-name of a class template whose definition
	// is currently open ([class.pre], [temp.local]). Uses StringHandle / struct-node
	// identity — not spelling compares.
	bool isInjectedClassTemplateBeingDefined(StringHandle name) const;
	// True when unqualified lookup of `name` finds a class or alias template, or the
	// injected-class-name of the class template being defined.
	bool templateNameDenotesTypeProducingTemplate(StringHandle name) const;
	AliasTemplateMaterializationResult ensureIncompleteClassTemplateSpecializationPlaceholder(
		std::string_view template_name,
		std::span<const TemplateTypeArg> template_args);
	AliasTemplateMaterializationResult materializeTemplateTypeForConstruction(
		std::string_view template_name,
		std::span<const TemplateTypeArg> template_args);
	ParseResult parseExplicitTemplateTypeConstruction(
		const Token& identifier_token,
		const TemplateArgumentVector& explicit_template_args,
		ExplicitTemplateConstructionDelimiter delimiter);
	ParseResult tryParseExplicitTemplateTypeConstruction(
		const Token& identifier_token,
		const TemplateArgumentVector& explicit_template_args);

	// Helper to parse member template function calls: Template<T>::member<U>()
	// Returns:
	// - std::nullopt if not a function call (no '(' found after member name)
	// - ParseResult with success if function call was parsed successfully
	// - ParseResult with error if parsing failed
	std::optional<ParseResult> try_parse_member_template_function_call(
		std::string_view instantiated_class_name,
		std::string_view member_name,
		const Token& member_token,
		std::optional<TemplateArgumentVector> pre_parsed_member_template_args,
		std::vector<ASTNode> pre_parsed_member_template_arg_nodes);

	// After Outer<Args>::member, if member is a published variable template,
	// parse `<Args>` (when present), resolve the primary by identity, register
	// outer bindings from the instantiated owner, and return an Identifier for
	// the instantiated variable. Returns nullopt when the member is not a
	// variable template or `<` / pre-parsed args are absent.
	// Call after try_parse_member_template_function_call returns nullopt: that
	// helper restores tentatively-parsed `<args>`, but pre-parsed args stay
	// consumed and must be forwarded here.
	std::optional<ParseResult> try_parse_instantiated_owner_member_variable_template(
		std::string_view instantiated_owner_name,
		std::string_view member_name,
		const Token& member_token,
		std::optional<TemplateArgumentVector> pre_parsed_member_template_args);

	// Utility functions
	bool consume_punctuator(const std::string_view& value);
	bool consume_keyword(const std::string_view& value);

	// Attribute parsing result
	struct AttributeInfo {
		Linkage linkage = Linkage::None;
		CallingConvention calling_convention = CallingConvention::Default;
		bool is_selectany = false;
		bool is_noreturn = false;
	};

	// Attribute handling
	void skip_cpp_attributes();					// Skip C++ standard [[...]] attributes
	CppAttributeInfo skip_cpp_attributes_with_info();	 // Skip C++ standard [[...]] attributes and return detected flags
	void skip_gcc_attributes();					// Skip GCC __attribute__((...)) specifications
	void skip_noop_gnu_qualifiers();				 // Skip GNU-style no-op qualifiers like __restrict
	bool skip_asm_suffix(std::optional<std::string_view>* asm_symbol_name = nullptr); // Skip declaration-suffix __asm("...") / __asm__("...")
	void parse_variable_declarator_suffixes(DeclarationNode& decl);
	void skip_noexcept_specifier();				// Skip noexcept or noexcept(expr) specifier
	void skip_function_trailing_specifiers(FlashCpp::MemberQualifiers& out_quals);	   // Skip all trailing specifiers after function parameters (stops before 'requires')
	void skip_trailing_requires_clause();		  // Parse and discard trailing requires clause (if present)
	// Whether a present 'requires' with no parseable constraint-expression reports
	// MalformedRequiresClause. Speculative callers that report their own error use Silent.
	enum class RequiresClauseDiagnosticMode : uint8_t {
		Emit,
		Silent,
	};
	std::optional<ASTNode> parse_trailing_requires_clause(RequiresClauseDiagnosticMode diagnostic_mode); // Parse trailing requires clause, return RequiresClauseNode
	[[noreturn]] void diagnoseMalformedRequiresClause(const Token& requires_token, std::string_view detail) const;
	// Returns {clause present, parsed clause}. A present clause that fails to
	// parse is skipped and still reported as present so callers fail closed.
	std::pair<bool, std::optional<ASTNode>> parse_trailing_requires_clause_for_identity();
	void skip_trailing_requires_clause_for_identity(); // Canonical token skip after a failed parse
	// [temp.constr.decl] A template-head requires-clause and a trailing
	// requires-clause both contribute to the associated constraints. Merge
	// them into one node so identity comparison and evaluation see the whole
	// conjunction rather than an arbitrarily chosen half.
	std::optional<ASTNode> mergeRequiresClauses(const std::optional<ASTNode>& head, const std::optional<ASTNode>& trailing);
	// Parse a noexcept or throw() specifier at the cursor and record it in
	// out_specs. The operand is parsed in a parameter scope so it may name the
	// function's parameters ([basic.scope.param]). Returns an error result when
	// a noexcept operand is malformed.
	ParseResult parse_noexcept_specifier(FlashCpp::FunctionSpecifiers& out_specs, std::span<const ASTNode> params);
	// Parse noexcept or throw() and apply the effective value to the constructor.
	// A dependent operand is retained on the node for re-evaluation after
	// class-template substitution. Returns an error result when a noexcept
	// operand is malformed.
	ParseResult parse_constructor_exception_specifier(ConstructorDeclarationNode& constructor, std::span<const ASTNode> params);
	void consume_conversion_operator_target_modifiers(TypeSpecifierNode& target_type);  // Consume *, &, && after conversion operator target type
	void consume_pointer_ref_modifiers(TypeSpecifierNode& type_spec);  // Consume trailing *, &, && and apply to type specifier
	enum class ArrayBoundKind : uint8_t { Omitted, Unresolved, NonPositive, Constant };
	struct ParsedArrayBound {
		ASTNode expression;
		size_t extent = 0;
		ArrayBoundKind kind = ArrayBoundKind::Omitted;
	};
	ParseResult parseArrayDeclaratorBound(ParsedArrayBound& bound);
	enum class ArrayDeclaratorContext : uint8_t { Ordinary, AliasTemplate };
	ParseResult parseArrayDeclaratorSuffix(TypeSpecifierNode& type_spec, std::vector<ASTNode>* array_bound_expressions,
		ArrayDeclaratorContext declarator_context);
	void addConstantArrayDimensionsToTypeSpec(TypeSpecifierNode& type_spec, std::span<const ASTNode> dimension_exprs); // Constant-fold parsed "[expr]" bounds and apply all of them to the type-spec when every bound resolves
	void consume_type_id_ptr_operators(TypeSpecifierNode& type_spec);
	void consume_type_id_abstract_declarators(TypeSpecifierNode& type_spec); // Consume abstract-declarators on a type-id
	void consume_type_id_abstract_declarators(
		TypeSpecifierNode& type_spec,
		std::vector<ASTNode>* array_bound_expressions);
	// A type-id may leave a parenthesized ptr-declarator group after its
	// abstract declarators (`int* (C::*)()`, `int* (::N::C::*)`), because the
	// pointer chain is consumed before the group. Only a group that carries a
	// ptr-operator is consumed, so an expression operand such as a functional
	// cast (`sizeof(T())`) stays an expression. Reuses the abstract-group
	// parser rather than a second grammar.
	void consume_type_id_parenthesized_declarator_followup(TypeSpecifierNode& type_spec);
	// Trait operands also accept a plain function type (`int* (*)(int)` and
	// `int(int)`) left after the abstract declarators; reuse the alias function
	// type parser for that suffix.
	void consume_type_id_function_type_followup(TypeSpecifierNode& type_spec);
	// Consume the ptr-operator chain of a reparsed type-id. Member-pointer
	// declarators are only attempted when the source pattern owns one, so a
	// plain trailing return keeps the pointer-only scan without replaying the
	// identifier that follows it.
	void consumeSubstitutedTypeIdDeclarators(TypeSpecifierNode& type_spec, const TypeSpecifierNode& pattern);
	void consume_cast_type_id_postfix_modifiers(TypeSpecifierNode& type_spec); // Consume postfix cv-qualifiers and trailing ptr/ref modifiers in a cast type-id
	bool consume_cast_type_id_paren_declarator(TypeSpecifierNode& type_spec); // Consume a parenthesized abstract-declarator group in a cast type-id
	// A cast target reads the member-pointer representation the cast lowering
	// expects: the member-object-pointer category with explicit pointee syntax.
	void normalizeCastTypeIdMemberObjectPointer(TypeSpecifierNode& type_spec);
	// Parse the body of a parenthesized reference-to-array declarator group:
	// "&"|"&&" [identifier] ")" "[" N "]"... , shared by named declarators,
	// abstract type-ids and typedef aliases. The caller must have already
	// consumed the leading '(' and any calling convention. On success the
	// reference qualifier and array extents are applied to type_spec; on
	// failure the token position is restored to the '&'/'&&'.
	bool parseReferenceToArrayDeclarator(
		TypeSpecifierNode& type_spec,
		Token& out_identifier,
		bool& out_has_identifier,
		std::vector<ASTNode>& out_array_dimensions);
	// Consume a complete parenthesized reference-to-array declarator group
	// "( [cc] '&'|'&&' [identifier] ')' '[' N ']'..." starting at the opening
	// '(', applying it to type_spec. Outputs are optional. Returns false with
	// the token position restored when the shape does not match. This is the
	// single entry point shared by named, abstract, typedef and alias parsers.
	bool tryConsumeReferenceToArrayDeclarator(
		TypeSpecifierNode& type_spec,
		Token* out_identifier,
		bool* out_has_identifier,
		std::vector<ASTNode>* out_array_dimensions);
	// Parse trailing return type (-> type) with the given parameters visible for decltype expressions.
	// Expects the '->' token to be the next token. Consumes it, registers params in a temporary scope,
	// calls parse_type_specifier + consume_pointer_ref_modifiers, then pops the scope.
	// Returns ParseResult::error on failure, or success with a TypeSpecifierNode.
	ParseResult parse_trailing_return_type_with_params(std::span<const ASTNode> params);
	ParseResult parse_member_trailing_return_type(FunctionDeclarationNode& func_decl);

	// Helper to parse static member functions (reduces code duplication)
	bool parse_static_member_function(
		ParseResult& type_and_name_result,
		bool is_static_constexpr,
		bool is_inline_specifier,
		StringHandle struct_name_handle,
		StructDeclarationNode& struct_ref,
		StructTypeInfo* struct_info,
		AccessSpecifier current_access,
		const TemplateParamNameVector& current_template_param_names,
		bool add_to_struct_info,
		bool add_to_ast_nodes);

	// Helper to parse entire static member block (data or function) - reduces code duplication
	ParseResult parse_static_member_block(
		StringHandle struct_name_handle,
		StructDeclarationNode& struct_ref,
		StructTypeInfo* struct_info,
		AccessSpecifier current_access,
		const TemplateParamNameVector& current_template_param_names,
		bool use_struct_type_info,
		bool add_functions_to_ast_nodes);

	Linkage parse_declspec_attributes();			 // Parse Microsoft __declspec(...) and return linkage
	bool tryParseDeclspecSpecifiers(AttributeInfo& info); // Parse Microsoft __declspec decl-specifiers into AttributeInfo
	AttributeInfo parse_attributes();			  // Parse all types of attributes and return linkage + calling convention
	[[nodiscard]] CallingConvention parse_calling_convention(CallingConvention calling_conv); // Parse calling convention keywords

	// Helper to build __PRETTY_FUNCTION__ signature from FunctionDeclarationNode
	std::string buildPrettyFunctionSignature(const FunctionDeclarationNode& func_node) const;
	int get_operator_precedence(const std::string_view& op);
	std::optional<size_t> parse_alignas_specifier();	 // Parse alignas(n) and return alignment value

	// Check if an identifier name is a template parameter in current scope
	bool is_template_parameter(std::string_view name) const;

	// Check if a base class name is a template parameter (used for template parameter inheritance)
	bool is_base_class_template_parameter(std::string_view base_class_name) const;

	// Transient parse result. A name without a type still needs registry resolution.
	struct BaseClassTarget {
		std::string_view name;
		const TypeInfo* type;
	};
	BaseClassTarget instantiateBaseTemplate(std::string_view name, std::span<const TemplateTypeArg> args);
	ParseResult resolveTemplateBase(BaseClassTarget& base, std::span<const TemplateTypeArg> args, const BaseClassPostTemplateInfo& post, Token& token);
	const TypeInfo* lookupBaseClassByName(std::string_view name, const Token& token);
	ParseResult resolveAndAddBaseClass(BaseClassTarget base, StructDeclarationNode& declaration, StructTypeInfo& layout, AccessSpecifier access, bool is_virtual,
		const Token& token);
	static ParseResult validateBaseClass(const TypeInfo& type, std::string_view name, const Token& token);
	static void registerBaseClass(const BaseClassSpecifier& base, StructDeclarationNode& declaration, StructTypeInfo& layout, const Token& token);

	// Helper: After parsing template arguments for a base class specifier, consume
	// optional ::member type access and ... pack expansion in the correct order.
	// Centralizes the parsing so all call sites get consistent behavior.
	// Returns std::nullopt if '::' is found but not followed by an identifier (parse error).
	std::optional<BaseClassPostTemplateInfo> consume_base_class_qualifiers_after_template_args();
	std::vector<QualifiedTypeMemberAccess> buildQualifiedTypeMemberChain(std::string_view member_chain) const;
	const TypeInfo* resolveBaseClassMemberTypeChain(std::string_view base_class_name, std::span<const QualifiedTypeMemberAccess> member_type_chain);
	const TypeInfo* resolveBaseClassMemberTypeChain(
		std::string_view base_class_name, std::span<const QualifiedTypeMemberAccess> member_type_chain, const TypeInfo* bound_owner);

	// Helper: Build TemplateArgumentNodeInfo vector from parsed template args and AST nodes.
	// Shared across all base class deferral sites.
	static std::vector<TemplateArgumentNodeInfo> build_template_arg_infos(
		std::span<const TemplateTypeArg> template_args,
		std::span<const ASTNode> template_arg_nodes);

	// Helper: Parse base class list for a member struct template (already consumed ':').
	// All base classes are stored as deferred entries since the struct is inside a template body.
	ParseResult parse_member_struct_template_base_class_list(
		StructDeclarationNode& struct_ref,
		bool is_class);

	// Helper: Parse an optional access specifier keyword (public/protected/private) at the
	// current position. If one is present it is consumed and the out parameter is updated.
	// Returns true if an access specifier was consumed, false otherwise.
	bool parse_base_access_specifier(AccessSpecifier& out_access) {
		if (!peek().is_keyword())
			return false;
		std::string_view kw = peek_info().value();
		if (kw == "public") {
			out_access = AccessSpecifier::Public;
			advance();
			return true;
		}
		if (kw == "protected") {
			out_access = AccessSpecifier::Protected;
			advance();
			return true;
		}
		if (kw == "private") {
			out_access = AccessSpecifier::Private;
			advance();
			return true;
		}
		return false;
	}

	// Helper: Look up a type alias including inherited ones from base classes
	// Returns the TypeInfo pointer if found, nullptr otherwise
	const TypeInfo* lookup_inherited_type_alias(StringHandle struct_name, StringHandle member_name);
	// Convenience overload for string_view parameters
	const TypeInfo* lookup_inherited_type_alias(std::string_view struct_name, std::string_view member_name) {
		return lookup_inherited_type_alias(
			StringTable::getOrInternStringHandle(struct_name),
			StringTable::getOrInternStringHandle(member_name));
	}

	// Helper: Look up a template function including inherited ones from base classes
	// Returns the vector of all template overloads if found, nullptr otherwise
	// Uses depth limit to prevent infinite recursion in malformed input
	const std::vector<ASTNode>* lookup_inherited_template(StringHandle struct_name, std::string_view template_name, int depth = 0);
	// Helper: Build 'owner::member' as an interned handle for member alias/template lookup.
	StringHandle buildQualifiedMemberNameHandle(StringHandle owner_name, StringHandle member_name) const;
	// Helper: Resolve direct member-template name on owner/pattern/primary-template fallback.
	std::string_view lookup_direct_member_template_name(StringHandle owner_name, StringHandle member_name) const;
	// Helper: Resolve an alias/class member-template segment including inherited bases.
	// Returns the qualified template name to materialize, or empty when not found.
	std::string_view lookup_inherited_member_template_name(StringHandle struct_name, StringHandle member_name, int depth);
	std::string_view lookup_direct_member_variable_template_name(StringHandle owner_name, StringHandle member_name);
	std::string_view lookup_inherited_member_variable_template_name(StringHandle struct_name, StringHandle member_name, int depth);
	// Convenience overload for string_view parameters
	const std::vector<ASTNode>* lookup_inherited_template(std::string_view struct_name, std::string_view template_name, int depth = 0) {
		return lookup_inherited_template(
			StringTable::getOrInternStringHandle(struct_name),
			template_name,
			depth);
	}

	// Substitute template parameter in a type specification
	// Handles complex transformations like const T& -> const int&, T* -> int*, etc.
	TypeIndex substitute_template_parameter(
		const TypeSpecifierNode& original_type,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);
	TypeIndex substitute_template_parameter(const TypeSpecifierNode& original_type, std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args, bool expand_direct_type_packs);

	enum class DependentAliasResolutionStatus {
		NotApplicable,
		Resolved,
		StillDependent
	};
	const TypeInfo* resolveDependentMemberTypeSemantic(
		const TypeInfo& dependent_type_info,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args,
		StringHandle current_owner_type_name);
	DependentAliasResolutionStatus resolveDependentMemberAlias(
		ASTNode& type_node,
		std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args);

	// Lookup symbol with template parameter checking
	std::optional<ASTNode> lookup_symbol_with_template_check(StringHandle identifier);
	const FunctionDeclarationNode* trySelectUnambiguousParserReturnTypeHint(
		std::span<const ASTNode> overloads) const;

	void filterPhase1OrdinaryFunctionOverloads(std::vector<ASTNode>& overloads) {
		const TemplateDefinitionLookupContext* definition_context =
			current_template_definition_lookup_context_;
		const SourceLocation cutoff_location =
			definition_context != nullptr && definition_context->is_valid()
			? definition_context->definitionLocation()
			: SourceLocation::fromParts(phase1_cutoff_line_, 0, phase1_cutoff_file_idx_);
		const size_t cutoff_line =
			cutoff_location.line;
		const size_t cutoff_file_idx =
			cutoff_location.file_index;
		const size_t cutoff_column =
			cutoff_location.column;
		if (cutoff_line == 0) {
			return;
		}
		auto declaration_is_after_definition = [&](const Token& decl_tok) {
			if (decl_tok.file_index() != cutoff_file_idx) {
				return false;
			}
			// Before comparing source lines, verify both map to the same source file.
			// token.file_index_ is set from current_file_index_ at lex time and can be
			// stale (e.g. if the line_map_ was exhausted when the token was created,
			// current_file_index_ stays at whatever file was last mapped, causing tokens
			// from different source files to share the same file_index_ value).
			// getSourceFileIndex() reads the line_map_ directly by preprocessed line,
			// giving the authoritative source-file attribution.  If the declaration and
			// the template-definition cutoff belong to different source files they cannot
			// be ordered by source-line number, so conservatively say "not after".
			size_t decl_src_file = lexer_.getSourceFileIndex(decl_tok.line());
			size_t cutoff_src_file = lexer_.getSourceFileIndex(cutoff_line);
			if (decl_src_file != SIZE_MAX && cutoff_src_file != SIZE_MAX &&
				decl_src_file != cutoff_src_file) {
				return false;
			}
			size_t decl_src_line = lexer_.getSourceLine(decl_tok.line());
			size_t cutoff_src_line = lexer_.getSourceLine(cutoff_line);
			if (decl_src_line > 0 && cutoff_src_line > 0) {
				if (decl_src_line != cutoff_src_line) {
					return decl_src_line > cutoff_src_line;
				}
			} else if (decl_tok.line() != cutoff_line) {
				return decl_tok.line() > cutoff_line;
			}
			return cutoff_column != 0 && decl_tok.column() > cutoff_column;
		};
		overloads.erase(
			std::remove_if(
				overloads.begin(),
				overloads.end(),
				[&](const ASTNode& overload) {
					if (overload.is<FunctionDeclarationNode>()) {
						return declaration_is_after_definition(
							overload.as<FunctionDeclarationNode>().decl_node().identifier_token());
					}
					if (overload.is<TemplateFunctionDeclarationNode>()) {
						return declaration_is_after_definition(
							overload.as<TemplateFunctionDeclarationNode>().function_decl_node().decl_node().identifier_token());
					}
					return false;
				}),
			overloads.end());
	}

	std::optional<ParseResult> tryQualifiedPhase1Lookup(
		const QualifiedIdentifierNode& qual_id,
		std::string_view display_name,
		const std::optional<TemplateArgumentVector>& template_args,
		bool has_deferred_qualified_call_args,
		const std::vector<TypeSpecifierNode>& arg_types,
		const ChunkedVector<ASTNode>& arguments,
		std::optional<ASTNode>& identifierType);

	bool hasActiveTemplateParameters() const {
		return !current_template_params_.empty();
	}

	bool isTemplateBodyWithActiveParameters() const {
		return parsing_template_depth_ > 0 && hasActiveTemplateParameters();
	}

	bool isTemplateParameterTrackingActive() const {
		return parsing_template_depth_ > 0 || hasActiveTemplateParameters();
	}

	bool isTemplateClassOrActiveParameters() const {
		return parsing_template_class_ || hasActiveTemplateParameters();
	}

	bool isDependentTemplateContext() const {
		return parsing_template_class_ || isTemplateParameterTrackingActive();
	}

	const TemplateParamNameVector& currentTemplateParamNames() const {
		return current_template_params_.names;
	}

	size_t currentTemplateParamCount() const {
		return current_template_params_.size();
	}

	std::optional<TemplateParameterKind> currentTemplateParamKind(StringHandle param_name) const {
		return current_template_params_.kindOf(param_name);
	}

	const TemplateParameterNode* currentExplicitTemplateArgumentTargetParam(size_t arg_index) const {
		if (current_explicit_template_arg_target_params_.empty()) {
			return nullptr;
		}
		if (arg_index < current_explicit_template_arg_target_params_.size()) {
			return &current_explicit_template_arg_target_params_[arg_index];
		}
		const TemplateParameterNode& last_param = current_explicit_template_arg_target_params_.back();
		if (last_param.is_variadic()) {
			return &last_param;
		}
		return nullptr;
	}

	bool currentExplicitTemplateArgumentRejectsValueLike(size_t arg_count) const {
		const TemplateParameterNode* target_param = currentExplicitTemplateArgumentTargetParam(arg_count);
		return target_param != nullptr && target_param->kind() != TemplateParameterKind::NonType;
	}

	std::optional<TypeCategory> currentTemplateParamNonTypeCategory(StringHandle param_name) const {
		return current_template_params_.nonTypeCategoryOf(param_name);
	}

	void setCurrentTemplateParamNames(const TemplateParamNameVector& param_names) {
		current_template_params_.setNames(param_names);
	}

	void setCurrentTemplateParamNames(TemplateParamNameVector&& param_names) {
		current_template_params_.setNames(std::move(param_names));
	}

	void setCurrentTemplateParameters(const TemplateParamNameVector& param_names,
									  const TemplateParameterKindVector& param_kinds) {
		current_template_params_.setNamesAndKinds(param_names, param_kinds);
	}

	void setCurrentTemplateParameters(TemplateParamNameVector&& param_names,
									  TemplateParameterKindVector&& param_kinds) {
		current_template_params_.setNamesAndKinds(std::move(param_names), std::move(param_kinds));
	}

	void setCurrentTemplateParameters(
		const TemplateParamNameVector& param_names,
		const TemplateParameterKindVector& param_kinds,
		const TemplateTypeCategoryVector& non_type_categories) {
		current_template_params_.setNamesKindsAndCategories(param_names, param_kinds, non_type_categories);
	}

	void setCurrentTemplateParameters(
		TemplateParamNameVector&& param_names,
		TemplateParameterKindVector&& param_kinds,
		TemplateTypeCategoryVector&& non_type_categories) {
		current_template_params_.setNamesKindsAndCategories(
			std::move(param_names),
			std::move(param_kinds),
			std::move(non_type_categories));
	}

	void clearCurrentTemplateParameters() {
		current_template_params_.clear();
		active_template_decl_id_ = {};
	}

	void stampActiveTemplateParameterDecl(TypeSpecifierNode& type_spec, StringHandle param_name) {
		// No published primary class template yet (parameter-list parse, function
		// templates, and member templates under unpublished enclosing classes).
		// Member primaries under published classes or primary class templates set
		// active_template_decl_id_ while their body is parsed. Stamping is a no-op
		// when that id is empty.
		if (!active_template_decl_id_) {
			return;
		}
		// Names-only tracking leaves kinds empty and historically means Type.
		// When kinds are present, only type parameters get TemplateParameter TypeIds.
		const auto kind = currentTemplateParamKind(param_name);
		if (kind.has_value() && *kind != TemplateParameterKind::Type) {
			return;
		}
		if (const auto binding = current_template_params_.publishedBindingOf(param_name);
			binding.has_value()) {
			type_spec.set_template_parameter_decl(binding->template_decl, binding->parameter_index);
			return;
		}
		// A member template's own parameter (a member function template parsed under
		// a published enclosing class template) has no published binding yet. Stamp
		// it provisionally with the enclosing identity and nearest index;
		// stampPublishedFunctionTemplateParameters replaces it once the member's own
		// TemplateDeclId is published.
		const auto index = current_template_params_.indexOf(param_name);
		if (!index.has_value()) {
			throw InternalError("stamp template param: name missing from active parameter list");
		}
		type_spec.set_template_parameter_decl(active_template_decl_id_, *index);
	}

	void bindCurrentUnpublishedTemplateParameters(TemplateDeclId template_decl) {
		current_template_params_.bindUnpublishedParameters(template_decl);
	}

	// Retroactive type-parameter stamping for published free function templates.
	// The function name parses after the return type, so active_template_decl_id_
	// is empty while the declaration parses; publication then happens after the
	// declaration. This pass stamps return-type and parameter specifiers that
	// carry the template-parameter identity with the published TemplateDeclId and
	// the matching Type-kind parameter index. No-op for non-type parameters,
	// already-stamped specifiers, and anything without the identity key.
	void stampPublishedFunctionTemplateParameters(TemplateFunctionDeclarationNode& template_decl);

	// Publish a nested class EntityId under the enclosing class-owned OwnerId
	// resolved from the struct-parsing context stack (back() is the current
	// class; the owner candidate sits at size-2). Non-definition publication
	// happens before the nested body parse so in-body member class/function
	// templates can publish during it; the complete-definition epoch passes
	// is_definition=true to merge the definition flag. Fail-closed: missing
	// enclosing EntityId, local/anonymous classes, and rejected publication
	// leave the node unpublished for the lazy enclosing-epoch fallback.
	void tryPublishNestedClassIdentity(StructDeclarationNode& nested, bool is_definition);

	// Stamp class-template specializations when the primary already published a
	// TemplateDeclId. Type arguments, stampable literal NTTP ExpressionNodes
	// (bool / integral NumericLiteral), concrete published primary-class
	// template-template arguments, active dependent template-template parameters
	// of published namespace/global class templates, explicit dependent NTTP
	// expressions, and explicit concrete final type packs are accepted; dependent
	// packs / other template-template arguments / NTTP forms, unpublished
	// nested/member templates, and incomplete default fill remain no-ops. Broken
	// parameter shape ICEs.
	void tryStampTypeOnlyClassTemplateSpecialization(
		TypeSpecifierNode& type_spec,
		StringHandle primary_template_name,
		std::span<const TemplateTypeArg> filled_args,
		std::span<const ASTNode> argument_syntax_nodes);

	// Stamp dependent-member chains rooted in a published type parameter.
	// Plain segments use DependentName; type-only template-id segments use
	// DependentTemplateMember. No-op for unpublished templates, non-type owners,
	// other qualifier families, NTTP/pack/template-template args, or any argument
	// that does not import Supported. ::template is ignored. Does not recover
	// identity from flat TypeIndex names.
	void tryStampDependentMemberChain(
		TypeSpecifierNode& type_spec,
		StringHandle owner_param_name,
		const TypeInfo::DependentQualifiedNameRecord& record,
		std::span<const TypeSpecifierNode> member_template_arg_syntax);

	// Stamp Primary<Args>::member chains whose owner is a published
	// class-template primary under DependentInstantiation, CurrentInstantiation,
	// or UnknownSpecialization classification. Builds the Spec qualifier from
	// captured type / literal-NTTP arg syntax (or filled type args), then walks
	// plain and type-only member template-id segments. owner_kind stays parse
	// metadata; structural identity is Spec-rooted. No-op for TemplateParameter
	// owners, unpublished primaries, packs, dependent NTTP, or member template-ids
	// without captured type-only syntax.
	void tryStampDependentInstantiationMemberChain(
		TypeSpecifierNode& type_spec,
		StringHandle primary_template_name,
		std::span<const TemplateTypeArg> filled_args,
		std::span<const ASTNode> argument_syntax_nodes,
		const TypeInfo::DependentQualifiedNameRecord& record,
		std::span<const TypeSpecifierNode> member_template_arg_syntax);

	// Walk member_chain from an already-built qualifier TypeId. The syntax span is
	// flattened in member-template-id order; each member consumes its recorded
	// TemplateArgInfoVector size. A valid member_alias_owner publishes the first
	// member template-id with its alias TemplateDeclId when the owner chain has a
	// published member alias of that name; otherwise the member stays an
	// unresolved DependentTemplateMember.
	void stampDependentMemberChainFromQualifier(
		TypeSpecifierNode& type_spec,
		TypeId qualifier,
		OwnerId member_alias_owner,
		const TypeInfo::DependentQualifiedNameRecord& record,
		std::span<const TypeSpecifierNode> member_template_arg_syntax);

	// Reconstruct T::Foo<Args>::tail from a qualified name whose last identifier
	// carried the explicit argument list. Trailing members must be plain; any
	// later template-id without captured type-only syntax leaves the specifier
	// unstamped. Non-type argument syntax is a no-op, never an ICE.
	void tryStampTypeParamOwnedMemberTemplateId(
		TypeSpecifierNode& type_spec,
		std::string_view qualified_name,
		std::span<const ASTNode> last_member_arg_nodes,
		const TypeInfo::DependentQualifiedNameRecord* trailing_members);

	void pushCurrentTemplateParamName(StringHandle param_name) {
		current_template_params_.pushName(param_name);
	}

	void pushCurrentTemplateParameter(
		StringHandle param_name,
		TemplateParameterKind param_kind,
		TypeCategory non_type_category) {
		current_template_params_.pushParameter(param_name, param_kind, non_type_category);
	}

	ActiveTemplateParameterState& currentTemplateParamState() {
		return current_template_params_;
	}

	const ActiveTemplateParameterState& currentTemplateParamState() const {
		return current_template_params_;
	}

	// Unified symbol lookup that automatically provides template parameters when parsing templates
	std::optional<ASTNode> lookup_symbol(StringHandle identifier) const {
		if (isTemplateBodyWithActiveParameters()) {
			return gSymbolTable.lookup(identifier, gSymbolTable.get_current_scope_handle(), &currentTemplateParamNames());
		} else {
			return gSymbolTable.lookup(identifier);
		}
	}

	// If an argument is a plain identifier naming an array declaration,
	// preserve its bounds for context-dependent conversion or deduction.
	void applyIdentifierArgumentArrayBounds(const ASTNode& arg_node, TypeSpecifierNode& arg_type_node);

	// Check if a template name is a template-template parameter in the current template context
	bool isTemplateTemplateParameter(StringHandle template_name_handle) const;

	// Build an interned placeholder name for TTP instantiation.
	StringHandle buildTTPPlaceholderName(std::string_view ttp_name, std::span<const TemplateTypeArg> template_args);

	// Create a QualifiedIdentifierNode for a TTP-qualified expression like W<int>::id
	ParseResult buildTTPQualifiedIdentifier(StringHandle ttp_placeholder_name);

	// Overload for qualified lookups with namespace path strings
	std::optional<ASTNode> lookup_symbol_qualified(std::span<const StringType<>> namespaces, std::string_view identifier) const {
		if (isTemplateBodyWithActiveParameters()) {
				// For qualified lookups, we still need template params for the base lookup
				// But qualified lookups are less common in template bodies
			return gSymbolTable.lookup_qualified(namespaces, identifier);
		} else {
			return gSymbolTable.lookup_qualified(namespaces, identifier);
		}
	}

		// Overload for qualified lookups with NamespaceHandle
	std::optional<ASTNode> lookup_symbol_qualified(NamespaceHandle namespace_handle, std::string_view identifier) const {
		return gSymbolTable.lookup_qualified(namespace_handle, identifier);
	}

		// Helper to get DeclarationNode from a symbol that could be either DeclarationNode or VariableDeclarationNode
		// Returns nullptr if the symbol is neither type
	static const DeclarationNode* get_decl_from_symbol(const ASTNode& symbol) {
		if (symbol.is<DeclarationNode>()) {
			return &symbol.as<DeclarationNode>();
		} else if (symbol.is<VariableDeclarationNode>()) {
			return &symbol.as<VariableDeclarationNode>().declaration();
		}
		return nullptr;
	}

	static DeclarationNode* get_decl_from_symbol_mut(ASTNode& symbol) {
		return const_cast<DeclarationNode*>(get_decl_from_symbol(symbol));
	}

		// Create an IdentifierNode and perform ordinary unqualified lookup to classify its binding.
		// Non-const because it may call instantiateLazyStaticMember.
		// Returns Unresolved when the name cannot be classified (template-dependent names,
		// 'this', unknown identifiers, etc.). Safe to call for any token; the Unresolved
		// fallback preserves all existing codegen behaviour.
	IdentifierNode createBoundIdentifier(Token token) {
		IdentifierNode node(token);

			// In template bodies with active template parameters, names may be dependent.
		auto sym = lookup_symbol(token.handle());

			// Lambda capture bindings: check lambda_capture_stack_ for explicit captures
		if (sym.has_value() && sym->is<DeclarationNode>()) {
			auto scope_type = gSymbolTable.get_scope_type_of_symbol(token.value());
			bool is_local = scope_type.has_value() &&
							scope_type != ScopeType::Global && scope_type != ScopeType::Namespace;
			if (is_local && !lambda_capture_stack_.empty()) {
				auto cap_it = lambda_capture_stack_.back().find(token.handle());
				if (cap_it != lambda_capture_stack_.back().end()) {
					if (cap_it->second == LambdaCaptureNode::CaptureKind::ByValue)
						node.set_binding(IdentifierBinding::CapturedByValue);
					else if (cap_it->second == LambdaCaptureNode::CaptureKind::ByReference)
						node.set_binding(IdentifierBinding::CapturedByRef);
					return node;
				}
			}
		}
		if (sym.has_value() && sym->is<VariableDeclarationNode>()) {
			const auto& var_decl = sym->as<VariableDeclarationNode>();
			auto scope_type = gSymbolTable.get_scope_type_of_symbol(token.value());
			bool is_local = scope_type.has_value() &&
							scope_type != ScopeType::Global && scope_type != ScopeType::Namespace;
			if (is_local && var_decl.storage_class() != StorageClass::Static && !lambda_capture_stack_.empty()) {
				auto cap_it = lambda_capture_stack_.back().find(token.handle());
				if (cap_it != lambda_capture_stack_.back().end()) {
					if (cap_it->second == LambdaCaptureNode::CaptureKind::ByValue)
						node.set_binding(IdentifierBinding::CapturedByValue);
					else if (cap_it->second == LambdaCaptureNode::CaptureKind::ByReference)
						node.set_binding(IdentifierBinding::CapturedByRef);
					return node;
				}
			}
		}

			// Helper lambdas for member context binding
		auto bindStaticMemberFromStructInfo = [&](const StructTypeInfo* struct_info) -> bool {
			if (!struct_info)
				return false;
			StringHandle member_handle = token.handle();
			instantiateLazyStaticMember(struct_info->name, member_handle);
			auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(member_handle);
			if (!static_member || !owner_struct)
				return false;
			bool is_template_member_context = isTemplateBodyWithActiveParameters();
			if (is_template_member_context && owner_struct != struct_info)
				return false;
			node.set_binding(IdentifierBinding::StaticMember);
			node.set_resolved_name(StringTable::getOrInternStringHandle(
				StringBuilder().append(owner_struct->getName()).append("::"sv).append(member_handle).commit()));
			return true;
		};

		auto bindNonStaticMemberFromContext = [&](TypeIndex struct_type_index, const StructTypeInfo* local_struct_info) -> bool {
			const StructTypeInfo* current_struct_info = local_struct_info;
			if (!current_struct_info) {
				if (const TypeInfo* ti = tryGetTypeInfo(struct_type_index))
					current_struct_info = ti->getStructInfo();
			}
			if (!current_struct_info)
				return false;
			bool is_template_member_context = isTemplateBodyWithActiveParameters();
				// When parsing a template body and the struct has dependent (deferred) base classes,
				// skip gLazyMemberResolver which traverses concrete base classes — a dependent base
				// may also provide the same name, making eager binding to a concrete base incorrect
				// (C++20 [temp.res]/2: dependent names must not be bound at first-phase parse time).
				// Only own-declared members are safe to bind eagerly; names inherited from concrete
				// bases stay Unresolved so codegen's runtime lookup handles them at instantiation.
			bool skip_base_traversal = is_template_member_context && current_struct_info->has_deferred_base_classes;
			if (!skip_base_traversal && tryGetTypeInfo(struct_type_index)) {
				auto member_result = FlashCpp::gLazyMemberResolver.resolve(struct_type_index, token.handle());
				if (!member_result)
					return false;
				if (is_template_member_context && member_result.owner_struct != current_struct_info)
					return false;
				node.set_binding(IdentifierBinding::NonStaticMember);
				return true;
			}
			for (const auto& member : current_struct_info->members) {
				if (member.getName() == token.handle()) {
					node.set_binding(IdentifierBinding::NonStaticMember);
					return true;
				}
			}
			return false;
		};

		auto tryBindMemberContext = [&]() -> bool {
			if (!member_function_context_stack_.empty()) {
				const auto& member_ctx = member_function_context_stack_.back();
				const StructTypeInfo* struct_info = member_ctx.local_struct_info;
				if (!struct_info) {
					if (const TypeInfo* ti = tryGetTypeInfo(member_ctx.struct_type_index))
						struct_info = ti->getStructInfo();
				}
				if (bindStaticMemberFromStructInfo(struct_info))
					return true;
				if (member_ctx.has_implicit_this &&
					bindNonStaticMemberFromContext(member_ctx.struct_type_index, member_ctx.local_struct_info))
					return true;
			}
			if (!struct_parsing_context_stack_.empty()) {
				const auto& struct_ctx = struct_parsing_context_stack_.back();
				const StructTypeInfo* struct_info = struct_ctx.local_struct_info;
				if (!struct_info) {
					auto struct_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_ctx.struct_name));
					if (struct_it != getTypesByNameMap().end()) {
						struct_info = struct_it->second->getStructInfo();
					}
				}
				if (bindStaticMemberFromStructInfo(struct_info))
					return true;
				TypeIndex struct_type_index{};
				if (!struct_ctx.struct_name.empty()) {
					auto struct_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_ctx.struct_name));
					if (struct_it != getTypesByNameMap().end()) {
						struct_type_index = struct_it->second->type_index_;
					}
				}
				if (bindNonStaticMemberFromContext(struct_type_index, struct_ctx.local_struct_info))
					return true;
			}
			return false;
		};

		if (!sym.has_value()) {
				// Not found in symbol table -> check member context
			if (tryBindMemberContext())
				return node;
			return node; // Unresolved
		}

			// Template parameter reference
		if (sym->is<TemplateParameterReferenceNode>()) {
			node.set_binding(IdentifierBinding::TemplateParameter);
			return node;
		}

			// Helper: record a Phase 1 violation if this declaration was added after
			// the template body opening brace (C++20 [temp.res]/9).
		auto checkPhase1 = [&](const Token& decl_tok) {
			if (phase1_cutoff_line_ > 0 && !phase1_violation_token_.has_value() &&
				decl_tok.file_index() == phase1_cutoff_file_idx_) {
				// Use source line numbers for the comparison, not preprocessed line numbers.
				// Preprocessed line numbers can be misleading when a header is included multiple
				// times (even if guarded) or when forward declarations are created during template
				// reparsing.  Source line numbers within the same file are always correctly ordered.
				// When source line lookup fails (returns 0, e.g. no line_map in unit tests),
				// fall back to comparing preprocessed line numbers to preserve Phase 1 checking.
				size_t decl_src_line = lexer_.getSourceLine(decl_tok.line());
				size_t cutoff_src_line = lexer_.getSourceLine(phase1_cutoff_line_);
				bool violation = (decl_src_line > 0 && cutoff_src_line > 0)
					? decl_src_line > cutoff_src_line
					: decl_tok.line() > phase1_cutoff_line_;
				if (violation) {
					phase1_violation_token_ = token;
				}
			}
		};

			// Function or function-template -> Function binding
		if (sym->is<FunctionDeclarationNode>() || sym->is<TemplateFunctionDeclarationNode>()) {
			if (sym->is<FunctionDeclarationNode>()) {
				checkPhase1(sym->as<FunctionDeclarationNode>().decl_node().identifier_token());
			} else {
				checkPhase1(sym->as<TemplateFunctionDeclarationNode>().function_decl_node().decl_node().identifier_token());
			}
			node.set_binding(IdentifierBinding::Function);
			return node;
		}

			// DeclarationNode
		if (sym->is<DeclarationNode>()) {
			const auto& decl = sym->as<DeclarationNode>();
				// Check if this DeclarationNode is actually an enumerator constant
				// (unscoped enum values are registered as DeclarationNode with Type::Enum).
				// Variables/parameters of enum type are also DeclarationNode with Type::Enum,
				// so we must verify via EnumTypeInfo::findEnumerator before classifying.
			{
				const auto& ts = decl.type_specifier_node();
				if (ts.category() == TypeCategory::Enum && !ts.is_reference() && ts.runtime_pointer_depth() == 0) {
					if (const TypeInfo* ti = tryGetTypeInfo(ts.type_index())) {
						const EnumTypeInfo* enum_info = ti->getEnumInfo();
						if (enum_info && enum_info->findEnumerator(token.handle())) {
							node.set_binding(IdentifierBinding::EnumConstant);
							return node;
						}
					}
				}
			}
			auto scope_type = gSymbolTable.get_scope_type_of_symbol(token.value());
			bool is_global_scope = (scope_type == ScopeType::Global || scope_type == ScopeType::Namespace);
			if (is_global_scope && tryBindMemberContext())
				return node;
			if (is_global_scope) {
				checkPhase1(decl.identifier_token());
				node.set_binding(IdentifierBinding::Global);
			} else if (scope_type.has_value()) {
				node.set_binding(IdentifierBinding::Local);
			}
			return node;
		}

			// VariableDeclarationNode
		if (sym->is<VariableDeclarationNode>()) {
			const auto& var_decl = sym->as<VariableDeclarationNode>();
			auto scope_type = gSymbolTable.get_scope_type_of_symbol(token.value());
			bool is_global_scope = (scope_type == ScopeType::Global || scope_type == ScopeType::Namespace);
			if (is_global_scope && tryBindMemberContext())
				return node;
			if (is_global_scope) {
				checkPhase1(var_decl.declaration().identifier_token());
				node.set_binding(IdentifierBinding::Global);
			} else if (scope_type.has_value()) {
				if (var_decl.storage_class() == StorageClass::Static) {
					node.set_binding(IdentifierBinding::StaticLocal);
				} else {
					node.set_binding(IdentifierBinding::Local);
				}
			}
			return node;
		}

			// EnumeratorNode
		if (sym->is<EnumeratorNode>()) {
			node.set_binding(IdentifierBinding::EnumConstant);
			return node;
		}

		return node; // Unresolved for other symbol types
	}

	SaveHandle save_token_position();
	void restore_token_position(SaveHandle handle, const std::source_location location = std::source_location::current());
	void restore_lexer_position_only(SaveHandle handle);	 // Restore lexer without erasing AST nodes
	void discard_saved_token(SaveHandle handle);
	void restoreAndDiscardTokenPosition(SaveHandle handle);

		// Helper for delayed parsing
	void skip_balanced_braces();	 // Skip over a balanced brace block
	void skip_balanced_parens();	 // Skip over a balanced parentheses block
	void skip_balanced_delimiters(TokenKind open, TokenKind close);	// Generic balanced delimiter skip
	void skip_template_arguments();	// Skip over template arguments <...>
	void skip_qualified_name_parts();  // Skip namespace-qualified name parts (e.g., ::Class after 'ns')
	std::string_view consume_qualified_name_suffix(std::string_view base_name);	// Same but builds and returns full qualified name
	void skip_constructor_member_initializer_list();	 // Skip constructor member-initializer-list after ':'
	void skip_member_declaration_to_semicolon();	 // Skip member declaration until ';' or end of struct
	void skip_function_body();  // Skip over '{...}' or function-try-block 'try {...} catch...'
	void skip_catch_clauses();  // Skip over one or more 'catch(...){}' clauses

		// Finalize an out-of-line static member variable definition.
		// Sets the initializer on the member and returns a VariableDeclarationNode.
		// When init_expr is std::nullopt, creates a zero literal from the member's type (empty brace init).
	ParseResult finalize_static_member_init(StructStaticMember* static_member,
											std::optional<ASTNode> init_expr,
											DeclarationNode& decl_node,
											const Token& name_token,
											ScopedTokenPosition& saved_position);
	// Validate that an out-of-line static data-member definition names the same
	// object type as the in-class declaration it completes.
	bool staticMemberDefinitionTypeMatches(const StructStaticMember& member, DeclarationNode& definition_decl, bool definition_is_constexpr);

		// Parse a function type parameter list for template argument parsing
		// Parses types separated by commas, handling pack expansion (...), C-style varargs,
		// and pointer/reference modifiers. Used for bare function types and function pointer types.
		// Returns true if parsing succeeded and ')' was NOT consumed (caller must consume it).
	bool parse_function_type_parameter_list(std::vector<FunctionType>& out_param_types, bool& out_is_variadic);

		// Helper to update angle bracket depth for template parsing
		// Handles both '>' (decrement by 1) and '>>' (decrement by 2) for nested templates
	inline void update_angle_depth(std::string_view tok, int& angle_depth) {
		if (tok == "<") {
			angle_depth++;
		} else if (tok == ">>") {
			angle_depth -= 2;  // Handle nested templates (e.g., vector<vector<int>>)
		} else if (tok == ">") {
			angle_depth--;
		}
	}

		// TokenKind-based overload — avoids string comparison
	inline void update_angle_depth(TokenKind kind, int& angle_depth) {
		if (kind == tok::Less) {
			angle_depth++;
		} else if (kind == tok::ShiftRight) {
			angle_depth -= 2;
		} else if (kind == tok::Greater) {
			angle_depth--;
		}
	}
};

struct TypedNumeric {
	TypeCategory type = TypeCategory::Int;
	TypeQualifier typeQualifier = TypeQualifier::None;
	unsigned char sizeInBits = 0;
	NumericLiteralValue value = 0ULL;
};

// =============================================================================
// FunctionParsingScopeGuard constructor/destructor inline implementations
// (defined here because they need access to Parser internals)
// =============================================================================

inline FlashCpp::FunctionParsingScopeGuard::FunctionParsingScopeGuard(
	Parser& parser,
	bool has_member_context,
	bool inject_this,
	StructDeclarationNode* struct_node,
	StringHandle struct_name,
	TypeIndex struct_type_index,
	std::span<const ASTNode> params,
	const FunctionDeclarationNode* current_function)
	: parser_(parser), scope_(ScopeType::Function), pop_member_ctx_(has_member_context), saved_function_(parser.current_function_),
	  member_context_stack_size_after_push_(parser.member_function_context_stack_.size() + (has_member_context ? 1u : 0u)) {
	parser_.current_function_ = current_function;
	if (has_member_context) {
		parser_.setup_member_function_context(struct_node, struct_name, struct_type_index, inject_this);
	}
	parser_.register_parameters_in_scope(params);
}

inline FlashCpp::FunctionParsingScopeGuard::~FunctionParsingScopeGuard() {
	// A frontend rollback can truncate this frame. Only pop the frame this guard
	// actually pushed; otherwise leave the restored baseline untouched.
	if (pop_member_ctx_ && parser_.member_function_context_stack_.size() == member_context_stack_size_after_push_) {
		parser_.member_function_context_stack_.pop_back();
	}
	parser_.current_function_ = saved_function_;
	// scope_ auto-exits the symbol table scope in its own destructor
}
