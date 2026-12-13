#include <iterator>

#include "DeclarationBuilder.h"

#include "AstNodeTypes.h"
#include "CanonicalTypeAdapter.h"
#include "CompileError.h"
#include "SymbolTable.h"

#include <cassert>

DeclarationBuilder::DeclarationBuilder(CanonicalTypeTable& types, SemanticArenaAccounting& accounting)
	: canonical_types_(types), accounting_(accounting) {}

DeclarationBuilder::~DeclarationBuilder() = default;

std::size_t DeclarationBuilder::telemetryDeclaratorInternCount() const {
	return unmigrated_declarator_types_.size() + canonical_declarator_ids_.size();
}

std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> DeclarationBuilder::declarationKindCounts() const {
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> counts{};
	for (std::size_t index = 0; index < declarations_.size(); ++index) {
		const uint8_t kind_value = declarations_[index].kind;
		assert(kind_value < static_cast<uint8_t>(DeclKind::Count));
		++counts[kind_value];
	}
	return counts;
}

std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> DeclarationBuilder::entityKindCounts() const {
	std::array<uint64_t, static_cast<std::size_t>(DeclKind::Count)> counts{};
	for (std::size_t index = 0; index < entities_.size(); ++index) {
		const uint8_t kind_value = entities_[index].kind;
		assert(kind_value < static_cast<uint8_t>(DeclKind::Count));
		++counts[kind_value];
	}
	return counts;
}

PreparedFunctionPublication::PreparedFunctionPublication(
	PublishStatus status,
	EntityId entity_id,
	ScopeId lexical_scope_id,
	OwnerId owner_id,
	StringHandle name,
	TelemetryTypeId signature_id,
	TelemetryTypeId return_type_id,
	uint8_t flags)
	: status_(status)
	, entity_id_(entity_id)
	, lexical_scope_id_(lexical_scope_id)
	, owner_id_(owner_id)
	, name_(name)
	, signature_id_(signature_id)
	, return_type_id_(return_type_id)
	, flags_(flags)
	, consumed_(0) {
}

PreparedFunctionPublication::PreparedFunctionPublication(PreparedFunctionPublication&& other) noexcept
	: status_(other.status_)
	, entity_id_(other.entity_id_)
	, lexical_scope_id_(other.lexical_scope_id_)
	, owner_id_(other.owner_id_)
	, name_(other.name_)
	, signature_id_(other.signature_id_)
	, return_type_id_(other.return_type_id_)
	, flags_(other.flags_)
	, consumed_(other.consumed_) {
	other.consumed_ = 1;
	other.status_ = PublishStatus::Rejected;
}

PreparedFunctionPublication& PreparedFunctionPublication::operator=(PreparedFunctionPublication&& other) noexcept {
	if (this == &other) {
		return *this;
	}
	status_ = other.status_;
	entity_id_ = other.entity_id_;
	lexical_scope_id_ = other.lexical_scope_id_;
	owner_id_ = other.owner_id_;
	name_ = other.name_;
	signature_id_ = other.signature_id_;
	return_type_id_ = other.return_type_id_;
	flags_ = other.flags_;
	consumed_ = other.consumed_;
	other.consumed_ = 1;
	other.status_ = PublishStatus::Rejected;
	return *this;
}

void PreparedFunctionPublication::consume() {
	if (consumed_ != 0) {
		throw InternalError("DeclarationBuilder: PreparedFunctionPublication already committed");
	}
	consumed_ = 1;
}

PreparedClassPublication::PreparedClassPublication(
	PublishStatus status,
	EntityId entity_id,
	ScopeId lexical_scope_id,
	OwnerId owner_id,
	StringHandle name,
	DeclKind kind,
	uint8_t flags)
	: status_(status)
	, entity_id_(entity_id)
	, lexical_scope_id_(lexical_scope_id)
	, owner_id_(owner_id)
	, name_(name)
	, kind_(kind)
	, flags_(flags)
	, consumed_(0) {
}

PreparedClassPublication::PreparedClassPublication(PreparedClassPublication&& other) noexcept
	: status_(other.status_)
	, entity_id_(other.entity_id_)
	, lexical_scope_id_(other.lexical_scope_id_)
	, owner_id_(other.owner_id_)
	, name_(other.name_)
	, kind_(other.kind_)
	, flags_(other.flags_)
	, consumed_(other.consumed_) {
	other.consumed_ = 1;
	other.status_ = PublishStatus::Rejected;
}

PreparedClassPublication& PreparedClassPublication::operator=(PreparedClassPublication&& other) noexcept {
	if (this == &other) {
		return *this;
	}
	status_ = other.status_;
	entity_id_ = other.entity_id_;
	lexical_scope_id_ = other.lexical_scope_id_;
	owner_id_ = other.owner_id_;
	name_ = other.name_;
	kind_ = other.kind_;
	flags_ = other.flags_;
	consumed_ = other.consumed_;
	other.consumed_ = 1;
	other.status_ = PublishStatus::Rejected;
	return *this;
}

void PreparedClassPublication::consume() {
	if (consumed_ != 0) {
		throw InternalError("DeclarationBuilder: PreparedClassPublication already committed");
	}
	consumed_ = 1;
}

PublishResult DeclarationBuilder::makeRejected(EntityId existing_entity) {
	return PublishResult{PublishStatus::Rejected, DeclId{}, existing_entity};
}

uint8_t DeclarationBuilder::requestFlags(const FunctionDeclRequest& request) {
	uint8_t flags = 0;
	if (request.is_static) {
		flags |= DeclarationFlags::IsStaticFunction;
	}
	if (request.is_definition) {
		flags = static_cast<uint8_t>(flags | DeclarationFlags::IsDefinition);
	}
	if (request.is_inline || request.is_constexpr) {
		flags = static_cast<uint8_t>(flags | DeclarationFlags::IsInline);
	}
	if (request.is_constexpr) {
		flags = static_cast<uint8_t>(flags | DeclarationFlags::IsConstexpr);
	}
	return flags;
}

uint8_t DeclarationBuilder::requestFlags(const ClassDeclRequest& request) {
	uint8_t flags = 0;
	if (request.kind == DeclKind::Variable && request.object_form != NamespaceObjectForm::Unspecified && !request.owner_id) {
		flags |= DeclarationFlags::IsOrdinaryNamespaceObject;
		if (request.object_form == NamespaceObjectForm::Volatile) {
			flags |= DeclarationFlags::IsVolatileObject;
		}
	}
	if (request.is_definition) {
		flags = static_cast<uint8_t>(flags | DeclarationFlags::IsDefinition);
	}
	return flags;
}

bool DeclarationBuilder::hasFlag(uint8_t flags, uint8_t bit) {
	return (flags & bit) != 0;
}

bool DeclarationBuilder::isPublishableScopeType(ScopeType scope_type) {
	return scope_type == ScopeType::Global || scope_type == ScopeType::Namespace;
}

std::optional<DeclarationBuilder::PublicationTarget> DeclarationBuilder::resolvePublicationTarget(
	const SymbolTable& symbol_table,
	ScopeId lexical_scope_id) {
	if (!lexical_scope_id) {
		return std::nullopt;
	}

	const ScopeMetadataView metadata = readScopeMetadata(symbol_table, lexical_scope_id);
	if (!isPublishableScopeType(metadata.scope_type)) {
		return std::nullopt;
	}

	OwnerId owner_id{};
	if (metadata.scope_type == ScopeType::Global) {
		owner_id = ownerIdFromNamespaceHandle(NamespaceRegistry::GLOBAL_NAMESPACE);
	} else {
		owner_id = ownerIdFromNamespaceHandle(metadata.namespace_handle);
	}
	if (!owner_id) {
		return std::nullopt;
	}

	return PublicationTarget{lexical_scope_id, owner_id};
}

bool DeclarationBuilder::isValidRequest(const FunctionDeclRequest& request) const {
	if (!request.lexical_scope_id) {
		return false;
	}
	if (!request.name.isValid()) {
		return false;
	}
	if (!request.signature_id) {
		return false;
	}
	if (!request.return_type_id) {
		return false;
	}
	if (request.language_linkage != LanguageLinkage::CPlusPlus) {
		return false;
	}
	return true;
}

bool DeclarationBuilder::isValidRequest(const ClassDeclRequest& request) const {
	if (!request.lexical_scope_id) {
		return false;
	}
	if (!request.name.isValid()) {
		return false;
	}
	return request.kind == DeclKind::Class || request.kind == DeclKind::Enum || request.kind == DeclKind::Variable;
}

DeclId DeclarationBuilder::allocateDeclaration(DeclarationRecord record) {
	if (declarations_.size() >= 0xffffffffu) {
		throw InternalError("DeclarationBuilder: DeclId space exhausted");
	}
	const DeclId id{static_cast<uint32_t>(declarations_.size() + 1)};
	record.id = id;
	declarations_.push_back(record);
	noteSemanticArenaPeaks();
	return id;
}

EntityId DeclarationBuilder::allocateEntity(EntityRecord record) {
	if (entities_.size() >= 0xffffffffu) {
		throw InternalError("DeclarationBuilder: EntityId space exhausted");
	}
	const EntityId id{static_cast<uint32_t>(entities_.size() + 1)};
	record.id = id;
	entities_.push_back(record);
	noteSemanticArenaPeaks();
	return id;
}

void DeclarationBuilder::noteSemanticArenaPeaks() {
	const uint64_t used = declarations_.usedBytes() + entities_.usedBytes();
	const uint64_t reserved = declarations_.reservedBytes() + entities_.reservedBytes();
	accounting_.update(SemanticArenaComponent::Declarations, used, reserved);
	if (used > peak_used_bytes_) {
		peak_used_bytes_ = used;
	}
	if (reserved > peak_reserved_bytes_) {
		peak_reserved_bytes_ = reserved;
	}
}

const DeclarationRecord& DeclarationBuilder::declaration(DeclId decl_id) const {
	if (!decl_id || decl_id.value > declarations_.size()) {
		throw InternalError("DeclarationBuilder: invalid DeclId");
	}
	return declarations_[decl_id.value - 1];
}

const EntityRecord& DeclarationBuilder::entity(EntityId entity_id) const {
	if (!entity_id || entity_id.value > entities_.size()) {
		throw InternalError("DeclarationBuilder: invalid EntityId");
	}
	return entities_[entity_id.value - 1];
}

PreparedFunctionPublication DeclarationBuilder::prepareFunctionPublication(
	const FunctionDeclRequest& request,
	const SymbolTable& symbol_table) const {
	if (!isValidRequest(request)) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			EntityId{},
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	const std::optional<PublicationTarget> target =
		resolvePublicationTarget(symbol_table, request.lexical_scope_id);
	if (!target.has_value()) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			EntityId{},
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	const EntityLookupKey key{
		target->owner_id.value,
		request.name.handle,
		request.signature_id.value};

	const auto existing = entity_by_key_.find(key);
	if (existing == entity_by_key_.end()) {
		return PreparedFunctionPublication(
			PublishStatus::Created,
			EntityId{},
			request.lexical_scope_id,
			target->owner_id,
			request.name,
			request.signature_id,
			request.return_type_id,
			requestFlags(request));
	}

	const EntityRecord& live_entity = entities_[existing->second.value - 1];
	const EntityId entity_id = live_entity.id;

	if (live_entity.return_type_id != request.return_type_id) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			entity_id,
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	const bool prior_constexpr = hasFlag(live_entity.flags, DeclarationFlags::IsConstexpr);
	if (prior_constexpr != request.is_constexpr) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			entity_id,
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	const bool prior_definition = hasFlag(live_entity.flags, DeclarationFlags::IsDefinition);
	if (request.is_definition && prior_definition) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			entity_id,
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	const bool prior_inline = hasFlag(live_entity.flags, DeclarationFlags::IsInline);
	if (request.is_inline && prior_definition && !prior_inline) {
		return PreparedFunctionPublication(
			PublishStatus::Rejected,
			entity_id,
			ScopeId{},
			OwnerId{},
			StringHandle{},
			TelemetryTypeId{},
			TelemetryTypeId{},
			0);
	}

	return PreparedFunctionPublication(
		PublishStatus::MergedRedeclaration,
		entity_id,
		request.lexical_scope_id,
		target->owner_id,
		request.name,
		request.signature_id,
		request.return_type_id,
		requestFlags(request));
}

PublishResult DeclarationBuilder::commitFunctionPublication(
	PreparedFunctionPublication& prepared,
	PublicationTransaction& transaction) {
	prepared.consume();
	if (prepared.isRejected()) {
		return prepared.rejection();
	}

	const EntityLookupKey key{
		prepared.owner_id_.value,
		prepared.name_.handle,
		prepared.signature_id_.value};

	if (prepared.status_ == PublishStatus::Created) {
		if (entity_by_key_.find(key) != entity_by_key_.end()) {
			throw InternalError("DeclarationBuilder: prepared Created publication key already exists");
		}

		EntityRecord entity_record{};
		entity_record.owner_id = prepared.owner_id_;
		entity_record.name = prepared.name_;
		entity_record.signature_id = prepared.signature_id_;
		entity_record.return_type_id = prepared.return_type_id_;
		entity_record.kind = static_cast<uint8_t>(DeclKind::Function);
		entity_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
		entity_record.flags = prepared.flags_;
		entity_record.reserved = 0;

		const EntityId entity_id = allocateEntity(entity_record);

		DeclarationRecord decl_record{};
		decl_record.entity_id = entity_id;
		decl_record.previous_decl_id = DeclId{};
		decl_record.lexical_scope_id = prepared.lexical_scope_id_;
		decl_record.name = prepared.name_;
		decl_record.signature_id = prepared.signature_id_;
		decl_record.return_type_id = prepared.return_type_id_;
		decl_record.kind = static_cast<uint8_t>(DeclKind::Function);
		decl_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
		decl_record.flags = prepared.flags_;
		decl_record.reserved = 0;

		DeclId decl_id{};
		try {
			decl_id = allocateDeclaration(decl_record);
			EntityRecord& live_entity = entities_[entity_id.value - 1];
			live_entity.first_decl_id = decl_id;
			live_entity.latest_decl_id = decl_id;
			const auto insert_result = entity_by_key_.emplace(key, entity_id);
			if (!insert_result.second) {
				throw InternalError("DeclarationBuilder: entity lookup map rejected insertion");
			}
			transaction.noteEntityLookupInsert(key);
		} catch (...) {
			entity_by_key_.erase(key);
			if (decl_id) {
				declarations_.pop_back();
			}
			entities_.pop_back();
			throw;
		}

		return PublishResult{PublishStatus::Created, decl_id, entity_id};
	}

	if (!prepared.entity_id_ || prepared.entity_id_.value > entities_.size()) {
		throw InternalError("DeclarationBuilder: prepared merge publication has invalid EntityId");
	}
	const auto existing = entity_by_key_.find(key);
	if (existing == entity_by_key_.end() || existing->second != prepared.entity_id_) {
		throw InternalError("DeclarationBuilder: prepared merge publication key does not match live entity");
	}

	EntityRecord& live_entity = entities_[prepared.entity_id_.value - 1];
	const EntityId entity_id = live_entity.id;
	transaction.noteEntityMutation(entity_id, live_entity);

	DeclarationRecord decl_record{};
	decl_record.entity_id = entity_id;
	decl_record.previous_decl_id = live_entity.latest_decl_id;
	decl_record.lexical_scope_id = prepared.lexical_scope_id_;
	decl_record.name = prepared.name_;
	decl_record.signature_id = prepared.signature_id_;
	decl_record.return_type_id = prepared.return_type_id_;
	decl_record.kind = static_cast<uint8_t>(DeclKind::Function);
	decl_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
	decl_record.flags = prepared.flags_;
	decl_record.reserved = 0;

	const DeclId decl_id = allocateDeclaration(decl_record);
	live_entity.latest_decl_id = decl_id;
	live_entity.flags |= prepared.flags_ & (DeclarationFlags::IsDefinition | DeclarationFlags::IsInline | DeclarationFlags::IsStaticFunction);

	return PublishResult{PublishStatus::MergedRedeclaration, decl_id, entity_id};
}

PublishResult DeclarationBuilder::publishFunction(
	const FunctionDeclRequest& request,
	const SymbolTable& symbol_table) {
	PreparedFunctionPublication prepared = prepareFunctionPublication(request, symbol_table);
	if (prepared.isRejected()) {
		return prepared.rejection();
	}
	PublicationTransaction transaction(*this);
	const PublishResult result = commitFunctionPublication(prepared, transaction);
	transaction.commit();
	return result;
}

// Nominal entities use signature_id == 0 in the lookup key so they cannot collide
// with free-function overloads, which always receive a non-zero telemetry
// signature id from internParameterListSignature.
PreparedClassPublication DeclarationBuilder::prepareClassPublication(
	const ClassDeclRequest& request,
	const SymbolTable& symbol_table) const {
	if (!isValidRequest(request)) {
		return PreparedClassPublication(
			PublishStatus::Rejected, EntityId{}, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
	}

	OwnerId owner_id{};
	if (request.owner_id) {
		if (isLocalScopeOwnedOwnerId(request.owner_id)) {
			const ScopeMetadataView metadata =
				readScopeMetadata(symbol_table, request.lexical_scope_id);
			if (localScopeFromOwnerId(request.owner_id) != request.lexical_scope_id ||
				(metadata.scope_type != ScopeType::Function &&
					metadata.scope_type != ScopeType::Block)) {
				return PreparedClassPublication(
					PublishStatus::Rejected, EntityId{}, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
			}
		} else if (!isClassOrTemplateOwnedOwnerId(request.owner_id)) {
			return PreparedClassPublication(
				PublishStatus::Rejected, EntityId{}, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
		}
		owner_id = request.owner_id;
	} else {
		const std::optional<PublicationTarget> target =
			resolvePublicationTarget(symbol_table, request.lexical_scope_id);
		if (!target.has_value()) {
			return PreparedClassPublication(
				PublishStatus::Rejected, EntityId{}, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
		}
		owner_id = target->owner_id;
	}

	const EntityLookupKey key{owner_id.value, request.name.handle, 0};
	const auto existing = entity_by_key_.find(key);
	if (existing == entity_by_key_.end()) {
		return PreparedClassPublication(
			PublishStatus::Created,
			EntityId{},
			request.lexical_scope_id,
			owner_id,
			request.name,
			request.kind,
			requestFlags(request));
	}

	const EntityRecord& live_entity = entities_[existing->second.value - 1];
	const EntityId entity_id = live_entity.id;
	if (live_entity.kind != static_cast<uint8_t>(request.kind)) {
		return PreparedClassPublication(
			PublishStatus::Rejected, entity_id, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
	}

	const bool prior_definition = hasFlag(live_entity.flags, DeclarationFlags::IsDefinition);
	if (request.is_definition && prior_definition) {
		return PreparedClassPublication(
			PublishStatus::Rejected, entity_id, ScopeId{}, OwnerId{}, StringHandle{}, DeclKind::Class, 0);
	}

	return PreparedClassPublication(
		PublishStatus::MergedRedeclaration,
		entity_id,
		request.lexical_scope_id,
		owner_id,
		request.name,
		request.kind,
		requestFlags(request));
}

PublishResult DeclarationBuilder::commitClassPublication(
	PreparedClassPublication& prepared,
	PublicationTransaction& transaction) {
	prepared.consume();
	if (prepared.isRejected()) {
		return prepared.rejection();
	}

	const EntityLookupKey key{prepared.owner_id_.value, prepared.name_.handle, 0};
	if (prepared.status_ == PublishStatus::Created) {
		if (entity_by_key_.find(key) != entity_by_key_.end()) {
			throw InternalError("DeclarationBuilder: prepared Created class key already exists");
		}

		EntityRecord entity_record{};
		entity_record.owner_id = prepared.owner_id_;
		entity_record.name = prepared.name_;
		entity_record.signature_id = TelemetryTypeId{};
		entity_record.return_type_id = TelemetryTypeId{};
		entity_record.kind = static_cast<uint8_t>(prepared.kind_);
		entity_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
		entity_record.flags = prepared.flags_;
		entity_record.reserved = 0;

		const EntityId entity_id = allocateEntity(entity_record);

		DeclarationRecord decl_record{};
		decl_record.entity_id = entity_id;
		decl_record.previous_decl_id = DeclId{};
		decl_record.lexical_scope_id = prepared.lexical_scope_id_;
		decl_record.name = prepared.name_;
		decl_record.signature_id = TelemetryTypeId{};
		decl_record.return_type_id = TelemetryTypeId{};
		decl_record.kind = static_cast<uint8_t>(prepared.kind_);
		decl_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
		decl_record.flags = prepared.flags_;
		decl_record.reserved = 0;

		DeclId decl_id{};
		try {
			decl_id = allocateDeclaration(decl_record);
			EntityRecord& live_entity = entities_[entity_id.value - 1];
			live_entity.first_decl_id = decl_id;
			live_entity.latest_decl_id = decl_id;
			const auto insert_result = entity_by_key_.emplace(key, entity_id);
			if (!insert_result.second) {
				throw InternalError("DeclarationBuilder: class entity lookup map rejected insertion");
			}
			transaction.noteEntityLookupInsert(key);
		} catch (...) {
			entity_by_key_.erase(key);
			if (decl_id) {
				declarations_.pop_back();
			}
			entities_.pop_back();
			throw;
		}

		return PublishResult{PublishStatus::Created, decl_id, entity_id};
	}

	if (!prepared.entity_id_ || prepared.entity_id_.value > entities_.size()) {
		throw InternalError("DeclarationBuilder: prepared merge class publication has invalid EntityId");
	}
	const auto existing = entity_by_key_.find(key);
	if (existing == entity_by_key_.end() || existing->second != prepared.entity_id_) {
		throw InternalError("DeclarationBuilder: prepared merge class publication key does not match");
	}

	EntityRecord& live_entity = entities_[prepared.entity_id_.value - 1];
	const EntityId entity_id = live_entity.id;
	transaction.noteEntityMutation(entity_id, live_entity);

	DeclarationRecord decl_record{};
	decl_record.entity_id = entity_id;
	decl_record.previous_decl_id = live_entity.latest_decl_id;
	decl_record.lexical_scope_id = prepared.lexical_scope_id_;
	decl_record.name = prepared.name_;
	decl_record.signature_id = TelemetryTypeId{};
	decl_record.return_type_id = TelemetryTypeId{};
	decl_record.kind = static_cast<uint8_t>(prepared.kind_);
	decl_record.language_linkage = static_cast<uint8_t>(LanguageLinkage::CPlusPlus);
	decl_record.flags = prepared.flags_;
	decl_record.reserved = 0;

	const DeclId decl_id = allocateDeclaration(decl_record);
	live_entity.latest_decl_id = decl_id;
	live_entity.flags |= prepared.flags_ & (DeclarationFlags::IsDefinition | DeclarationFlags::IsOrdinaryNamespaceObject | DeclarationFlags::IsVolatileObject);

	return PublishResult{PublishStatus::MergedRedeclaration, decl_id, entity_id};
}

PublishResult DeclarationBuilder::publishClass(
	const ClassDeclRequest& request,
	const SymbolTable& symbol_table) {
	PreparedClassPublication prepared = prepareClassPublication(request, symbol_table);
	if (prepared.isRejected()) {
		return prepared.rejection();
	}
	PublicationTransaction transaction(*this);
	const PublishResult result = commitClassPublication(prepared, transaction);
	transaction.commit();
	return result;
}

PublishResult DeclarationBuilder::publishVariable(
	const ClassDeclRequest& request,
	const SymbolTable& symbol_table) {
	return publishClass(request, symbol_table);
}

EntityId publishVariableDeclarationIdentity(DeclarationBuilder& builder, const SymbolTable& symbol_table, const DeclarationNode& declaration,
	ScopeId lexical_scope_id, OwnerId owner_id, NamespaceObjectForm object_form) {
	if (!lexical_scope_id || !declaration.identifier_token().handle().isValid()) {
		return EntityId{};
	}
	// A block-scope declaration has no publishable owner, and a class-owned member
	// reaches publication through its class, not through the lexical scope. Both are
	// representation limits rather than inconsistencies, so they report no identity.
	if (!owner_id) {
		const ScopeMetadataView metadata = readScopeMetadata(symbol_table, lexical_scope_id);
		if (metadata.scope_type != ScopeType::Global && metadata.scope_type != ScopeType::Namespace) {
			return EntityId{};
		}
	}
	ClassDeclRequest request{};
	request.lexical_scope_id = lexical_scope_id;
	request.name = declaration.identifier_token().handle();
	request.is_definition = false;
	request.kind = DeclKind::Variable;
	request.object_form = object_form;
	request.owner_id = owner_id;
	const PublishResult published = builder.publishVariable(request, symbol_table);
	if (published.status == PublishStatus::Rejected) {
		// A class-owned publication depends on the class already being published; a
		// namespace-scope rejection is an inconsistency.
		if (owner_id) {
			return EntityId{};
		}
		throw InternalError("namespace-scope variable declaration was rejected during publication");
	}
	return published.entity_id;
}

TelemetryTypeId DeclarationBuilder::internDeclaratorType(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode bound = type_spec;
	tryBindPublishedTypeEntity(bound);
	return internDeclaratorTypeImport(bound, importCanonicalType(canonical_types_, bound));
}

TelemetryTypeId DeclarationBuilder::internFunctionParameterType(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode bound = type_spec;
	tryBindPublishedTypeEntity(bound);
	return internDeclaratorTypeImport(
		bound,
		importCanonicalFunctionParameterType(canonical_types_, bound));
}

TelemetryTypeId DeclarationBuilder::internDeclaratorTypeImport(
	const TypeSpecifierNode& type_spec,
	CanonicalTypeImport imported) {
	if (imported.status == CanonicalTypeImportStatus::Invalid) {
		// The publication bridge is telemetry-only; invalid syntax cannot make
		// it diagnose or remove the authoritative SymbolTable insertion.
		return {};
	}
	if (imported.status == CanonicalTypeImportStatus::Supported) {
		++canonical_declarator_requests_;
		// This bridge compares parameter-signature keys, not exact cv types.
		const TypeId key = canonical_types_.withoutTopLevelQualifiers(imported.type);
		const auto existing = canonical_declarator_ids_.find(key.value);
		if (existing != canonical_declarator_ids_.end()) {
			return existing->second;
		}
		const TelemetryTypeId id{static_cast<uint32_t>(telemetryDeclaratorInternCount() + 1)};
		canonical_declarator_order_.push_back(key.value);
		try {
			canonical_declarator_ids_.emplace(key.value, id);
		} catch (...) {
			canonical_declarator_order_.pop_back();
			throw;
		}
		return id;
	}
	// Explicit boundary-3A compatibility route; never compare a supported
	// declarator using the flat representation. Fixed-corpus counter only falls
	// as additional families migrate. No spelling-based recovery is added here.
	++unmigrated_declarator_requests_;
	for (std::size_t index = 0; index < unmigrated_declarator_types_.size(); ++index) {
		if (unmigrated_declarator_types_[index].matches_signature(type_spec)) {
			return unmigrated_declarator_ids_[index];
		}
	}
	const TelemetryTypeId id{static_cast<uint32_t>(telemetryDeclaratorInternCount() + 1)};
	unmigrated_declarator_types_.push_back(type_spec);
	try {
		unmigrated_declarator_ids_.push_back(id);
	} catch (...) {
		unmigrated_declarator_types_.pop_back();
		throw;
	}
	return id;
}

TelemetryTypeId DeclarationBuilder::internParameterListSignature(
	std::span<const ASTNode> parameter_nodes,
	bool is_variadic,
	PublicationTransaction* transaction) {
	ParameterListKey key;
	key.is_variadic = is_variadic;
	key.param_type_ids.reserve(parameter_nodes.size());
	for (const ASTNode& parameter_node : parameter_nodes) {
		const TypeSpecifierNode& param_type = parameter_node.as<DeclarationNode>().type_specifier_node();
		key.param_type_ids.push_back(internFunctionParameterType(param_type).value);
	}

	const auto existing = parameter_list_ids_.find(key);
	if (existing != parameter_list_ids_.end()) {
		return existing->second;
	}

	const TelemetryTypeId signature_id{static_cast<uint32_t>(parameter_list_ids_.size() + 1)};
	if (transaction != nullptr) {
		transaction->noteParameterListInsert(key);
	}
	parameter_list_ids_.emplace(std::move(key), signature_id);
	return signature_id;
}

FunctionDeclRequest buildFreeFunctionDeclRequest(
	DeclarationBuilder& builder,
	PublicationTransaction& transaction,
	const FunctionDeclarationNode& func_decl,
	ScopeId lexical_scope_id,
	bool is_definition) {
	FunctionDeclRequest request{};
	request.lexical_scope_id = lexical_scope_id;
	request.name = func_decl.decl_node().identifier_token().handle();
	request.signature_id = builder.internParameterListSignature(
		func_decl.parameter_nodes(),
		func_decl.is_variadic(),
		&transaction);
	request.return_type_id =
		builder.internDeclaratorType(func_decl.decl_node().type_specifier_node());
	request.language_linkage = LanguageLinkage::CPlusPlus;
	request.is_definition = is_definition;
	request.is_inline = func_decl.is_inline();
	request.is_constexpr = func_decl.is_constexpr();
	request.is_static = func_decl.is_static();
	return request;
}

bool shouldPublishParserFreeFunction(const FunctionDeclarationNode& func_decl, ScopeType scope_type) {
	if (func_decl.is_member_function()) {
		return false;
	}
	if (func_decl.is_template_pattern()) {
		return false;
	}
	if (func_decl.linkage() == Linkage::C) {
		return false;
	}
	if (scope_type != ScopeType::Global && scope_type != ScopeType::Namespace) {
		return false;
	}
	return true;
}

bool shouldPublishParserClass(
	const StructDeclarationNode& struct_decl,
	ScopeType scope_type,
	bool parsing_template_class) {
	if (parsing_template_class) {
		return false;
	}
	if (struct_decl.is_local_class()) {
		return false;
	}
	if (struct_decl.enclosing_class() != nullptr) {
		return false;
	}
	if (scope_type != ScopeType::Global && scope_type != ScopeType::Namespace) {
		return false;
	}
	return true;
}

bool shouldPublishParserEnum(
	const EnumDeclarationNode& enum_decl,
	ScopeType scope_type,
	bool parsing_template_class,
	bool is_function_local,
	bool can_publish_local_identity,
	bool is_nested,
	bool is_anonymous) {
	if (parsing_template_class || is_nested || is_anonymous) {
		return false;
	}
	if (enum_decl.name().empty()) {
		return false;
	}
	if (is_function_local) {
		return can_publish_local_identity &&
			(scope_type == ScopeType::Function || scope_type == ScopeType::Block);
	}
	return scope_type == ScopeType::Global || scope_type == ScopeType::Namespace;
}

PublicationTransaction::PublicationTransaction(DeclarationBuilder& builder)
	: builder_(builder)
	, canonical_transaction_(builder.canonical_types_)
	, parent_(builder.active_transaction_)
	, checkpoint_{
		builder.declarations_.size(), builder.entities_.size(),
		builder.unmigrated_declarator_types_.size(), builder.canonical_declarator_order_.size()} {
	builder.active_transaction_ = this;
}

PublicationTransaction::~PublicationTransaction() noexcept {
	if (!committed_ && !rolled_back_) {
		rollback();
	}
}

void PublicationTransaction::commit() {
	if (committed_ || rolled_back_) {
		return;
	}
	prepareCommit();
	static_assert(std::is_nothrow_move_constructible_v<EntityUndo>);
	static_assert(std::is_nothrow_move_constructible_v<DeclarationBuilder::EntityLookupKey>);
	static_assert(std::is_nothrow_move_constructible_v<DeclarationBuilder::ParameterListKey>);
	canonical_transaction_.commit();
	if (parent_ != nullptr) {
		parent_->entity_undos_.insert(parent_->entity_undos_.end(), std::make_move_iterator(entity_undos_.begin()),
			std::make_move_iterator(entity_undos_.end()));
		parent_->inserted_entity_lookups_.insert(parent_->inserted_entity_lookups_.end(),
			std::make_move_iterator(inserted_entity_lookups_.begin()), std::make_move_iterator(inserted_entity_lookups_.end()));
		parent_->inserted_parameter_lists_.insert(parent_->inserted_parameter_lists_.end(),
			std::make_move_iterator(inserted_parameter_lists_.begin()), std::make_move_iterator(inserted_parameter_lists_.end()));
	}
	committed_ = true;
	builder_.active_transaction_ = parent_;
}

void PublicationTransaction::validateCompletion() const {
	if (committed_ || rolled_back_) {
		return;
	}
	if (builder_.active_transaction_ != this) {
		throw InternalError("PublicationTransaction: finish transactions in nesting order");
	}
	canonical_transaction_.validateCompletion();
}

void PublicationTransaction::prepareCommit() {
	validateCompletion();
	if (committed_ || rolled_back_ || parent_ == nullptr) {
		return;
	}
	parent_->entity_undos_.reserve(parent_->entity_undos_.size() + entity_undos_.size());
	parent_->inserted_entity_lookups_.reserve(parent_->inserted_entity_lookups_.size() + inserted_entity_lookups_.size());
	parent_->inserted_parameter_lists_.reserve(parent_->inserted_parameter_lists_.size() + inserted_parameter_lists_.size());
}

void PublicationTransaction::rollback() noexcept {
	if (rolled_back_ || committed_) {
		return;
	}
	validateCompletion();

	while (builder_.declarations_.size() > checkpoint_.declaration_count) {
		builder_.declarations_.pop_back();
	}

	for (auto undo = entity_undos_.rbegin(); undo != entity_undos_.rend(); ++undo) {
		EntityRecord& live_entity = builder_.entities_[undo->id.value - 1];
		live_entity = undo->previous;
	}

	while (builder_.entities_.size() > checkpoint_.entity_count) {
		builder_.entities_.pop_back();
	}

	for (const DeclarationBuilder::EntityLookupKey& key : inserted_entity_lookups_) {
		builder_.entity_by_key_.erase(key);
	}

	while (builder_.unmigrated_declarator_types_.size() > checkpoint_.declarator_type_count) {
		builder_.unmigrated_declarator_types_.pop_back();
		builder_.unmigrated_declarator_ids_.pop_back();
	}

	for (const DeclarationBuilder::ParameterListKey& key : inserted_parameter_lists_) {
		builder_.parameter_list_ids_.erase(key);
	}

	while (builder_.canonical_declarator_order_.size() > checkpoint_.canonical_declarator_count) {
		builder_.canonical_declarator_ids_.erase(builder_.canonical_declarator_order_.back());
		builder_.canonical_declarator_order_.pop_back();
	}
	builder_.noteSemanticArenaPeaks();
	canonical_transaction_.rollback();
	builder_.active_transaction_ = parent_;
	rolled_back_ = true;
}

void PublicationTransaction::noteEntityMutation(EntityId entity_id, const EntityRecord& previous) {
	entity_undos_.push_back(EntityUndo{entity_id, previous});
}

void PublicationTransaction::noteEntityLookupInsert(const DeclarationBuilder::EntityLookupKey& key) {
	inserted_entity_lookups_.push_back(key);
}

void PublicationTransaction::noteParameterListInsert(const DeclarationBuilder::ParameterListKey& key) {
	inserted_parameter_lists_.push_back(key);
}

PublishResult commitParserFreeFunctionPublication(DeclarationBuilder& builder, FunctionDeclarationNode& func_decl, ScopeId lexical_scope_id,
	bool is_definition, const SymbolTable& symbol_table) {
	PublicationTransaction transaction(builder);
	const FunctionDeclRequest request = buildFreeFunctionDeclRequest(
		builder,
		transaction,
		func_decl,
		lexical_scope_id,
		is_definition);
	PreparedFunctionPublication prepared =
		builder.prepareFunctionPublication(request, symbol_table);
	if (prepared.isRejected()) {
		transaction.rollback();
		return prepared.rejection();
	}

	const PublishResult result = builder.commitFunctionPublication(prepared, transaction);
	transaction.commit();
	func_decl.set_entity_id(result.entity_id);
	return result;
}

PublishResult commitParserClassPublication(
	DeclarationBuilder& builder,
	StructDeclarationNode& struct_decl,
	ScopeId lexical_scope_id,
	OwnerId owner_id,
	bool is_definition,
	const SymbolTable& symbol_table) {
	ClassDeclRequest request{};
	request.lexical_scope_id = lexical_scope_id;
	request.owner_id = owner_id;
	request.name = struct_decl.name();
	request.is_definition = is_definition;
	request.kind = DeclKind::Class;

	PublicationTransaction transaction(builder);
	PreparedClassPublication prepared = builder.prepareClassPublication(request, symbol_table);
	if (prepared.isRejected()) {
		transaction.rollback();
		return prepared.rejection();
	}

	const PublishResult result = builder.commitClassPublication(prepared, transaction);
	transaction.commit();
	if (result.status == PublishStatus::Created || result.status == PublishStatus::MergedRedeclaration) {
		struct_decl.set_entity_id(result.entity_id);
	}
	return result;
}

PublishResult commitParserNestedClassPublication(
	DeclarationBuilder& builder,
	StructDeclarationNode& struct_decl,
	OwnerId enclosing_owner_id,
	bool is_definition,
	const SymbolTable& symbol_table) {
	if (!isClassOrTemplateOwnedOwnerId(enclosing_owner_id)) {
		return PublishResult{PublishStatus::Rejected, DeclId{}, EntityId{}};
	}
	if (!struct_decl.has_lexical_scope_id() || !struct_decl.name().isValid()) {
		return PublishResult{PublishStatus::Rejected, DeclId{}, EntityId{}};
	}
	if (struct_decl.is_local_class()) {
		return PublishResult{PublishStatus::Rejected, DeclId{}, EntityId{}};
	}

	ClassDeclRequest request{};
	request.lexical_scope_id = struct_decl.lexical_scope_id();
	request.name = struct_decl.name();
	request.is_definition = is_definition;
	request.kind = DeclKind::Class;
	request.owner_id = enclosing_owner_id;

	PublicationTransaction transaction(builder);
	PreparedClassPublication prepared = builder.prepareClassPublication(request, symbol_table);
	if (prepared.isRejected()) {
		transaction.rollback();
		return prepared.rejection();
	}

	const PublishResult result = builder.commitClassPublication(prepared, transaction);
	transaction.commit();
	if (result.status == PublishStatus::Created || result.status == PublishStatus::MergedRedeclaration) {
		struct_decl.set_entity_id(result.entity_id);
	}
	return result;
}

PublishResult commitParserEnumPublication(
	DeclarationBuilder& builder,
	EnumDeclarationNode& enum_decl,
	ScopeId lexical_scope_id,
	OwnerId owner_id,
	bool is_definition,
	const SymbolTable& symbol_table) {
	ClassDeclRequest request{};
	request.lexical_scope_id = lexical_scope_id;
	request.owner_id = owner_id;
	request.name = StringTable::getOrInternStringHandle(enum_decl.name());
	request.is_definition = is_definition;
	request.kind = DeclKind::Enum;

	PublicationTransaction transaction(builder);
	PreparedClassPublication prepared = builder.prepareClassPublication(request, symbol_table);
	if (prepared.isRejected()) {
		transaction.rollback();
		return prepared.rejection();
	}

	const PublishResult result = builder.commitClassPublication(prepared, transaction);
	transaction.commit();
	if (result.status == PublishStatus::Created || result.status == PublishStatus::MergedRedeclaration) {
		enum_decl.set_entity_id(result.entity_id);
	}
	return result;
}
