#pragma once

#include "ArenaDomains.h"
#include "ChunkedAnyVector.h"
#include "ChunkedString.h"
#include "CanonicalTypes.h"
#include "CompileError.h"
#include "DeclarationBuilder.h"
#include "DependentExpressionTable.h"
#include "FrontendIds.h"
#include "IRTypes_Registers.h"
#include "InlineVector.h"
#include "Log.h"
#include "ScopeRecord.h"
#include "SemanticTypes.h"
#include "StringTable.h"
#include "SyntaxAstTelemetry.h"
#include "TemplateDeclTable.h"
#include "TemplateRegistry_Types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

class SymbolTable;
class Parser;
class SemanticAnalysis;
class FrontendContext;

// Measured against the array-alias regressions: the largest alias is
// Tracked[8] with bound 2 (16 leaves), so 64 leaves per chunk gives headroom
// for common array aliases while keeping each chunk compact.
inline constexpr uint32_t kNewExpressionInitializerLeafChunkSize = 64;

// Argument handles per leaf are measured at three or fewer in the alias
// regressions; 32 per chunk keeps the small-record arena compact.
inline constexpr uint32_t kNewExpressionInitializerArgumentChunkSize = 32;

// Exit ExprIds per NRVO fact: the test corpus maxes at 18 returns in one
// top-level function body, so 32 per chunk covers that with headroom.
inline constexpr uint32_t kNrvoExitExprChunkSize = 32;

template <typename T>
void journalLegacyAstOwnerRewrite(T& owner);

// Boundary-1 telemetry collected by FrontendContext. Fixed-width fields keep
// the report stable across LP64 and LLP64 builds. The snapshot is a detached
// value: it copies the context-owned counters and the already-existing string
// table and InlineVector counters at collection time, so it adds no global
// state and remains valid after the context is destroyed.
struct FrontendTelemetrySnapshot {
	std::array<DomainByteStats, 4> domain_bytes{};
	uint64_t scope_records = 0;
	uint64_t scope_arena_used_bytes = 0;
	uint64_t scope_arena_reserved_bytes = 0;
	uint64_t declaration_records = 0;
	uint64_t entity_records = 0;
	uint64_t declaration_arena_used_bytes = 0;
	uint64_t declaration_arena_reserved_bytes = 0;
	uint64_t entity_arena_used_bytes = 0;
	uint64_t entity_arena_reserved_bytes = 0;
	uint64_t syntax_objects = 0;
	std::array<uint64_t, static_cast<std::size_t>(SyntaxAstFamily::Count)> syntax_family_counts{};
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> declaration_kind_counts{};
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> entity_kind_counts{};
	uint64_t canonical_type_records = 0;
	uint64_t dependent_expression_records = 0;
	uint64_t semantic_expression_result_records = 0;
	uint64_t template_declaration_records = 0;
	uint64_t string_table_entries = 0;
	uint64_t string_table_spelling_bytes = 0;
	uint64_t inline_vector_spills = 0;
	std::array<uint64_t, static_cast<std::size_t>(FlashCpp::InlineVectorSpillFamily::Count)> inline_vector_family_spills{};
};

// Type IDs share the semantic pass lifetime of expression SemanticSlots. The
// symbol is an emission key, not declaration identity. Declaring TypeId selects
// the declaration bridge; no reference into the growable record arena escapes.
struct BinaryOperatorCallTarget {
	StringHandle symbol;
	CanonicalTypeId return_type;
	std::array<CanonicalTypeId, 2> parameter_types{};
	// Provisional AST selections and synthesized range comparisons share the
	// same emission bridge. A nonzero declaring type selects the member arm.
	union {
		const StructMemberFunction* member_overload = nullptr;
		const FunctionDeclarationNode* free_function_overload;
	};
	TypeId declaring_type{};
};

static_assert(sizeof(BinaryOperatorCallTarget) == 32);

struct LegacyQualifiedIdentifierRewrite {
	QualifiedIdentifierNode* node = nullptr;
	std::optional<QualifiedIdentifierNode> snapshot;
};

struct LegacyOuterTemplateBindingRewrite {
	void* owner = nullptr;
	TemplateParamNameVector* names = nullptr;
	TemplateArgInfoVector* args = nullptr;
	const TemplateEnvironmentSnapshotNode** snapshot_node = nullptr;
	std::optional<TemplateParamNameVector> names_snapshot;
	std::optional<TemplateArgInfoVector> args_snapshot;
	const TemplateEnvironmentSnapshotNode* snapshot_node_value = nullptr;
};

struct LegacyStructDeclarationRewrite {
	StructDeclarationNode* owner = nullptr;
	std::optional<StructDeclarationNode> snapshot;
};

struct LegacyFunctionDeclarationRewrite {
	FunctionDeclarationNode* owner = nullptr;
	std::optional<FunctionDeclarationJournalSnapshot> snapshot;
};

struct LegacyConstructorDeclarationRewrite {
	ConstructorDeclarationNode* owner = nullptr;
	std::optional<ConstructorDeclarationNode> snapshot;
};

struct LegacyDestructorDeclarationRewrite {
	DestructorDeclarationNode* owner = nullptr;
	std::optional<DestructorDeclarationNode> snapshot;
};

struct LegacyDeclarationNodeRewrite {
	DeclarationNode* owner = nullptr;
	std::optional<DeclarationNode> snapshot;
};

struct LegacyEnumDeclarationRewrite {
	EnumDeclarationNode* owner = nullptr;
	std::optional<EnumDeclarationNode> snapshot;
};

struct LegacyTypedefDeclarationRewrite {
	TypedefDeclarationNode* owner = nullptr;
	ScopeId lexical_scope_id{};
};

struct LegacyNamespaceDeclarationRewrite {
	NamespaceDeclarationNode* owner = nullptr;
	size_t declaration_count = 0;
};

struct LegacyAstOwnerRewrite {
	void* owner = nullptr;
	void* snapshot = nullptr;
	void (*restore)(void*, void*) = nullptr;
	void (*destroy)(void*) = nullptr;
};

struct LegacyTemplateFunctionDeclarationRewrite {
	TemplateFunctionDeclarationNode* owner = nullptr;
	std::optional<TemplateFunctionDeclarationNode> snapshot;
};

struct LegacyTemplateClassDeclarationRewrite {
	TemplateClassDeclarationNode* owner = nullptr;
	std::optional<TemplateClassDeclarationNode> snapshot;
};

struct LegacyTemplateAliasDeclarationRewrite {
	TemplateAliasNode* owner = nullptr;
	std::optional<TemplateAliasNode> snapshot;
};

struct LegacyTemplateVariableDeclarationRewrite {
	TemplateVariableDeclarationNode* owner = nullptr;
	std::optional<TemplateVariableDeclarationNode> snapshot;
};

struct LegacyFriendDeclarationRewrite {
	FriendDeclarationNode* owner = nullptr;
	std::optional<FriendDeclarationNode> snapshot;
};

struct LegacyVariableDeclarationRewrite {
	VariableDeclarationNode* owner = nullptr;
	std::optional<VariableDeclarationNode> snapshot;
};

struct LegacyTypeSpecifierRewrite {
	TypeSpecifierNode* owner = nullptr;
	std::optional<TypeSpecifierNode> snapshot;
};

// Stable expression results owned by one FrontendContext. The arena shape
// mirrors SemanticExpressionResults so publication sites keep the same API;
// ExprId remains the 1-based arena index, so a scratch rollback truncates
// publications made after its mark and reuses those IDs on the next parse.
// rollbackFrontendPublicationJournal clears pointer-keyed holders and binary
// facts above the mark first, so a reused ID never aliases a rolled-back fact.
// Nested commits stay provisional until the outer transaction commits.
class TransactionalSemanticExpressionResults {
public:
	static constexpr uint32_t kResultChunkSize = SemanticExpressionResults::kResultChunkSize;
	using Mark = size_t;

	ExprId publish(const SemanticExprInfo& info) {
		if (results_.size() == std::numeric_limits<uint32_t>::max()) {
			throw InternalError("semantic expression result: ExprId overflow");
		}
		results_.push_back(info);
		return ExprId{static_cast<uint32_t>(results_.size())};
	}

	const SemanticExprInfo& get(ExprId id) const {
		if (!id || id.value > results_.size()) {
			throw InternalError("semantic expression result: invalid ExprId");
		}
		return results_[id.value - 1u];
	}

	SemanticExprInfo& getMutable(ExprId id) {
		if (!id || id.value > results_.size()) {
			throw InternalError("semantic expression result: invalid ExprId");
		}
		return results_[id.value - 1u];
	}

	const SemanticExprInfo* find(ExprId id) const {
		if (!id || id.value > results_.size()) {
			return nullptr;
		}
		return &results_[id.value - 1u];
	}

	SemanticExprInfo* findMutable(ExprId id) {
		if (!id || id.value > results_.size()) {
			return nullptr;
		}
		return &results_[id.value - 1u];
	}

	size_t size() const { return results_.size(); }

	Mark mark() const { return results_.size(); }

	void rollbackTo(Mark mark) {
		while (results_.size() > mark) {
			results_.pop_back();
		}
	}

private:
	ChunkedVector<SemanticExprInfo, kResultChunkSize> results_;
};

struct FrontendPublicationJournalMark {
	size_t context_depth = 0;
	size_t namespace_depth = 0;
	size_t legacy_type_registry_depth = 0;
	size_t template_registry_depth = 0;
	size_t lazy_member_registry_depth = 0;
	size_t scope_count = 0;
	TransactionalSemanticExpressionResults::Mark semantic_result_count = 0;
	size_t codegen_ready_type_count = 0;
	size_t pending_receiver_call_annotation_snapshot_depth = 0;
	size_t pending_copy_init_annotation_snapshot_depth = 0;
	size_t expression_slot_journal_count = 0;
	size_t previous_expression_slot_journal_segment_start = 0;
	size_t nrvo_fact_count = 0;
	size_t nrvo_exit_expr_count = 0;
	size_t new_expression_initializer_leaf_count = 0;
	size_t new_expression_initializer_argument_count = 0;
	size_t legacy_ast_node_count = 0;
	size_t legacy_qualified_identifier_rewrite_count = 0;
	size_t previous_legacy_qualified_identifier_rewrite_segment_start = 0;
	size_t legacy_outer_template_binding_rewrite_count = 0;
	size_t previous_legacy_outer_template_binding_rewrite_segment_start = 0;
	size_t legacy_struct_declaration_rewrite_count = 0;
	size_t previous_legacy_struct_declaration_rewrite_segment_start = 0;
	size_t legacy_function_declaration_rewrite_count = 0;
	size_t previous_legacy_function_declaration_rewrite_segment_start = 0;
	size_t legacy_constructor_declaration_rewrite_count = 0;
	size_t previous_legacy_constructor_declaration_rewrite_segment_start = 0;
	size_t legacy_destructor_declaration_rewrite_count = 0;
	size_t previous_legacy_destructor_declaration_rewrite_segment_start = 0;
	size_t legacy_declaration_node_rewrite_count = 0;
	size_t previous_legacy_declaration_node_rewrite_segment_start = 0;
	size_t legacy_enum_declaration_rewrite_count = 0;
	size_t previous_legacy_enum_declaration_rewrite_segment_start = 0;
	size_t legacy_typedef_declaration_rewrite_count = 0;
	size_t previous_legacy_typedef_declaration_rewrite_segment_start = 0;
	size_t legacy_namespace_declaration_rewrite_count = 0;
	size_t previous_legacy_namespace_declaration_rewrite_segment_start = 0;
	size_t legacy_ast_owner_rewrite_count = 0;
	size_t previous_legacy_ast_owner_rewrite_segment_start = 0;
	size_t legacy_template_function_declaration_rewrite_count = 0;
	size_t previous_legacy_template_function_declaration_rewrite_segment_start = 0;
	size_t legacy_template_class_declaration_rewrite_count = 0;
	size_t previous_legacy_template_class_declaration_rewrite_segment_start = 0;
	size_t legacy_template_alias_declaration_rewrite_count = 0;
	size_t previous_legacy_template_alias_declaration_rewrite_segment_start = 0;
	size_t legacy_template_variable_declaration_rewrite_count = 0;
	size_t previous_legacy_template_variable_declaration_rewrite_segment_start = 0;
	size_t legacy_friend_declaration_rewrite_count = 0;
	size_t previous_legacy_friend_declaration_rewrite_segment_start = 0;
	size_t legacy_variable_declaration_rewrite_count = 0;
	size_t previous_legacy_variable_declaration_rewrite_segment_start = 0;
	size_t legacy_type_specifier_rewrite_count = 0;
	size_t previous_legacy_type_specifier_rewrite_segment_start = 0;
	Parser& parser_publication_journal;
	size_t parser_publication_handle = SIZE_MAX;
	ScopeId current_scope_id{};
	size_t required_default_arg_replay_mark = 0;
	size_t odr_used_special_member_count = 0;
	size_t cast_info_count = 0;
	size_t pointer_cache_write_journal_count = 0;
};

FrontendPublicationJournalMark beginFrontendPublicationJournal(FrontendContext& context);
Parser& validateFrontendPublicationJournal(const FrontendContext& context, const FrontendPublicationJournalMark& mark, bool rollback);
void commitFrontendPublicationJournal(FrontendContext& context, FrontendPublicationJournalMark mark);
void rollbackFrontendPublicationJournal(FrontendContext& context, FrontendPublicationJournalMark mark);
void completeFrontendScratchTransaction(const FrontendPublicationJournalMark& mark, bool committed, bool allow_replay);

// Cycle-detection key for a class-template request that cannot publish a
// canonical specialization identity (unresolved primary, pack, dependent
// argument, template-owned name, unbound concrete value, structurally modified
// declarator or omitted default argument). The spelling and flat argument
// projections are an in-flight dedup key inside one context only: they are
// never a semantic identity, a cache key, a generated name, or a value stored
// in process-global state. Equality keeps the full argument list, so two
// distinct arguments to one spelling cannot share a marker.
namespace FlashCpp {

struct FlatClassTemplateCycleKey {
	StringHandle template_name{};
	TemplateArgumentVector arguments{};

	bool operator==(const FlatClassTemplateCycleKey& other) const {
		return template_name == other.template_name && arguments == other.arguments;
	}
};

struct FlatClassTemplateCycleKeyHash {
	size_t operator()(const FlatClassTemplateCycleKey& key) const {
		size_t hash = std::hash<StringHandle>{}(key.template_name);
		for (const TemplateTypeArg& argument : key.arguments) {
			hash ^= argument.hash() << 1;
		}
		return hash;
	}
};

inline FlatClassTemplateCycleKey makeFlatClassTemplateCycleKey(std::string_view template_name, std::span<const TemplateTypeArg> arguments) {
	FlatClassTemplateCycleKey key;
	key.template_name = StringTable::getOrInternStringHandle(template_name);
	key.arguments.reserve(arguments.size());
	for (const TemplateTypeArg& argument : arguments) {
		key.arguments.push_back(argument.canonicalizeForInstantiationIdentity());
	}
	return key;
}

} // namespace FlashCpp

// Context-owned declarations and instantiation cache results for canonical
// class-specialization identities. The key is a canonical specialization TypeId
// interned in this context's CanonicalTypeTable: the published primary
// TemplateDeclId plus its canonical argument links (and an enclosing owner for a
// member specialization). It is never a spelling, a generated `$hash`/`$pattern`
// name, an AST address, or a flattened TypeIndex/value projection. Keeping both
// maps in the context means a process-global registry never stores a
// context-local TypeId, and two frontends never share a specialization's cache.
// Entries are journaled so a speculative parse rolls them back with the
// surrounding frontend transaction; a committed prefix is sealed so a stale
// mark cannot undo it (the same depth/generation rule TemplateDeclTable uses).
class ContextSpecializationRegistry {
public:
	struct CachedInstantiation {
		ASTNode declaration;
		TypeIndex class_type;
	};

	struct TransactionMark {
		size_t depth = 0;
		size_t journal_size = 0;
		size_t flat_journal_size = 0;
		uint64_t generation = 0;
	};

	// Marks carry the journal length to restore, a nesting depth and a
	// per-registry generation. Depth alone cannot distinguish a stale mark from
	// a committed outermost transaction from a new one opened at the same depth.
	TransactionMark beginTransaction() {
		transaction_marks_.push_back({transaction_marks_.size() + 1, journal_.size(), flat_journal_.size(), ++transaction_generation_});
		return transaction_marks_.back();
	}
	void validateTransactionDepth(const TransactionMark& mark) const {
		if (transaction_marks_.empty() || transaction_marks_.back().depth != mark.depth ||
			transaction_marks_.back().generation != mark.generation) {
			throw InternalError("context specialization registry: transactions must close in nesting order");
		}
	}
	void commitTransaction(const TransactionMark& mark) {
		validateTransactionDepth(mark);
		transaction_marks_.pop_back();
		if (transaction_marks_.empty()) {
			journal_.clear();
			flat_journal_.clear();
		}
	}
	void rollbackTransaction(const TransactionMark& mark) {
		validateTransactionDepth(mark);
		const size_t journal_mark = mark.journal_size;
		const size_t journal_mark_flat = mark.flat_journal_size;
		while (journal_.size() > journal_mark) {
			const JournalEntry& entry = journal_.back();
			if (entry.kind == JournalKind::Declaration) {
				if (entry.has_previous) {
					declarations_[entry.key] = std::get<ASTNode>(entry.previous);
				} else {
					declarations_.erase(entry.key);
				}
			} else if (entry.kind == JournalKind::Instantiation) {
				if (entry.has_previous) {
					instantiations_[entry.key] = std::get<CachedInstantiation>(entry.previous);
				} else {
					instantiations_.erase(entry.key);
				}
			} else if (entry.kind == JournalKind::Cycle) {
				if (entry.has_previous) {
					in_flight_.insert(entry.key);
				} else {
					in_flight_.erase(entry.key);
				}
			} else {
				throw InternalError("context specialization registry: unknown journal kind");
			}
			journal_.pop_back();
		}
		while (flat_journal_.size() > journal_mark_flat) {
			const FlatCycleJournalEntry& entry = flat_journal_.back();
			if (entry.inserted) {
				flat_in_flight_.erase(entry.key);
			} else {
				flat_in_flight_.insert(entry.key);
			}
			flat_journal_.pop_back();
		}
		transaction_marks_.pop_back();
		if (transaction_marks_.empty()) {
			journal_.clear();
			flat_journal_.clear();
		}
	}
	void publish(TypeId key, ASTNode declaration) {
		if (!key || !declaration.has_value()) {
			throw InternalError("context specialization registry: invalid publication");
		}
		const auto existing = declarations_.find(key.value);
		if (!transaction_marks_.empty()) {
			JournalEntry entry;
			entry.kind = JournalKind::Declaration;
			entry.key = key.value;
			entry.has_previous = existing != declarations_.end();
			if (entry.has_previous) {
				entry.previous = existing->second;
			}
			journal_.push_back(std::move(entry));
		}
		declarations_[key.value] = declaration;
	}
	void publishInstantiation(TypeId key, ASTNode declaration, TypeIndex class_type) {
		if (!key || !declaration.has_value()) {
			throw InternalError("context specialization registry: invalid instantiation publication");
		}
		const auto existing = instantiations_.find(key.value);
		if (!transaction_marks_.empty()) {
			JournalEntry entry;
			entry.kind = JournalKind::Instantiation;
			entry.key = key.value;
			entry.has_previous = existing != instantiations_.end();
			if (entry.has_previous) {
				entry.previous = existing->second;
			}
			journal_.push_back(std::move(entry));
		}
		instantiations_[key.value] = CachedInstantiation{declaration, class_type};
	}
	std::optional<ASTNode> find(TypeId key) const {
		if (!key) {
			return std::nullopt;
		}
		const auto it = declarations_.find(key.value);
		if (it == declarations_.end()) {
			return std::nullopt;
		}
		return it->second;
	}
	std::optional<CachedInstantiation> findInstantiation(TypeId key) const {
		if (!key) {
			return std::nullopt;
		}
		const auto it = instantiations_.find(key.value);
		if (it == instantiations_.end()) {
			return std::nullopt;
		}
		return it->second;
	}
	size_t size() const {
		return declarations_.size();
	}
	size_t instantiationCount() const {
		return instantiations_.size();
	}
	size_t journalSize() const {
		return journal_.size();
	}

	// In-flight cycle state for one specialization request. The key is the same
	// canonical TypeId used by the declaration and instantiation maps, so a
	// request that can publish identity is keyed only inside this context. A
	// request that cannot publish identity uses the flat-key set below; neither
	// set stores a context-local id in process-global state. Unlike a cache
	// entry an in-flight flag is scope-bound (the caller removes it when the
	// instantiation ends), but journaling its previous membership means a
	// speculative probe that re-enters or exits one cannot leave a stale flag
	// after rollback.
	bool beginInstantiation(TypeId key) {
		if (!key) {
			throw InternalError("context specialization registry: invalid in-flight key");
		}
		const bool inserted = in_flight_.insert(key.value).second;
		if (inserted && !transaction_marks_.empty()) {
			journal_.push_back({JournalKind::Cycle, key.value, false, {}});
		}
		return inserted;
	}
	void endInstantiation(TypeId key) {
		if (!key) {
			throw InternalError("context specialization registry: invalid in-flight key");
		}
		if (in_flight_.erase(key.value) != 0 && !transaction_marks_.empty()) {
			journal_.push_back({JournalKind::Cycle, key.value, true, {}});
		}
	}
	bool isInstantiationInProgress(TypeId key) const {
		return key && in_flight_.contains(key.value);
	}
	size_t inFlightCount() const {
		return in_flight_.size();
	}

	// Compatibility cycle state for requests that cannot publish a canonical
	// specialization identity. The spelling/flat-argument key is a dedup key for
	// one context's in-flight set only; it is never an identity, a generated
	// name, a cache key, or global state. Membership changes are journaled in a
	// separate vector so a speculative entry or exit rolls back and a committed
	// prefix survives the same depth/generation rule as the canonical set.
	bool beginFlatInstantiation(const FlashCpp::FlatClassTemplateCycleKey& key) {
		if (!key.template_name.isValid()) {
			throw InternalError("context specialization registry: invalid flat in-flight key");
		}
		const bool inserted = flat_in_flight_.insert(key).second;
		if (inserted && !transaction_marks_.empty()) {
			flat_journal_.push_back({key, true});
		}
		return inserted;
	}
	void endFlatInstantiation(const FlashCpp::FlatClassTemplateCycleKey& key) {
		if (!key.template_name.isValid()) {
			throw InternalError("context specialization registry: invalid flat in-flight key");
		}
		if (flat_in_flight_.erase(key) != 0 && !transaction_marks_.empty()) {
			flat_journal_.push_back({key, false});
		}
	}
	bool isFlatInstantiationInProgress(const FlashCpp::FlatClassTemplateCycleKey& key) const {
		return flat_in_flight_.contains(key);
	}
	size_t flatInFlightCount() const {
		return flat_in_flight_.size();
	}
private:
	enum class JournalKind : uint8_t { Declaration, Instantiation, Cycle };
	struct JournalEntry {
		JournalKind kind = JournalKind::Declaration;
		uint32_t key = 0;
		bool has_previous = false;
		std::variant<ASTNode, CachedInstantiation> previous;
	};
	struct FlatCycleJournalEntry {
		FlashCpp::FlatClassTemplateCycleKey key;
		bool inserted = true;
	};
	std::unordered_map<uint32_t, ASTNode> declarations_;
	std::unordered_map<uint32_t, CachedInstantiation> instantiations_;
	std::unordered_set<uint32_t> in_flight_;
	std::unordered_set<FlashCpp::FlatClassTemplateCycleKey, FlashCpp::FlatClassTemplateCycleKeyHash> flat_in_flight_;
	std::vector<JournalEntry> journal_;
	std::vector<FlatCycleJournalEntry> flat_journal_;
	std::vector<TransactionMark> transaction_marks_;
	uint64_t transaction_generation_ = 0;
};

class ContextSpecializationRegistryTransaction {
public:
	explicit ContextSpecializationRegistryTransaction(ContextSpecializationRegistry& registry)
		: registry_(registry), mark_(registry.beginTransaction()) {}
	~ContextSpecializationRegistryTransaction() {
		if (active_) {
			registry_.rollbackTransaction(mark_);
		}
	}
	ContextSpecializationRegistryTransaction(const ContextSpecializationRegistryTransaction&) = delete;
	ContextSpecializationRegistryTransaction& operator=(const ContextSpecializationRegistryTransaction&) = delete;
	void commit() {
		if (active_) {
			registry_.commitTransaction(mark_);
			active_ = false;
		}
	}
	void validateCompletion() const {
		if (active_) {
			registry_.validateTransactionDepth(mark_);
		}
	}
	void rollback() {
		if (active_) {
			registry_.rollbackTransaction(mark_);
			active_ = false;
		}
	}
private:
	ContextSpecializationRegistry& registry_;
	ContextSpecializationRegistry::TransactionMark mark_;
	bool active_ = true;
};

// A frontend probe covers scratch storage, declaration publication, template
// identity, semantic expression results with their binary-operation facts and
// pointer-keyed holders, candidate diagnostics in both the frontend and Parser engines, legacy
// type-registry publication, and namespace/symbol publication on tables bound
// to this context, including scope creation and cursors.
// Cold type payload and record arenas are journaled with the registry when the
// discarded range is unreachable. Pre-existing TypeInfo rows touched through the
// mutable accessor or mutator API are restored before truncation; a record range
// still referenced by a row that bypassed that API is retained instead of being
// truncated. Pre-existing AST owners with journaled mutators are restored, and
// remaining expression/statement owners use a type-erased snapshot journal.
// Legacy AST nodes allocated after the mark are truncated after appended Parser
// roots are removed. A bound parser cursor is saved on begin,
// discarded on commit, and restored on rollback. The parser must outlive the transaction.
// Nested commits remain provisional until the outer probe commits.
class FrontendScratchTransaction {
	friend class FrontendContext;

	FrontendScratchTransaction(FrontendContext& context, DiagnosticEngine& diagnostics, DiagnosticEngine& parser_diagnostics,
		MonotonicScratchArena& arena, ScratchProbeRegistry& registry, DeclarationBuilder& builder, TemplateDeclTable& template_decls,
		ContextSpecializationRegistry& specialization_identities)
		: context_(context)
		, diagnostics_(diagnostics)
		, parser_diagnostics_(parser_diagnostics)
		, scratch_(arena, registry)
		, publication_(builder)
		, templates_(template_decls)
		, specialization_identities_(specialization_identities)
		, publication_journal_mark_(beginFrontendPublicationJournal(context)) {}
public:
	~FrontendScratchTransaction() noexcept {
		if (!completed_) {
			// Destructor rollback cannot throw; required default replays stay
			// pending until the next controlled transaction or parser drain.
			rollbackInternal(false);
		}
	}
	FrontendScratchTransaction(const FrontendScratchTransaction&) = delete;
	FrontendScratchTransaction& operator=(const FrontendScratchTransaction&) = delete;
	void commit() {
		if (completed_) {
			return;
		}
		validateCompletion(false);
		publication_.prepareCommit();
		publication_.commit();
		templates_.commit();
		specialization_identities_.commit();
		scratch_.commit();
		commitFrontendPublicationJournal(context_, publication_journal_mark_);
		parser_diagnostics_.commit();
		diagnostics_.commit();
		completed_ = true;
		completeFrontendScratchTransaction(publication_journal_mark_, true, true);
	}
	void rollback() {
		rollbackInternal(true);
	}
	MonotonicScratchArena& arena() { return scratch_.arena(); }
	ScratchProbeRegistry& registry() { return scratch_.registry(); }
private:
	void rollbackInternal(bool allow_replay) {
		if (completed_) {
			return;
		}
		validateCompletion(true);
		rollbackFrontendPublicationJournal(context_, publication_journal_mark_);
		specialization_identities_.rollback();
		templates_.rollback();
		publication_.rollback();
		scratch_.rollback();
		parser_diagnostics_.rollback();
		diagnostics_.rollback();
		completed_ = true;
		completeFrontendScratchTransaction(publication_journal_mark_, false, allow_replay);
	}

	void validateCompletion(bool rollback) const {
		diagnostics_.validateCompletion();
		parser_diagnostics_.validateCompletion();
		publication_.validateCompletion();
		templates_.validateCompletion();
		specialization_identities_.validateCompletion();
		(void)validateFrontendPublicationJournal(context_, publication_journal_mark_, rollback);
	}

	FrontendContext& context_;
	DiagnosticTransaction diagnostics_;
	DiagnosticTransaction parser_diagnostics_;
	ScratchTransaction scratch_;
	PublicationTransaction publication_;
	TemplateDeclTableTransaction templates_;
	ContextSpecializationRegistryTransaction specialization_identities_;
	FrontendPublicationJournalMark publication_journal_mark_;
	bool completed_ = false;
};

// Per-translation-unit front-end shell. Active-context lookup uses a thread-local
// stack so concurrent compilations do not share state; each FrontendContext owns
// its own arenas and domain stats.
class FrontendContext {
	friend class SymbolTable;
	friend class Parser;

public:
	// Policy headroom until production probes provide workload measurements.
	static constexpr uint64_t kScratchByteLimit = 64ULL * 1024 * 1024;

	FrontendContext() {
		seedGlobalScopeRecord();
		pushActive(this);
		refreshScratchDomainStats();
	}

	~FrontendContext();

	FrontendContext(const FrontendContext&) = delete;
	FrontendContext& operator=(const FrontendContext&) = delete;
	FrontendContext(FrontendContext&&) = delete;
	FrontendContext& operator=(FrontendContext&&) = delete;

	static FrontendContext* active() {
		std::vector<FrontendContext*>& stack = activeContextStack();
		if (stack.empty()) {
			return nullptr;
		}
		return stack.back();
	}

	FrontendScratchTransaction beginScratchTransaction();
	bool hasOpenPublicationTransaction() const {
		return publication_transaction_depth_ != 0;
	}

	// A context has one active Parser; a second instance must wait until it is unbound.
	void bindParserPublicationJournal(Parser& parser);
	void unbindParserPublicationJournal(Parser& parser);

	// Conversion selection runs from header-only overload-resolution code that
	// cannot depend on the semantic analysis implementation. The active semantic
	// analysis is published here so lambda conversions can request the actual
	// instantiated call-operator return type.
	SemanticAnalysis* semanticAnalysis() const {
		return semantic_analysis_;
	}

	void setSemanticAnalysis(SemanticAnalysis* semantic_analysis) {
		semantic_analysis_ = semantic_analysis;
	}

	// The primary source path is published identity for translation-unit-local
	// ABI components. Only its hash is needed, and the derived component has a
	// fixed 12-byte spelling, so neither value is stored in a std::string or
	// interned: inserting a string into the global table would shift StringHandle
	// values that legacy instantiations still use as compatibility keys.
	void setTranslationUnitSourcePath(std::string_view path) {
		const uint32_t hash = static_cast<uint32_t>(StringTable::hashString(path));
		constexpr char prefix[] = "?A0x";
		constexpr char digits[] = "0123456789ABCDEF";
		for (size_t i = 0; i < 4; ++i) {
			msvc_anonymous_namespace_component_[i] = prefix[i];
		}
		for (size_t i = 0; i < 8; ++i) {
			msvc_anonymous_namespace_component_[4 + i] = digits[(hash >> ((7 - i) * 4)) & 0xF];
		}
		msvc_anonymous_namespace_component_ready_ = true;
	}

	std::string_view msvcAnonymousNamespaceComponent() const {
		return msvc_anonymous_namespace_component_ready_
			? std::string_view(msvc_anonymous_namespace_component_.data(), msvc_anonymous_namespace_component_.size())
			: std::string_view{};
	}

	ValueCategory expressionValueCategory(const ASTNode& node) const;

	DiagnosticEngine& diagnostics() {
		return diagnostics_;
	}

	MonotonicScratchArena& scratchArena() {
		return scratch_arena_;
	}

	const MonotonicScratchArena& scratchArena() const {
		return scratch_arena_;
	}

	ScratchProbeRegistry& scratchRegistry() {
		return scratch_registry_;
	}

	const ScratchProbeRegistry& scratchRegistry() const {
		return scratch_registry_;
	}

	void recordDomainBytes(AllocationDomain domain, uint64_t current_bytes, uint64_t peak_bytes) {
		const std::size_t index = static_cast<std::size_t>(domain);
		domain_stats_[index].current_bytes = current_bytes;
		domain_stats_[index].peak_bytes = peak_bytes;
	}

	void recordIrDomainStats(uint64_t used_bytes, uint64_t reserved_bytes) {
		applyDomainBytes(
			domain_stats_[static_cast<std::size_t>(AllocationDomain::Ir)],
			used_bytes,
			reserved_bytes);
	}

	DomainByteStats domainStats(AllocationDomain domain) const {
		return domain_stats_[static_cast<std::size_t>(domain)];
	}

	const std::array<uint64_t, static_cast<std::size_t>(SyntaxAstFamily::Count)>& syntaxAstFamilyCounts() const {
		return syntax_family_counts_;
	}

	const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)>& declarationKindCounts() const {
		return declaration_kind_counts_;
	}

	const std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)>& entityKindCounts() const {
		return entity_kind_counts_;
	}

	std::size_t inlineVectorSpillCount() const {
		return FlashCpp::inlineVectorSpillCount();
	}

	const std::array<uint64_t, static_cast<std::size_t>(FlashCpp::InlineVectorSpillFamily::Count)>&
	inlineVectorSpillFamilyCounts() const {
		return FlashCpp::inlineVectorSpillFamilyCounts();
	}

	ScopeId currentScopeId() const {
		return current_scope_id_;
	}

	std::size_t scopeCount() const {
		return scope_records_.size();
	}

	std::size_t scopeRecordCount() const {
		return scope_records_.size();
	}

	uint64_t scopeArenaUsedBytes() const {
		return scope_records_.usedBytes();
	}

	uint64_t scopeArenaReservedBytes() const {
		return scope_records_.reservedBytes();
	}

	const ScopeRecord* findScopeRecord(ScopeId scope_id) const {
		if (!scope_id || scope_id.value > scope_records_.size()) {
			return nullptr;
		}
		const ScopeRecord& record = scope_records_[scope_id.value - 1];
		if (record.id != scope_id) {
			return nullptr;
		}
		return &record;
	}

	const ScopeRecord& scopeRecord(ScopeId scope_id) const {
		const ScopeRecord* record = findScopeRecord(scope_id);
		if (record == nullptr) {
			throw InternalError("FrontendContext: ScopeId does not match a persistent scope record");
		}
		return *record;
	}

	void validatePersistentScopeEnter(ScopeId id, ScopeId parent_id) const {
		if (!id || id.value != static_cast<uint32_t>(scope_records_.size() + 1u)) {
			throw InternalError("FrontendContext: persistent ScopeId diverged from the scope arena");
		}
		if (!parent_id || findScopeRecord(parent_id) == nullptr) {
			throw InternalError("FrontendContext: published scope parent is not in the arena");
		}
	}

	void recordPersistentScopeEnter(ScopeId id, ScopeId parent_id, ScopeType scope_type, uint32_t depth, NamespaceHandle namespace_handle) {
		validatePersistentScopeEnter(id, parent_id);
		ScopeRecord record{};
		record.id = id;
		record.parent_id = parent_id;
		record.depth = depth;
		record.namespace_handle = namespace_handle;
		record.scope_type = scope_type;
		record.reserved = 0;
		scope_records_.push_back(record);
		current_scope_id_ = id;
	}

	void setPersistentScopeCursor(ScopeId current_scope_id) {
		if (findScopeRecord(current_scope_id) == nullptr) {
			throw InternalError("FrontendContext: persistent scope cursor is not in the arena");
		}
		current_scope_id_ = current_scope_id;
	}

	void resetPersistentScopes() {
		if (publication_transaction_depth_ != 0) {
			throw InternalError("FrontendContext: reset scopes during publication transaction");
		}
		while (scope_records_.size() > 1) {
			scope_records_.pop_back();
		}
		if (scope_records_.empty()) {
			seedGlobalScopeRecord();
			return;
		}
		scope_records_[0] = makeGlobalScopeRecord();
		current_scope_id_ = ScopeId{1};
	}

	CanonicalTypeTable& canonicalTypes() {
		return canonical_types_;
	}

	const CanonicalTypeTable& canonicalTypes() const {
		return canonical_types_;
	}

	SemanticArenaAccounting& semanticAccounting() {
		return semantic_accounting_;
	}

	BinaryOperatorCallTargetId publishBinaryOperatorCallTarget(const BinaryOperatorCallTarget& target) {
		if (!target.symbol.isValid() || !target.return_type || binary_operator_calls_.size() == UINT32_MAX) {
			throw InternalError("binary operator call target: invalid publication");
		}
		binary_operator_calls_.push_back(target);
		semantic_accounting_.update(SemanticArenaComponent::BinaryOperatorCalls,
			binary_operator_calls_.size() * sizeof(BinaryOperatorCallTarget), binary_operator_calls_.capacity() * sizeof(BinaryOperatorCallTarget));
		return BinaryOperatorCallTargetId{static_cast<uint32_t>(binary_operator_calls_.size())};
	}

	BinaryOperatorCallTarget binaryOperatorCallTarget(BinaryOperatorCallTargetId id) const {
		if (!id || id.value > binary_operator_calls_.size()) {
			throw InternalError("binary operator call target: invalid ID");
		}
		return binary_operator_calls_[id.value - 1];
	}

	DependentExpressionTable& dependentExpressions() {
		return dependent_expressions_;
	}

	const DependentExpressionTable& dependentExpressions() const {
		return dependent_expressions_;
	}

	TransactionalSemanticExpressionResults& semanticExpressionResults() {
		return semantic_expression_results_;
	}

	const TransactionalSemanticExpressionResults& semanticExpressionResults() const {
		return semantic_expression_results_;
	}

	SemanticBinaryOperationFactsTable& binaryOperationFacts() {
		return binary_operation_facts_;
	}

	const SemanticBinaryOperationFactsTable& binaryOperationFacts() const {
		return binary_operation_facts_;
	}

	SemanticComparisonRewriteFactsTable& comparisonRewriteFacts() {
		return comparison_rewrite_facts_;
	}

	const SemanticComparisonRewriteFactsTable& comparisonRewriteFacts() const {
		return comparison_rewrite_facts_;
	}

	SemanticConstructorSelectionFactsTable& constructorSelectionFacts() {
		return constructor_selection_facts_;
	}

	const SemanticConstructorSelectionFactsTable& constructorSelectionFacts() const {
		return constructor_selection_facts_;
	}

	SemanticLambdaConversionFactsTable& lambdaConversionFacts() {
		return lambda_conversion_facts_;
	}

	const SemanticLambdaConversionFactsTable& lambdaConversionFacts() const {
		return lambda_conversion_facts_;
	}

	SemanticStaticMemberQueryFactsTable& staticMemberQueryFacts() {
		return static_member_query_facts_;
	}

	const SemanticStaticMemberQueryFactsTable& staticMemberQueryFacts() const {
		return static_member_query_facts_;
	}

	SemanticNewExpressionFactsTable& newExpressionFacts() {
		return new_expression_facts_;
	}

	const SemanticNewExpressionFactsTable& newExpressionFacts() const {
		return new_expression_facts_;
	}

	SemanticNrvoFactsTable& nrvoFacts() {
		return nrvo_facts_;
	}

	const SemanticNrvoFactsTable& nrvoFacts() const {
		return nrvo_facts_;
	}

	ChunkedVector<ExprId, kNrvoExitExprChunkSize>& nrvoExitExprIds() {
		return nrvo_exit_expr_ids_;
	}

	const ChunkedVector<ExprId, kNrvoExitExprChunkSize>& nrvoExitExprIds() const {
		return nrvo_exit_expr_ids_;
	}

	SemanticNewExpressionInitializerFactsTable& newExpressionInitializerFacts() {
		return new_expression_initializer_facts_;
	}

	const SemanticNewExpressionInitializerFactsTable& newExpressionInitializerFacts() const {
		return new_expression_initializer_facts_;
	}

	ChunkedVector<SemanticNewExpressionInitializerLeaf, kNewExpressionInitializerLeafChunkSize>& newExpressionInitializerLeaves() {
		return new_expression_initializer_leaves_;
	}

	const ChunkedVector<SemanticNewExpressionInitializerLeaf, kNewExpressionInitializerLeafChunkSize>& newExpressionInitializerLeaves() const {
		return new_expression_initializer_leaves_;
	}

	ChunkedVector<const ASTNode*, kNewExpressionInitializerArgumentChunkSize>& newExpressionInitializerArguments() {
		return new_expression_initializer_arguments_;
	}

	const ChunkedVector<const ASTNode*, kNewExpressionInitializerArgumentChunkSize>& newExpressionInitializerArguments() const {
		return new_expression_initializer_arguments_;
	}

	TemplateDeclTable& templateDecls() {
		return template_decls_;
	}

	const TemplateDeclTable& templateDecls() const {
		return template_decls_;
	}

	ContextSpecializationRegistry& specializationIdentities() {
		return specialization_identities_;
	}

	const ContextSpecializationRegistry& specializationIdentities() const {
		return specialization_identities_;
	}

	DeclarationBuilder& declarationBuilder() {
		return declaration_builder_;
	}

	const DeclarationBuilder& declarationBuilder() const {
		return declaration_builder_;
	}

	std::size_t declarationCount() const {
		return declaration_builder_.declarationCount();
	}

	std::size_t entityCount() const {
		return declaration_builder_.entityCount();
	}

	void refreshScratchDomainStats() {
		const std::size_t scratch_index = static_cast<std::size_t>(AllocationDomain::Scratch);
		domain_stats_[scratch_index].current_bytes = scratch_arena_.currentBytes();
		domain_stats_[scratch_index].peak_bytes = scratch_arena_.peakBytes();
		domain_stats_[scratch_index].reserved_bytes = scratch_arena_.reservedBytes();
		domain_stats_[scratch_index].peak_reserved_bytes = scratch_arena_.peakReservedBytes();
	}

	void refreshSemanticDomainStats() {
		domain_stats_[static_cast<std::size_t>(AllocationDomain::Semantic)] = semantic_accounting_.snapshot();
	}

	void refreshSyntaxDomainStats() {
		applyDomainBytes(
			domain_stats_[static_cast<std::size_t>(AllocationDomain::Syntax)],
			gChunkedAnyStorage.usedBytes(),
			gChunkedAnyStorage.reservedBytes());
	}

	void refreshSyntaxAstFamilyCounts() {
		syntax_family_counts_ = countSyntaxAstFamilies(gChunkedAnyStorage);
	}

	void refreshSemanticDeclKindCounts() {
		declaration_kind_counts_ = declaration_builder_.declarationKindCounts();
		entity_kind_counts_ = declaration_builder_.entityKindCounts();
	}

	FrontendTelemetrySnapshot telemetrySnapshot() {
		refreshScratchDomainStats();
		refreshSemanticDomainStats();
		refreshSyntaxDomainStats();
		refreshSyntaxAstFamilyCounts();
		refreshSemanticDeclKindCounts();
		FrontendTelemetrySnapshot snapshot;
		snapshot.domain_bytes = domain_stats_;
		snapshot.scope_records = scope_records_.size();
		snapshot.scope_arena_used_bytes = scope_records_.usedBytes();
		snapshot.scope_arena_reserved_bytes = scope_records_.reservedBytes();
		snapshot.declaration_records = declaration_builder_.declarationCount();
		snapshot.entity_records = declaration_builder_.entityCount();
		snapshot.declaration_arena_used_bytes = declaration_builder_.declarationArenaUsedBytes();
		snapshot.declaration_arena_reserved_bytes = declaration_builder_.declarationArenaReservedBytes();
		snapshot.entity_arena_used_bytes = declaration_builder_.entityArenaUsedBytes();
		snapshot.entity_arena_reserved_bytes = declaration_builder_.entityArenaReservedBytes();
		snapshot.syntax_objects = gChunkedAnyStorage.size();
		snapshot.syntax_family_counts = syntax_family_counts_;
		snapshot.declaration_kind_counts = declaration_kind_counts_;
		snapshot.entity_kind_counts = entity_kind_counts_;
		snapshot.canonical_type_records = canonical_types_.size();
		snapshot.dependent_expression_records = dependent_expressions_.size();
		snapshot.semantic_expression_result_records = semantic_expression_results_.size();
		snapshot.template_declaration_records = template_decls_.size();
		snapshot.string_table_entries = stringTableEntryCount();
		snapshot.string_table_spelling_bytes = stringTableSpellingBytes();
		snapshot.inline_vector_spills = FlashCpp::inlineVectorSpillCount();
		snapshot.inline_vector_family_spills = FlashCpp::inlineVectorSpillFamilyCounts();
		return snapshot;
	}

	static uint64_t stringTableEntryCount() {
		return StringTable::getInternedCount();
	}

	static uint64_t stringTableSpellingBytes() {
		return gChunkedStringAllocator.allocatedBytes();
	}

	void printArenaTelemetry() {
		const FrontendTelemetrySnapshot telemetry = telemetrySnapshot();
		FLASH_LOG(General, Info, "Canonical declarator requests: ", declaration_builder_.canonicalDeclaratorRequests());
		FLASH_LOG(General, Info, "Unmigrated declarator requests: ", declaration_builder_.unmigratedDeclaratorRequests());
		const char* domain_names[] = {"syntax", "semantic", "scratch", "ir"};
		FLASH_LOG(General, Info, "\nFrontendContext arena telemetry:");
		for (std::size_t index = 0; index < telemetry.domain_bytes.size(); ++index) {
			const DomainByteStats& stats = telemetry.domain_bytes[index];
			FLASH_LOG(General, Info,
					  "  ",
					  domain_names[index],
					  " domain used bytes (current/peak): ",
					  stats.current_bytes,
					  "/",
					  stats.peak_bytes);
			if (stats.reserved_bytes != 0 || stats.peak_reserved_bytes != 0) {
				FLASH_LOG(General, Info,
						  "  ",
						  domain_names[index],
						  " domain reserved bytes (current/peak): ",
						  stats.reserved_bytes,
						  "/",
						  stats.peak_reserved_bytes);
			}
		}
		FLASH_LOG(General, Info,
				  "  scratch discarded bytes: ",
				  scratch_arena_.discardedBytes());
		FLASH_LOG(General, Info,
				  "  scratch allocation byte limit: ",
				  scratch_arena_.byteLimit());
		FLASH_LOG(General, Info,
				  "  scratch registry committed/live: ",
				  scratch_registry_.committedCount(),
				  "/",
				  scratch_registry_.liveCount());
		FLASH_LOG(General, Info,
				  "  string-table entries/spelling bytes: ",
				  telemetry.string_table_entries,
				  "/",
				  telemetry.string_table_spelling_bytes);
		FLASH_LOG(General, Info,
				  "  InlineVector spill events (selected families): ",
				  telemetry.inline_vector_spills);
		for (std::size_t index = 0; index < telemetry.inline_vector_family_spills.size(); ++index) {
			const uint64_t count = telemetry.inline_vector_family_spills[index];
			if (count == 0) {
				continue;
			}
			FLASH_LOG(General, Info,
					  "  InlineVector spill family ",
					  FlashCpp::inlineVectorSpillFamilyLabel(
						  static_cast<FlashCpp::InlineVectorSpillFamily>(index)),
					  " events: ",
					  count);
		}
		FLASH_LOG(General, Info,
				  "  persistent scopes (count/current ScopeId): ",
				  telemetry.scope_records,
				  "/",
				  current_scope_id_.value);
		FLASH_LOG(General, Info,
				  "  scope arena used/reserved bytes: ",
				  telemetry.scope_arena_used_bytes,
				  "/",
				  telemetry.scope_arena_reserved_bytes);
		FLASH_LOG(General, Info,
				  "  declarations/entities: ",
				  telemetry.declaration_records,
				  "/",
				  telemetry.entity_records);
		FLASH_LOG(General, Info,
				  "  declarator intern entries: ",
				  declaration_builder_.telemetryDeclaratorInternCount());
		FLASH_LOG(General, Info,
				  "  parameter-list intern entries: ",
				  declaration_builder_.telemetryParameterListInternCount());
		for (std::size_t index = 0; index < telemetry.declaration_kind_counts.size(); ++index) {
			const uint64_t count = telemetry.declaration_kind_counts[index];
			if (count == 0) {
				continue;
			}
			FLASH_LOG(General, Info,
					  "  semantic declaration kind ",
					  declKindLabel(static_cast<DeclKind>(index)),
					  " records: ",
					  count);
		}
		for (std::size_t index = 0; index < telemetry.entity_kind_counts.size(); ++index) {
			const uint64_t count = telemetry.entity_kind_counts[index];
			if (count == 0) {
				continue;
			}
			FLASH_LOG(General, Info,
					  "  semantic entity kind ",
					  declKindLabel(static_cast<DeclKind>(index)),
					  " records: ",
					  count);
		}
		FLASH_LOG(General, Info,
				  "  declaration arena used/reserved bytes: ",
				  telemetry.declaration_arena_used_bytes,
				  "/",
				  telemetry.declaration_arena_reserved_bytes);
		FLASH_LOG(General, Info,
				  "  entity arena used/reserved bytes: ",
				  telemetry.entity_arena_used_bytes,
				  "/",
				  telemetry.entity_arena_reserved_bytes);
		FLASH_LOG(General, Info,
				  "  syntax objects: ",
				  telemetry.syntax_objects);
		for (std::size_t index = 0; index < telemetry.syntax_family_counts.size(); ++index) {
			const uint64_t count = telemetry.syntax_family_counts[index];
			if (count == 0) {
				continue;
			}
			FLASH_LOG(General, Info,
					  "  syntax family ",
					  syntaxAstFamilyLabel(static_cast<SyntaxAstFamily>(index)),
					  " objects: ",
					  count);
		}
	}

private:
	static void applyDomainBytes(DomainByteStats& stats, uint64_t used, uint64_t reserved) {
		stats.current_bytes = used;
		if (used > stats.peak_bytes) {
			stats.peak_bytes = used;
		}
		stats.reserved_bytes = reserved;
		if (reserved > stats.peak_reserved_bytes) {
			stats.peak_reserved_bytes = reserved;
		}
	}

	static std::vector<FrontendContext*>& activeContextStack() {
		thread_local std::vector<FrontendContext*> stack;
		return stack;
	}

	static void pushActive(FrontendContext* context) {
		activeContextStack().push_back(context);
	}

	static void popActive(FrontendContext* context) {
		std::vector<FrontendContext*>& stack = activeContextStack();
		if (!stack.empty() && stack.back() == context) {
			stack.pop_back();
		}
	}

	void seedGlobalScopeRecord() {
		if (!scope_records_.empty()) {
			throw InternalError("FrontendContext: scope arena already contains records");
		}
		scope_records_.push_back(makeGlobalScopeRecord());
		current_scope_id_ = ScopeId{1};
	}

	void registerPersistentScopePublicationTable(SymbolTable& table);
	void releasePersistentScopePublicationTables();
	Parser& requireParserPublicationJournal() const;
	Parser& parserForPublicationMark(const FrontendPublicationJournalMark& mark) const;
	void journalQualifiedIdentifierRewrite(QualifiedIdentifierNode& node);
	friend void journalQualifiedIdentifierRewrite(QualifiedIdentifierNode& node);
	void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args,
		const TemplateEnvironmentSnapshotNode*& snapshot_node);
	friend void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args,
		const TemplateEnvironmentSnapshotNode*& snapshot_node);
	void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args);
	friend void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args);
	void journalStructDeclarationRewrite(StructDeclarationNode& node);
	friend void journalStructDeclarationRewrite(StructDeclarationNode& node);
	void journalFunctionDeclarationRewrite(FunctionDeclarationNode& node);
	friend void journalFunctionDeclarationRewrite(FunctionDeclarationNode& node);
	void journalConstructorDeclarationRewrite(ConstructorDeclarationNode& node);
	friend void journalConstructorDeclarationRewrite(ConstructorDeclarationNode& node);
	void journalDestructorDeclarationRewrite(DestructorDeclarationNode& node);
	friend void journalDestructorDeclarationRewrite(DestructorDeclarationNode& node);
	void journalDeclarationNodeRewrite(DeclarationNode& node);
	friend void journalDeclarationNodeRewrite(DeclarationNode& node);
	void journalEnumDeclarationRewrite(EnumDeclarationNode& node);
	friend void journalEnumDeclarationRewrite(EnumDeclarationNode& node);
	void journalTypedefDeclarationRewrite(TypedefDeclarationNode& node);
	friend void journalTypedefDeclarationRewrite(TypedefDeclarationNode& node);
	void journalNamespaceDeclarationRewrite(NamespaceDeclarationNode& node);
	friend void journalNamespaceDeclarationRewrite(NamespaceDeclarationNode& node);
	bool needsLegacyAstOwnerRewrite(void* owner) const;
	void appendLegacyAstOwnerRewrite(LegacyAstOwnerRewrite rewrite);
	template <typename T>
	friend void journalLegacyAstOwnerRewrite(T& owner);
	void journalTemplateFunctionDeclarationRewrite(TemplateFunctionDeclarationNode& node);
	friend void journalTemplateFunctionDeclarationRewrite(TemplateFunctionDeclarationNode& node);
	void journalTemplateClassDeclarationRewrite(TemplateClassDeclarationNode& node);
	friend void journalTemplateClassDeclarationRewrite(TemplateClassDeclarationNode& node);
	void journalTemplateAliasDeclarationRewrite(TemplateAliasNode& node);
	friend void journalTemplateAliasDeclarationRewrite(TemplateAliasNode& node);
	void journalTemplateVariableDeclarationRewrite(TemplateVariableDeclarationNode& node);
	friend void journalTemplateVariableDeclarationRewrite(TemplateVariableDeclarationNode& node);
	void journalFriendDeclarationRewrite(FriendDeclarationNode& node);
	friend void journalFriendDeclarationRewrite(FriendDeclarationNode& node);
	void journalVariableDeclarationRewrite(VariableDeclarationNode& node);
	friend void journalVariableDeclarationRewrite(VariableDeclarationNode& node);
	void journalTypeSpecifierRewrite(TypeSpecifierNode& node);
	friend void journalTypeSpecifierRewrite(TypeSpecifierNode& node);
	friend void journalTypeSpecifierRewriteImpl(TypeSpecifierNode& node);
	std::array<DomainByteStats, 4> domain_stats_{};
	std::array<uint64_t, static_cast<std::size_t>(SyntaxAstFamily::Count)> syntax_family_counts_{};
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> declaration_kind_counts_{};
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> entity_kind_counts_{};
	// Scratch limit diagnostics are owned here; legacy diagnostics stay in CompileContext.
	DiagnosticEngine diagnostics_;
	MonotonicScratchArena scratch_arena_{diagnostics_, kScratchByteLimit};
	ScratchProbeRegistry scratch_registry_;
	SemanticArenaAccounting semantic_accounting_;
	std::vector<BinaryOperatorCallTarget> binary_operator_calls_;
	CanonicalTypeTable canonical_types_{semantic_accounting_};
	DependentExpressionTable dependent_expressions_;
	TransactionalSemanticExpressionResults semantic_expression_results_;
	SemanticBinaryOperationFactsTable binary_operation_facts_;
	SemanticComparisonRewriteFactsTable comparison_rewrite_facts_;
	SemanticConstructorSelectionFactsTable constructor_selection_facts_;
	SemanticLambdaConversionFactsTable lambda_conversion_facts_;
	SemanticStaticMemberQueryFactsTable static_member_query_facts_;
	SemanticNrvoFactsTable nrvo_facts_;
	ChunkedVector<ExprId, kNrvoExitExprChunkSize> nrvo_exit_expr_ids_;
	SemanticNewExpressionFactsTable new_expression_facts_;
	SemanticNewExpressionInitializerFactsTable new_expression_initializer_facts_;
	ChunkedVector<SemanticNewExpressionInitializerLeaf, kNewExpressionInitializerLeafChunkSize> new_expression_initializer_leaves_;
	ChunkedVector<const ASTNode*, kNewExpressionInitializerArgumentChunkSize> new_expression_initializer_arguments_;
	TemplateDeclTable template_decls_;
	ContextSpecializationRegistry specialization_identities_;
	DeclarationBuilder declaration_builder_{canonical_types_, semantic_accounting_};
	ChunkedVector<ScopeRecord, kScopeArenaChunkSize> scope_records_;
	ScopeId current_scope_id_{1};
	std::vector<SymbolTable*> persistent_scope_publication_tables_;
	std::vector<LegacyQualifiedIdentifierRewrite> legacy_qualified_identifier_rewrites_;
	size_t legacy_qualified_identifier_rewrite_segment_start_ = 0;
	std::vector<LegacyOuterTemplateBindingRewrite> legacy_outer_template_binding_rewrites_;
	size_t legacy_outer_template_binding_rewrite_segment_start_ = 0;
	std::vector<LegacyStructDeclarationRewrite> legacy_struct_declaration_rewrites_;
	size_t legacy_struct_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyFunctionDeclarationRewrite> legacy_function_declaration_rewrites_;
	size_t legacy_function_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyConstructorDeclarationRewrite> legacy_constructor_declaration_rewrites_;
	size_t legacy_constructor_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyDestructorDeclarationRewrite> legacy_destructor_declaration_rewrites_;
	size_t legacy_destructor_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyDeclarationNodeRewrite> legacy_declaration_node_rewrites_;
	size_t legacy_declaration_node_rewrite_segment_start_ = 0;
	std::vector<LegacyEnumDeclarationRewrite> legacy_enum_declaration_rewrites_;
	size_t legacy_enum_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyTypedefDeclarationRewrite> legacy_typedef_declaration_rewrites_;
	size_t legacy_typedef_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyNamespaceDeclarationRewrite> legacy_namespace_declaration_rewrites_;
	size_t legacy_namespace_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyAstOwnerRewrite> legacy_ast_owner_rewrites_;
	size_t legacy_ast_owner_rewrite_segment_start_ = 0;
	std::vector<LegacyTemplateFunctionDeclarationRewrite> legacy_template_function_declaration_rewrites_;
	size_t legacy_template_function_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyTemplateClassDeclarationRewrite> legacy_template_class_declaration_rewrites_;
	size_t legacy_template_class_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyTemplateAliasDeclarationRewrite> legacy_template_alias_declaration_rewrites_;
	size_t legacy_template_alias_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyTemplateVariableDeclarationRewrite> legacy_template_variable_declaration_rewrites_;
	size_t legacy_template_variable_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyFriendDeclarationRewrite> legacy_friend_declaration_rewrites_;
	size_t legacy_friend_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyVariableDeclarationRewrite> legacy_variable_declaration_rewrites_;
	size_t legacy_variable_declaration_rewrite_segment_start_ = 0;
	std::vector<LegacyTypeSpecifierRewrite> legacy_type_specifier_rewrites_;
	size_t legacy_type_specifier_rewrite_segment_start_ = 0;
	Parser* parser_publication_journal_ = nullptr;
	SemanticAnalysis* semantic_analysis_ = nullptr;
	std::array<char, 12> msvc_anonymous_namespace_component_{};
	bool msvc_anonymous_namespace_component_ready_ = false;
	size_t publication_transaction_depth_ = 0;

	friend FrontendPublicationJournalMark beginFrontendPublicationJournal(FrontendContext& context);
	friend Parser& validateFrontendPublicationJournal(const FrontendContext& context, const FrontendPublicationJournalMark& mark, bool rollback);
	friend void commitFrontendPublicationJournal(
		FrontendContext& context,
		FrontendPublicationJournalMark mark);
	friend void rollbackFrontendPublicationJournal(
		FrontendContext& context,
		FrontendPublicationJournalMark mark);
};

static_assert(!std::is_copy_constructible_v<FrontendContext>);
static_assert(!std::is_move_constructible_v<FrontendContext>);

inline uint32_t& speculativeParseRegionDepth() {
	static thread_local uint32_t depth = 0;
	return depth;
}

// Active while a declaration/expression lookahead has saved the token position and not yet committed it.
class SpeculativeParseRegion {
public:
	SpeculativeParseRegion() { ++speculativeParseRegionDepth(); }
	~SpeculativeParseRegion() { --speculativeParseRegionDepth(); }
	SpeculativeParseRegion(const SpeculativeParseRegion&) = delete;
	SpeculativeParseRegion& operator=(const SpeculativeParseRegion&) = delete;
};

inline bool inSpeculativeParseRegion() {
	return speculativeParseRegionDepth() != 0;
}

inline FrontendContext* frontendContext() {
	return FrontendContext::active();
}

inline FrontendContext& requireFrontendContext() {
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		throw InternalError("operation requires an active FrontendContext");
	}
	return *context;
}
