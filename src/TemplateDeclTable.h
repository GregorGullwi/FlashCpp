#pragma once

#include "CompileError.h"
#include "FrontendIds.h"
#include "StringTable.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class ASTNode;
class TemplateDeclTableTransaction;

// Context-local publication of template declaration identity for boundary 3A.
// Primary TemplateDeclId is keyed by OwnerId + spelling +
// primary kind (+ signature index for function primaries) for redeclaration
// merge; the spelling is a lookup key only and does not participate in
// canonical TypeId equality (that uses TemplateDeclId + parameter index).
// OwnerId may be a namespace-mapped owner (namespace/global primaries), a
// class-owned owner from ownerIdFromClassEntity, or a template-owned owner
// from ownerIdFromTemplateDecl (direct member class primaries under a
// published class template). Function primaries use a distinct kind so they
// cannot share slots with class primaries. Distinct free function-template
// overloads use distinct signature indices; matching shapes reuse the same
// TemplateDeclId. Partial parameter environments reuse these slots with a
// disjoint kind, primary-owned OwnerId, empty spelling, and canonical pattern TypeId.
class TemplateDeclTable {
public:
	enum class DeclarationKind : uint8_t {
		Class = 0,
		Function = 1,
		Alias = 2,
		Variable = 3,
		ClassPartialEnvironment = 4,
		ClassFullSpecialization = 5,
	};

	TemplateDeclId publishPrimaryClassTemplate(OwnerId owner, StringHandle name) {
		return publishDeclaration(owner, name, DeclarationKind::Class, 0u);
	}

	std::optional<TemplateDeclId> findPrimaryClassTemplate(OwnerId owner, StringHandle name) const {
		return findPrimary(owner, name, DeclarationKind::Class, 0u);
	}

	// Semantic owner used when a class primary was published. A template-owned
	// owner identifies the enclosing class template; a class-owned owner
	// identifies a non-template enclosing class EntityId.
	std::optional<OwnerId> primaryClassTemplateOwner(TemplateDeclId id) const {
		if (!id) return std::nullopt;
		const auto found = keys_by_id_.find(id.value);
		if (found == keys_by_id_.end() || found->second.kind != DeclarationKind::Class) {
			return std::nullopt;
		}
		return OwnerId{found->second.owner_value};
	}

	// Recover the primary published by a class-partial environment id. The
	// environment's owner is the template-owned owner of that primary, so the
	// published declaration identity carries it without consulting a spelling.
	std::optional<TemplateDeclId> classPartialEnvironmentPrimary(TemplateDeclId environment) const {
		if (!environment) return std::nullopt;
		const auto found = keys_by_id_.find(environment.value);
		if (found == keys_by_id_.end() || found->second.kind != DeclarationKind::ClassPartialEnvironment) {
			return std::nullopt;
		}
		return templateDeclFromOwnerId(OwnerId{found->second.owner_value});
	}

	// Namespace or class owner under which an alias primary was published.
	// Alias primaries have no overloads, so the key carries no signature index.
	std::optional<OwnerId> primaryAliasTemplateOwner(TemplateDeclId id) const {
		if (!id) return std::nullopt;
		const auto found = keys_by_id_.find(id.value);
		if (found == keys_by_id_.end() || found->second.kind != DeclarationKind::Alias) {
			return std::nullopt;
		}
		return OwnerId{found->second.owner_value};
	}

	// A partial owns its parameter environment, while instantiated class identity
	// still names the primary. The canonical pattern alpha-normalizes partial
	// parameters to primary/index placeholders; spelling is absent from this key.
	// Pack expansion markers and concept constraints are also absent from the
	// normalized pattern, so the caller supplies a stable declaration identity.
	// An empty identity is an unconstrained partial with no pack expansion.
	TemplateDeclId publishClassPartialEnvironment(TemplateDeclId primary, TypeId normalized_pattern, StringHandle declaration_identity) {
		if (!primary || !normalized_pattern) throw InternalError("template decl: invalid partial environment key");
		if (!primary_class_patterns_.contains(primary.value)) {
			const auto published = keys_by_id_.find(primary.value);
			if (published == keys_by_id_.end() || published->second.kind != DeclarationKind::Class) {
				throw InternalError("template decl: partial environment requires a published class primary");
			}
		}
		return publishDeclaration(
			ownerIdFromTemplateDecl(primary),
			declaration_identity,
			DeclarationKind::ClassPartialEnvironment,
			normalized_pattern.value);
	}

	// Named classes declared in a full specialization belong to that concrete definition.
	TemplateDeclId publishClassFullSpecialization(TemplateDeclId primary, TypeId specialization) {
		if (!primary || !specialization) {
			throw InternalError("template decl: invalid full specialization key");
		}
		return publishDeclaration(ownerIdFromTemplateDecl(primary), StringHandle{}, DeclarationKind::ClassFullSpecialization, specialization.value);
	}

	// Member alias-template primaries publish under the same OwnerId
	// derivation as member class templates; there are no alias overloads, so
	// the signature index is always 0.
	TemplateDeclId publishPrimaryAliasTemplate(OwnerId owner, StringHandle name) {
		return publishDeclaration(owner, name, DeclarationKind::Alias, 0u);
	}

	std::optional<TemplateDeclId> findPrimaryAliasTemplate(OwnerId owner, StringHandle name) const {
		return findPrimary(owner, name, DeclarationKind::Alias, 0u);
	}

	// Member variable-template primaries publish under the same OwnerId
	// derivation as member class templates; there are no variable overloads,
	// so the signature index is always 0.
	TemplateDeclId publishPrimaryVariableTemplate(OwnerId owner, StringHandle name) {
		return publishDeclaration(owner, name, DeclarationKind::Variable, 0u);
	}

	std::optional<TemplateDeclId> findPrimaryVariableTemplate(OwnerId owner, StringHandle name) const {
		return findPrimary(owner, name, DeclarationKind::Variable, 0u);
	}

	std::optional<OwnerId> primaryVariableTemplateOwner(TemplateDeclId id) const {
		if (!id) {
			return std::nullopt;
		}
		const auto found = keys_by_id_.find(id.value);
		if (found == keys_by_id_.end() || found->second.kind != DeclarationKind::Variable) {
			return std::nullopt;
		}
		return OwnerId{found->second.owner_value};
	}

	// signature_index discriminates free function-template overloads under the
	// same OwnerId + name. Callers assign indices by structural signature shape.
	TemplateDeclId publishPrimaryFunctionTemplate(
		OwnerId owner,
		StringHandle name,
		uint32_t signature_index) {
		return publishDeclaration(owner, name, DeclarationKind::Function, signature_index);
	}

	std::optional<TemplateDeclId> findPrimaryFunctionTemplate(
		OwnerId owner,
		StringHandle name,
		uint32_t signature_index) const {
		return findPrimary(owner, name, DeclarationKind::Function, signature_index);
	}

	// Published primary for an owner + spelling, independent of the structural
	// signature index. All overloads under one key share the same spelling, so
	// mangling can recover the authoritative name without guessing an index.
	// The lowest id keeps the answer deterministic.
	std::optional<TemplateDeclId> findPrimaryFunctionTemplateByOwnerAndName(OwnerId owner, StringHandle name) const {
		if (!owner || !name.isValid()) {
			return std::nullopt;
		}
		std::optional<TemplateDeclId> found;
		for (const auto& [key, id] : ids_by_key_) {
			if (key.kind != DeclarationKind::Function || key.owner_value != owner.value || key.name != name) {
				continue;
			}
			if (!found || id.value < found->value) {
				found = id;
			}
		}
		return found;
	}

	// Declaration facts recoverable from an already published function primary.
	// Spelling is a lookup key; it never becomes an identity here.
	std::optional<OwnerId> primaryFunctionTemplateOwner(TemplateDeclId id) const {
		if (!id) {
			return std::nullopt;
		}
		for (const auto& [key, candidate] : ids_by_key_) {
			if (candidate == id && key.kind == DeclarationKind::Function) {
				return OwnerId{key.owner_value};
			}
		}
		return std::nullopt;
	}

	std::optional<StringHandle> primaryFunctionTemplateName(TemplateDeclId id) const {
		if (!id) {
			return std::nullopt;
		}
		for (const auto& [key, candidate] : ids_by_key_) {
			if (candidate == id && key.kind == DeclarationKind::Function) {
				return key.name;
			}
		}
		return std::nullopt;
	}

	// Next unused signature index for OwnerId + name function primaries.
	uint32_t nextFunctionSignatureIndex(OwnerId owner, StringHandle name) const {
		if (!owner || !name.isValid()) {
			return 0u;
		}
		uint32_t count = 0;
		for (const auto& [key, id] : ids_by_key_) {
			(void)id;
			if (key.owner_value == owner.value &&
				key.name == name &&
				key.kind == DeclarationKind::Function) {
				++count;
			}
		}
		return count;
	}

	size_t size() const {
		return ids_by_key_.size();
	}

	// A concrete alias specialization keeps the canonical type it materialized
	// to. The key is the alias specialization TypeId, not its spelling, and the
	// fact is journaled so a rolled-back probe cannot leave a stale target.
	void publishCanonicalAliasTarget(TypeId alias, TypeId target) {
		if (!alias || !target) throw InternalError("template decl: invalid canonical alias target publication");
		const auto [it, inserted] = canonical_alias_targets_.try_emplace(alias.value, target);
		if (!inserted && it->second != target) {
			throw InternalError("template decl: conflicting canonical alias target publication");
		}
		if (inserted && !transaction_marks_.empty()) {
			Mutation mutation;
			mutation.kind = MutationKind::AliasCanonicalTarget;
			mutation.id = alias.value;
			transaction_log_.push_back(std::move(mutation));
		}
	}

	std::optional<TypeId> canonicalAliasTarget(TypeId alias) const {
		if (!alias) return std::nullopt;
		const auto found = canonical_alias_targets_.find(alias.value);
		return found == canonical_alias_targets_.end() ? std::nullopt : std::optional<TypeId>(found->second);
	}

	// Anchor the syntax node of a published primary class template under its
	// TemplateDeclId so identity-based resolution (owner EntityId + member
	// name) can yield the instantiable pattern without a spelling lookup.
	// A later attach replaces an earlier one, matching the registry's
	// forward-to-definition replace. Attaching for an unpublished id is an
	// internal error.
	void attachPrimaryClassTemplatePattern(TemplateDeclId id, ASTNode pattern) {
		if (!id || !hasPrimary(id)) {
			throw InternalError("template decl: attach pattern for unpublished TemplateDeclId");
		}
		recordPatternMutation(MutationKind::ClassPattern, id.value, primary_class_patterns_);
		primary_class_patterns_.insert_or_assign(id.value, pattern);
	}

	std::optional<ASTNode> primaryClassTemplatePattern(TemplateDeclId id) const {
		const auto found = primary_class_patterns_.find(id.value);
		if (found == primary_class_patterns_.end()) {
			return std::nullopt;
		}
		return found->second;
	}

	// Anchor the syntax node of a published primary alias template under its
	// TemplateDeclId so identity-based resolution yields the alias node
	// without a spelling lookup. Same replace and fail-closed rules as the
	// class-pattern anchor.
	void attachPrimaryAliasPattern(TemplateDeclId id, ASTNode pattern) {
		if (!id || !hasPrimary(id)) {
			throw InternalError("template decl: attach alias pattern for unpublished TemplateDeclId");
		}
		recordPatternMutation(MutationKind::AliasPattern, id.value, primary_alias_patterns_);
		primary_alias_patterns_.insert_or_assign(id.value, pattern);
	}

	std::optional<ASTNode> primaryAliasPattern(TemplateDeclId id) const {
		const auto found = primary_alias_patterns_.find(id.value);
		if (found == primary_alias_patterns_.end()) {
			return std::nullopt;
		}
		return found->second;
	}

	// Anchor the syntax node of a published primary variable template under
	// its TemplateDeclId so identity-based resolution yields the variable
	// node without a spelling lookup. Same replace and fail-closed rules as
	// the class-pattern anchor.
	void attachPrimaryVariablePattern(TemplateDeclId id, ASTNode pattern) {
		if (!id || !hasPrimary(id)) {
			throw InternalError("template decl: attach variable pattern for unpublished TemplateDeclId");
		}
		recordPatternMutation(MutationKind::VariablePattern, id.value, primary_variable_patterns_);
		primary_variable_patterns_.insert_or_assign(id.value, pattern);
	}

	std::optional<ASTNode> primaryVariablePattern(TemplateDeclId id) const {
		const auto found = primary_variable_patterns_.find(id.value);
		if (found == primary_variable_patterns_.end()) {
			return std::nullopt;
		}
		return found->second;
	}

	// The legacy instance-name bridge needs an owner-derived disambiguator only
	// when two member class-template primaries share the same simple spelling.
	// Both class-owned and template-owned primaries are members; namespace
	// primaries retain their existing spelling path.
	bool hasConflictingMemberOwnedPrimaryClassTemplate(
		StringHandle name,
		TemplateDeclId primary) const {
		return hasConflictingMemberOwnedPrimary(DeclarationKind::Class, name, primary);
	}

	// The class-template instance-key bridge uses the simple primary spelling.
	// Distinct primaries with that spelling can be owned by namespaces, classes,
	// or enclosing templates, so disambiguate across every owner kind.
	bool hasConflictingPrimaryClassTemplate(StringHandle name, TemplateDeclId primary) const {
		for (const auto& [key, candidate] : ids_by_key_) {
			if (key.name == name && key.kind == DeclarationKind::Class && candidate != primary) {
				return true;
			}
		}
		return false;
	}

	// Same test for member variable-template primaries feeding the
	// variable-template instance-key stem. Class-owned and template-owned
	// primaries both collide on the legacy simple-member stem; namespace
	// primaries retain their spelling path.
	bool hasConflictingMemberOwnedPrimaryVariableTemplate(
		StringHandle name,
		TemplateDeclId primary) const {
		return hasConflictingMemberOwnedPrimary(DeclarationKind::Variable, name, primary);
	}

private:
	friend class TemplateDeclTableTransaction;
	enum class MutationKind : uint8_t {
		PrimaryInsertion,
		ClassPattern,
		AliasPattern,
		VariablePattern,
		AliasCanonicalTarget,
	};

	bool hasConflictingMemberOwnedPrimary(DeclarationKind kind, StringHandle name, TemplateDeclId primary) const {
		for (const auto& [key, candidate] : ids_by_key_) {
			const OwnerId owner{key.owner_value};
			if (key.name == name &&
				key.kind == kind &&
				(isClassOwnedOwnerId(owner) || isTemplateOwnedOwnerId(owner)) &&
				candidate != primary) {
				return true;
			}
		}
		return false;
	}

	bool hasConflictingClassOwnedPrimary(DeclarationKind kind, StringHandle name, TemplateDeclId primary) const {
		for (const auto& [key, candidate] : ids_by_key_) {
			if (key.name == name &&
				key.kind == kind &&
				isClassOwnedOwnerId(OwnerId{key.owner_value}) &&
				candidate != primary) {
				return true;
			}
		}
		return false;
	}

	struct Key {
		uint32_t owner_value = 0;
		StringHandle name;
		DeclarationKind kind = DeclarationKind::Class;
		uint32_t signature_index = 0;

		friend bool operator==(Key lhs, Key rhs) {
			return lhs.owner_value == rhs.owner_value &&
				lhs.name == rhs.name &&
				lhs.kind == rhs.kind &&
				lhs.signature_index == rhs.signature_index;
		}
	};

	struct KeyHash {
		size_t operator()(Key key) const {
			return (static_cast<size_t>(key.owner_value) * 1315423911u) ^
				key.name.hash() ^
				(static_cast<size_t>(key.kind) * 2654435761u) ^
				(static_cast<size_t>(key.signature_index) * 40503u);
		}
	};

	struct Mutation {
		MutationKind kind = MutationKind::PrimaryInsertion;
		Key key{};
		uint32_t id = 0;
		std::optional<ASTNode> previous_pattern;
	};

	TemplateDeclId publishDeclaration(OwnerId owner, StringHandle name, DeclarationKind kind, uint32_t signature_index) {
		if (!owner) {
			throw InternalError("template decl: invalid OwnerId");
		}
		const bool structural_class_key = kind == DeclarationKind::ClassPartialEnvironment || kind == DeclarationKind::ClassFullSpecialization;
		if (!name.isValid() && !structural_class_key) {
			throw InternalError("template decl: invalid template name");
		}
		if (kind != DeclarationKind::Function && !structural_class_key && signature_index != 0u) {
			throw InternalError("template decl: non-function primary signature index must be 0");
		}
		const Key key{owner.value, name, kind, signature_index};
		const auto existing = ids_by_key_.find(key);
		if (existing != ids_by_key_.end()) {
			return existing->second;
		}
		if (ids_by_key_.size() >= kOwnerIdPayloadMask) {
			throw InternalError("template decl: TemplateDeclId overflow");
		}
		const uint32_t raw = static_cast<uint32_t>(ids_by_key_.size() + 1u);
		const TemplateDeclId id{raw};
		if (!transaction_marks_.empty()) {
			Mutation mutation;
			mutation.kind = MutationKind::PrimaryInsertion;
			mutation.key = key;
			mutation.id = raw;
			transaction_log_.push_back(std::move(mutation));
		}
		ids_by_key_.emplace(key, id);
		keys_by_id_.emplace(raw, key);
		published_ids_.insert(raw);
		return id;
	}

	template <typename PatternMap>
	void recordPatternMutation(
		MutationKind kind,
		uint32_t id,
		const PatternMap& patterns) {
		if (transaction_marks_.empty()) {
			return;
		}
		Mutation mutation;
		mutation.kind = kind;
		mutation.id = id;
		const auto found = patterns.find(id);
		if (found != patterns.end()) {
			mutation.previous_pattern = found->second;
		}
		transaction_log_.push_back(std::move(mutation));
	}

	size_t beginTransaction() {
		transaction_marks_.push_back(transaction_log_.size());
		return transaction_marks_.size();
	}

	void commitTransaction(size_t depth) {
		validateTransactionDepth(depth);
		transaction_marks_.pop_back();
		if (transaction_marks_.empty()) {
			transaction_log_.clear();
		}
	}

	void rollbackTransaction(size_t depth) {
		validateTransactionDepth(depth);
		const size_t mark = transaction_marks_.back();
		for (size_t index = transaction_log_.size(); index > mark; --index) {
			undoMutation(transaction_log_[index - 1]);
		}
		transaction_log_.resize(mark);
		transaction_marks_.pop_back();
		if (transaction_marks_.empty()) {
			transaction_log_.clear();
		}
	}

	void validateTransactionDepth(size_t depth) const {
		if (transaction_marks_.empty() || transaction_marks_.size() != depth) {
			throw InternalError("template decl: transactions must close in nesting order");
		}
	}

	void undoMutation(const Mutation& mutation) {
		switch (mutation.kind) {
		case MutationKind::PrimaryInsertion:
			ids_by_key_.erase(mutation.key);
			keys_by_id_.erase(mutation.id);
			published_ids_.erase(mutation.id);
			break;
		case MutationKind::ClassPattern:
			restorePattern(primary_class_patterns_, mutation);
			break;
		case MutationKind::AliasPattern:
			restorePattern(primary_alias_patterns_, mutation);
			break;
		case MutationKind::VariablePattern:
			restorePattern(primary_variable_patterns_, mutation);
			break;
		case MutationKind::AliasCanonicalTarget:
			canonical_alias_targets_.erase(mutation.id);
			break;
		}
	}

	template <typename PatternMap>
	void restorePattern(PatternMap& patterns, const Mutation& mutation) {
		if (mutation.previous_pattern.has_value()) {
			patterns.insert_or_assign(mutation.id, *mutation.previous_pattern);
		} else {
			patterns.erase(mutation.id);
		}
	}

	std::optional<TemplateDeclId> findPrimary(OwnerId owner, StringHandle name, DeclarationKind kind, uint32_t signature_index) const {
		if (!owner || !name.isValid()) {
			return std::nullopt;
		}
		const auto existing =
			ids_by_key_.find(Key{owner.value, name, kind, signature_index});
		if (existing == ids_by_key_.end()) {
			return std::nullopt;
		}
		return existing->second;
	}

	bool hasPrimary(TemplateDeclId id) const {
		if (!id) {
			return false;
		}
		const auto found = published_ids_.find(id.value);
		return found != published_ids_.end();
	}

	std::unordered_map<Key, TemplateDeclId, KeyHash> ids_by_key_;
	std::unordered_map<uint32_t, Key> keys_by_id_;
	std::unordered_set<uint32_t> published_ids_;
	std::unordered_map<uint32_t, ASTNode> primary_class_patterns_;
	std::unordered_map<uint32_t, ASTNode> primary_alias_patterns_;
	std::unordered_map<uint32_t, ASTNode> primary_variable_patterns_;
	std::unordered_map<uint32_t, TypeId> canonical_alias_targets_;
	std::vector<size_t> transaction_marks_;
	std::vector<Mutation> transaction_log_;
};

// Frontend scratch transactions also cover template identity and its syntax
// anchors. Journal rollback preserves nested probe semantics, including
// forward-to-definition pattern replacement.
class TemplateDeclTableTransaction {
public:
	explicit TemplateDeclTableTransaction(TemplateDeclTable& table)
		: table_(table), depth_(table.beginTransaction()) {}
	~TemplateDeclTableTransaction() {
		if (active_) {
			table_.rollbackTransaction(depth_);
		}
	}
	TemplateDeclTableTransaction(const TemplateDeclTableTransaction&) = delete;
	TemplateDeclTableTransaction& operator=(const TemplateDeclTableTransaction&) = delete;

	void commit() {
		if (active_) {
			table_.commitTransaction(depth_);
			active_ = false;
		}
	}
	void validateCompletion() const {
		if (active_) {
			table_.validateTransactionDepth(depth_);
		}
	}
	void rollback() {
		if (active_) {
			table_.rollbackTransaction(depth_);
			active_ = false;
		}
	}

private:
	TemplateDeclTable& table_;
	size_t depth_ = 0;
	bool active_ = true;
};
