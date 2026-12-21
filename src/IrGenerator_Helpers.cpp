#include <limits>

#include "Parser.h"
#include "IrGenerator.h"
#include "MigrationStats.h"
#include "SemanticAnalysis.h"
#include "StructHierarchyWalk.h"
#include "TypeTraitEvaluator.h"

void AstToIr::normalizePendingSemanticRoots() {
	sema_.parserSemanticServices().normalizePendingSemanticRoots();
}

namespace {
struct StaticStorageZeroFrame {
	TypeId canonical_type_id{};
	TypeIndex element_type_index{};
	size_t offset = 0;
	size_t size_bytes = 0;
	// Non-zero when this frame walks an array one element at a time.
	size_t array_extent = 0;
	size_t array_index = 0;
	size_t array_stride = 0;
	TypeId array_child{};
	// Non-null when this frame walks a record.
	const StructTypeInfo* struct_info = nullptr;
	size_t base_index = 0;
	size_t member_index = 0;
	size_t member_limit = 0;
	std::vector<size_t> seen_union_groups;
};

size_t firstUnionZeroInitializedMember(const StructTypeInfo& struct_info) {
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		if (!struct_info.members[index].isUnnamedOrZeroWidthBitfield()) {
			return index;
		}
	}
	return struct_info.members.size();
}

size_t unionZeroInitializedMemberLimit(const StructTypeInfo& struct_info) {
	const size_t first_member = firstUnionZeroInitializedMember(struct_info);
	return first_member < struct_info.members.size() ? first_member + 1 : struct_info.members.size();
}
} // namespace

bool AstToIr::fillStaticStorageZeroRepresentation(std::vector<char>& data, const TypeSpecifierNode& type_node, size_t byte_count) {
	return fillStaticStorageZeroRepresentation(data, type_node.type_index(), sema_.canonicalStructuralTypeId(type_node), byte_count);
}

bool AstToIr::fillStaticStorageZeroRepresentation(std::vector<char>& data, TypeIndex type_index, TypeId canonical_type_id, size_t byte_count) {
	std::vector<std::pair<size_t, size_t>> sentinel_sites;
	const bool wrote_member_pointer = collectStaticStorageZeroRepresentationSites(type_index, canonical_type_id, byte_count, &sentinel_sites);
	data.assign(byte_count, 0);
	for (const auto& [offset, size] : sentinel_sites) {
		const size_t byte_limit = std::min(size, sizeof(kNullMemberObjectPointerRepresentation));
		for (size_t byte_index = 0; byte_index < byte_limit && offset + byte_index < data.size(); ++byte_index) {
			data[offset + byte_index] = static_cast<char>((kNullMemberObjectPointerRepresentation >> (byte_index * 8)) & 0xFF);
		}
	}
	return wrote_member_pointer;
}

bool AstToIr::staticStorageTypeHasMemberPointerLeaf(TypeIndex type_index, TypeId canonical_type_id, size_t byte_count) {
	return collectStaticStorageZeroRepresentationSites(type_index, canonical_type_id, byte_count, nullptr);
}

// A static-storage object is zero-initialized byte-wise except that a
// data-member pointer's zero value is the ABI null sentinel. Walking the record
// and array layout here keeps every zero-fill site (namespace scope, static data
// members, constexpr objects, and default-initialized objects) consistent
// without inspecting already-written bytes, which cannot distinguish a null
// member pointer from a valid offset-zero one.
bool AstToIr::collectStaticStorageZeroRepresentationSites(TypeIndex type_index, TypeId canonical_type_id, size_t byte_count,
	std::vector<std::pair<size_t, size_t>>* sentinel_sites) {
	if (byte_count == 0) {
		return false;
	}
	const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	bool wrote_member_pointer = false;
	auto record_null_member_pointer = [&](size_t offset, size_t size) {
		wrote_member_pointer = true;
		if (sentinel_sites != nullptr) {
			sentinel_sites->emplace_back(offset, size);
		}
	};
	auto member_is_member_object_pointer = [&](const StructMember& member) {
		if (member.memberType() == TypeCategory::MemberObjectPointer) {
			return true;
		}
		return member.canonical_type_id && isCanonicalMemberObjectPointerType(canonical_types, member.canonical_type_id);
	};
	// Arrays of scalars cannot contain a data-member-pointer leaf. Deciding
	// that once avoids pushing a native frame per element for large arrays.
	auto canonicalElementMayHoldMemberPointer = [&](TypeId type_id) {
		while (type_id) {
			const CanonicalTypeNode node = canonical_types.node(canonical_types.withoutTopLevelQualifiers(type_id));
			if (node.kind == CanonicalTypeKind::MemberObjectPointer) {
				return true;
			}
			if (node.kind == CanonicalTypeKind::Array) {
				type_id = node.child;
				continue;
			}
			return node.kind == CanonicalTypeKind::Record || node.kind == CanonicalTypeKind::TemplateSpecialization;
		}
		return false;
	};
	auto legacyElementMayHoldMemberPointer = [](TypeIndex element_index, TypeCategory element_category) {
		if (element_index.is_valid()) {
			return element_index.category() == TypeCategory::Struct || element_index.category() == TypeCategory::MemberObjectPointer ||
				element_category == TypeCategory::Struct || element_category == TypeCategory::MemberObjectPointer;
		}
		return element_category == TypeCategory::Struct || element_category == TypeCategory::MemberObjectPointer;
	};

	std::vector<StaticStorageZeroFrame> frames;
	StaticStorageZeroFrame root_frame;
	root_frame.canonical_type_id = canonical_type_id;
	root_frame.element_type_index = type_index;
	root_frame.size_bytes = byte_count;
	frames.push_back(std::move(root_frame));
	// A recursive value containment is impossible, so seeing the same record
	// again in the ancestor chain means the published or legacy member metadata
	// points back into the subobject being walked. Skip that frame instead of
	// expanding it forever.
	auto structFrameRepeatsAncestor = [&](const StructTypeInfo* info) {
		for (size_t frame_index = 0; frame_index + 1 < frames.size(); ++frame_index) {
			if (frames[frame_index].struct_info == info) {
				return true;
			}
		}
		return false;
	};
	while (!frames.empty()) {
		if (frames.size() > 4096) {
			throw InternalError("static-storage zero representation exceeded its nesting depth");
		}
		StaticStorageZeroFrame& frame = frames.back();
		if (frame.offset > byte_count || frame.size_bytes > byte_count - frame.offset) {
			frames.pop_back();
			continue;
		}
		if (frame.array_extent != 0) {
			if (frame.array_index >= frame.array_extent) {
				frames.pop_back();
				continue;
			}
			const size_t element_index = frame.array_index++;
			StaticStorageZeroFrame element;
			element.canonical_type_id = frame.array_child;
			element.element_type_index = frame.element_type_index;
			element.offset = frame.offset + element_index * frame.array_stride;
			element.size_bytes = frame.array_stride;
			frames.push_back(std::move(element));
			continue;
		}

		if (frame.struct_info != nullptr) {
			const StructTypeInfo& struct_info = *frame.struct_info;
			if (structFrameRepeatsAncestor(&struct_info)) {
				frames.pop_back();
				continue;
			}
			if (frame.base_index < struct_info.base_classes.size()) {
				const BaseClassSpecifier& base = struct_info.base_classes[frame.base_index++];
				const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
				const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
				if (base_struct_info == nullptr) {
					continue;
				}
				StaticStorageZeroFrame base_frame;
				base_frame.element_type_index = base.type_index;
				base_frame.offset = frame.offset + base.offset;
				base_frame.size_bytes = toSizeT(base_struct_info->sizeInBytes());
				frames.push_back(std::move(base_frame));
				continue;
			}
			if (frame.member_index >= frame.member_limit) {
				frames.pop_back();
				continue;
			}
			const StructMember& member = struct_info.members[frame.member_index++];
			if (member.isUnnamedOrZeroWidthBitfield()) {
				continue;
			}
			if (member.anonymous_union_group_index.has_value()) {
				const size_t group = *member.anonymous_union_group_index;
				bool already_selected = false;
				for (const size_t seen_group : frame.seen_union_groups) {
					if (seen_group == group) {
						already_selected = true;
						break;
					}
				}
				if (already_selected) {
					continue;
				}
				frame.seen_union_groups.push_back(group);
			}
			const size_t member_offset = frame.offset + member.offset;
			if (member.is_array) {
				size_t extent = 0;
				TypeId child_type;
				if (member.canonical_type_id) {
					const CanonicalTypeNode member_node = canonical_types.node(canonical_types.withoutTopLevelQualifiers(member.canonical_type_id));
					if (member_node.kind == CanonicalTypeKind::Array) {
						extent = static_cast<size_t>(member_node.array_extent);
						child_type = member_node.child;
					}
				}
				const bool element_may_hold_member_pointer = child_type
					? canonicalElementMayHoldMemberPointer(child_type)
					: legacyElementMayHoldMemberPointer(member.type_index, member.memberType());
				if (!element_may_hold_member_pointer) {
					continue;
				}
				if (extent == 0) {
					if (const TypeInfo* element_type_info = tryGetTypeInfo(member.type_index); element_type_info && element_type_info->hasStoredSize()) {
						const size_t element_size = toSizeT(element_type_info->sizeInBytes());
						if (element_size > 0 && member.size % element_size == 0) {
							extent = member.size / element_size;
						}
					}
				}
				if (extent == 0 && member.memberType() == TypeCategory::MemberObjectPointer) {
					const size_t pointer_size = sizeof(kNullMemberObjectPointerRepresentation);
					if (pointer_size != 0 && member.size % pointer_size == 0) {
						extent = member.size / pointer_size;
					}
				}
				if (extent == 0 || member.size % extent != 0) {
					continue;
				}
				StaticStorageZeroFrame array_frame;
				array_frame.element_type_index = member.type_index;
				array_frame.offset = member_offset;
				array_frame.size_bytes = member.size;
				array_frame.array_extent = extent;
				array_frame.array_stride = member.size / extent;
				array_frame.array_child = child_type;
				frames.push_back(std::move(array_frame));
				continue;
			}
			if (member_is_member_object_pointer(member)) {
				record_null_member_pointer(member_offset, member.size);
				continue;
			}
			const TypeInfo* member_type_info = resolveToConcreteStructTypeInfo(member.type_index);
			const StructTypeInfo* member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;
			if (member_struct_info != nullptr) {
				StaticStorageZeroFrame member_frame;
				member_frame.canonical_type_id = member.canonical_type_id;
				member_frame.element_type_index = member.type_index;
				member_frame.offset = member_offset;
				member_frame.size_bytes = member.size;
				member_frame.struct_info = member_struct_info;
				member_frame.member_limit = member_struct_info->is_union ? unionZeroInitializedMemberLimit(*member_struct_info)
																	   : member_struct_info->members.size();
				frames.push_back(std::move(member_frame));
			}
			continue;
		}

		if (frame.canonical_type_id) {
			const CanonicalTypeNode node = canonical_types.node(canonical_types.withoutTopLevelQualifiers(frame.canonical_type_id));
			if (node.kind == CanonicalTypeKind::MemberObjectPointer) {
				record_null_member_pointer(frame.offset, frame.size_bytes);
				frames.pop_back();
				continue;
			}
			if (node.kind == CanonicalTypeKind::Array) {
				const size_t extent = static_cast<size_t>(node.array_extent);
				const bool element_may_hold_member_pointer = node.child
					? canonicalElementMayHoldMemberPointer(node.child)
					: legacyElementMayHoldMemberPointer(frame.element_type_index, TypeCategory::Invalid);
				if (extent == 0 || frame.size_bytes == 0 || frame.size_bytes % extent != 0 ||
					!element_may_hold_member_pointer) {
					frames.pop_back();
					continue;
				}
				frame.array_extent = extent;
				frame.array_index = 0;
				frame.array_stride = frame.size_bytes / extent;
				frame.array_child = node.child;
				continue;
			}
		}
		if (frame.element_type_index.is_valid() && frame.element_type_index.category() == TypeCategory::MemberObjectPointer) {
			const size_t pointer_size = sizeof(kNullMemberObjectPointerRepresentation);
			if (frame.size_bytes > pointer_size && frame.size_bytes % pointer_size == 0) {
				for (size_t element_index = 0; element_index < frame.size_bytes / pointer_size; ++element_index) {
					record_null_member_pointer(frame.offset + element_index * pointer_size, pointer_size);
				}
			} else {
				record_null_member_pointer(frame.offset, frame.size_bytes);
			}
			frames.pop_back();
			continue;
		}
		const TypeInfo* type_info = nullptr;
		if (frame.canonical_type_id) {
			const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(frame.canonical_type_id);
			if (canonical_types.node(unqualified).kind == CanonicalTypeKind::Record) {
				type_info = tryFindTypeInfoByEntityId(canonical_types.recordEntity(unqualified));
			}
		}
		if (frame.element_type_index.is_valid() &&
			(type_info == nullptr || type_info->getStructInfo() == nullptr)) {
			// The canonical record can be a forward or pattern declaration while
			// the legacy index still names the complete struct layout.
			type_info = resolveToConcreteStructTypeInfo(frame.element_type_index);
		}
		const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
		if (struct_info == nullptr || structFrameRepeatsAncestor(struct_info)) {
			frames.pop_back();
			continue;
		}
		// A legacy array-of-record type index collapses to its element type
		// before it reaches this walk. Recover the element count from the frame
		// size so every element, not just the first, receives the sentinel.
		const size_t struct_bytes = toSizeT(struct_info->sizeInBytes());
		if (struct_bytes > 0 && frame.size_bytes > struct_bytes && frame.size_bytes % struct_bytes == 0) {
			frame.array_extent = frame.size_bytes / struct_bytes;
			frame.array_index = 0;
			frame.array_stride = struct_bytes;
			frame.array_child = TypeId{};
			continue;
		}
		frame.struct_info = struct_info;
		frame.base_index = 0;
		if (struct_info->is_union) {
			frame.member_index = firstUnionZeroInitializedMember(*struct_info);
			frame.member_limit = unionZeroInitializedMemberLimit(*struct_info);
		} else {
			frame.member_index = 0;
			frame.member_limit = struct_info->members.size();
		}
	}
	return wrote_member_pointer;
}

std::vector<AstToIr::VptrSite> AstToIr::collectPolymorphicVptrSites(const StructTypeInfo& struct_info,
	StringHandle complete_name, bool include_virtual_bases) const {
	std::vector<VptrSite> sites;
	const std::string_view complete_name_view = StringTable::getStringView(complete_name);
	auto addSite = [&](size_t offset, const TypeInfo& base_type_info) -> void {
		const StructTypeInfo* base_info = base_type_info.getStructInfo();
		if (offset == 0 || base_info == nullptr || !base_info->has_vtable) {
			return;
		}
		if (offset > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
			throw InternalError("Secondary vtable offset exceeds the relocation offset range");
		}
		if (std::ranges::any_of(sites, [&](const VptrSite& site) { return site.offset == offset; })) {
			return;
		}
		const StringHandle symbol = NameMangling::generateSecondaryVTableSymbol(struct_info, *base_info, offset, complete_name_view,
			StringTable::getStringView(base_type_info.name()));
		sites.push_back(VptrSite{static_cast<uint32_t>(offset), symbol});
	};
	if (struct_info.has_vtable) {
		sites.push_back(VptrSite{0, StringTable::getOrInternStringHandle(struct_info.vtable_symbol)});
	}
	// A secondary base of a base is still a subobject of the complete object.
	// Walk the non-virtual base chain with cumulative offsets so the complete
	// object publishes its own secondary vtable symbol for every such subobject.
	struct PendingVptrBase {
		const TypeInfo* type;
		size_t offset;
	};
	std::vector<PendingVptrBase> pending;
	std::vector<std::pair<const TypeInfo*, size_t>> visited;
	for (const BaseClassSpecifier& base : struct_info.base_classes) {
		if (base.is_virtual) {
			continue;
		}
		const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
		if (base_type_info != nullptr) {
			pending.push_back({base_type_info, base.offset});
		}
	}
	while (!pending.empty()) {
		const PendingVptrBase current = pending.back();
		pending.pop_back();
		if (std::ranges::any_of(visited, [&](const auto& entry) { return entry.first == current.type && entry.second == current.offset; })) {
			continue;
		}
		visited.push_back({current.type, current.offset});
		addSite(current.offset, *current.type);
		const StructTypeInfo* current_struct = current.type->getStructInfo();
		if (current_struct == nullptr) {
			continue;
		}
		for (const BaseClassSpecifier& base : current_struct->base_classes) {
			if (base.is_virtual) {
				continue;
			}
			const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
			if (base_type_info != nullptr) {
				pending.push_back({base_type_info, current.offset + base.offset});
			}
		}
	}
	if (include_virtual_bases) {
		for (const BaseClassSpecifier& base : struct_info.virtual_bases) {
			const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
			if (base_type_info != nullptr) {
				addSite(base.offset, *base_type_info);
			}
		}
	}
	return sites;
}

bool AstToIr::collectStaticVptrRelocations(const StructTypeInfo& struct_info, std::vector<DataRelocation>& relocations) const {
	if (struct_info.has_vtable && struct_info.vtable_symbol.empty()) {
		return false;
	}
	bool eligible = true;
	// The walk uses explicit child edges because a record member must be
	// rejected, not expanded, and a resolved pointer keeps alias-chasing
	// identical to resolveToConcreteStructTypeInfo.
	// A non-virtual primary chain at offset zero shares the object's primary
	// vptr. Every other polymorphic base, including indirect ones, needs a
	// secondary-vtable relocation at its cumulative offset. The complete object
	// publishes those tables for the whole non-virtual base chain.
	const StructWalkOptions options{
		StructWalkFlags::ManualChildEdges | StructWalkFlags::SkipInvalidChildren,
		StructWalkOrder::MembersFirst};
	const StructWalkOutcome outcome = walkStructSubobjects(&struct_info, options,
		[&](const StructTypeInfo& current, StructWalkQueue& queue) {
			if (current.is_union || !current.virtual_bases.empty() ||
				!current.hasCompleteObjectLayout() || current.has_deferred_base_classes ||
				structHasDeferredBase(current) || current.hasDefaultMemberInitializers()) {
				eligible = false;
				return StructWalkAction::Stop;
			}
			for (const StructMember& member : current.members) {
				if (member.is_reference()) {
					eligible = false;
					return StructWalkAction::Stop;
				}
				if (member.type_index.is_valid()) {
					if (const TypeInfo* member_type_info = resolveToConcreteStructTypeInfo(member.type_index)) {
						if (member_type_info->getStructInfo()) {
							eligible = false;
							return StructWalkAction::Stop;
						}
					}
				}
			}
			for (const BaseClassSpecifier& base : current.base_classes) {
				if (base.is_virtual) {
					eligible = false;
					return StructWalkAction::Stop;
				}
				const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
				const StructTypeInfo* base_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
				if (base_info == nullptr) {
					eligible = false;
					return StructWalkAction::Stop;
				}
				if (!queue.enqueue(base_info, StructWalkEdge::Base)) {
					eligible = false;
					return StructWalkAction::Stop;
				}
			}
			return StructWalkAction::Continue;
		});
	if (outcome != StructWalkOutcome::Completed || !eligible) {
		return false;
	}
	const std::vector<VptrSite> sites = collectPolymorphicVptrSites(struct_info, struct_info.getName(), false);
	if (sites.empty()) {
		return false;
	}
	relocations.clear();
	for (const VptrSite& site : sites) {
		relocations.push_back(DataRelocation{site.offset, site.symbol, 0});
	}
	return true;
}

unsigned long long AstToIr::aggregateMemberLeafRawValue(const StructMember& member, const ConstExpr::EvalResult& leaf) const {
	const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	bool member_object_pointer = member.memberType() == TypeCategory::MemberObjectPointer;
	if (member.canonical_type_id) {
		const CanonicalTypeNode member_node = canonical_types.node(canonical_types.withoutTopLevelQualifiers(member.canonical_type_id));
		if (member_node.kind == CanonicalTypeKind::Array && member_node.child) {
			member_object_pointer = member_object_pointer || isCanonicalMemberObjectPointerType(canonical_types, member_node.child);
		} else {
			member_object_pointer = member_object_pointer || member_node.kind == CanonicalTypeKind::MemberObjectPointer;
		}
	}
	if (member_object_pointer) {
		return ConstExpr::memberObjectPointerObjectRepresentation(leaf);
	}
	const TypeCategory member_type = member.memberType();
	if (member_type == TypeCategory::Float) {
		float fval = static_cast<float>(leaf.as_double());
		uint32_t fbits = 0;
		std::memcpy(&fbits, &fval, sizeof(float));
		return static_cast<unsigned long long>(fbits);
	}
	if (member_type == TypeCategory::Double || member_type == TypeCategory::LongDouble) {
		double dval = leaf.as_double();
		unsigned long long dbits = 0;
		std::memcpy(&dbits, &dval, sizeof(double));
		return dbits;
	}
	return evalResultScalarToRaw(leaf);
}

void AstToIr::resetLocalVarIds() {
	local_var_declarations_.clear();
	local_var_spelling_uses_.clear();
	next_local_var_id_ = 0;
}

LocalVarId AstToIr::declareLocalVarId(const ASTNode& declaration, StringHandle spelling) {
	// Only locals claim a numeric id; a non-local entity passed here would make
	// two unrelated declarations collide on the same frame.
	if (!declaration.has_value()) {
		throw InternalError("Local identity requires a declaration");
	}
	StringHandle display_name = spelling;
	for (LocalVarSpellingUse& use : local_var_spelling_uses_) {
		if (use.spelling != spelling) {
			continue;
		}
		// A later declaration of a spelling already in this function shadows the
		// earlier one and needs storage of its own. The suffix keeps the display
		// name traceable to the spelling it came from.
		const uint32_t prior_declarations = use.declarations;
		use.declarations = prior_declarations + 1;
		// '#' rather than '$': '$' is the template-instantiation separator
		// (template_name$<hash>) and simpleBaseName() truncates at the first
		// one, so a display name must not look like instantiation metadata.
		display_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append(spelling)
				.append('#')
				.append(std::to_string(prior_declarations))
				.commit());
		break;
	}
	if (display_name == spelling) {
		local_var_spelling_uses_.push_back(LocalVarSpellingUse{spelling, 1});
	}
	const LocalVarId id{++next_local_var_id_};
	ir_.setLocalDebugName(id.value, display_name);
	const DeclarationNode* declaration_node = get_decl_from_symbol(declaration);
	if (!declaration_node) {
		throw InternalError("Local identity requires a variable declaration");
	}
	local_var_declarations_.push_back(declaration_node);
	return id;
}

LocalVarId AstToIr::localVarIdFor(const ASTNode& resolved_symbol, StringHandle /*spelling*/) const {
	const DeclarationNode* declaration = get_decl_from_symbol(resolved_symbol);
	if (!declaration) {
		return LocalVarId{};
	}
	for (size_t index = 0; index < local_var_declarations_.size(); ++index) {
		if (local_var_declarations_[index] == declaration) {
			return LocalVarId{static_cast<uint32_t>(index + 1)};
		}
	}
	return LocalVarId{};
}

const DeclarationNode* AstToIr::localDeclarationFor(LocalVarId id) const {
	if (id.value == 0) {
		return nullptr;
	}
	if (id.value == 0 || id.value > local_var_declarations_.size()) {
		throw InternalError("Local identity has no registered declaration");
	}
	return local_var_declarations_[id.value - 1];
}

const DeclarationNode* AstToIr::declarationForVariableKey(const VariableKey& key) const {
	if (const auto* spelling = std::get_if<StringHandle>(&key)) {
		return lookupDeclaration(*spelling);
	}
	return localDeclarationFor(std::get<LocalVarId>(key));
}

VariableKey AstToIr::variableKeyForSymbol(const ASTNode& resolved_symbol, StringHandle spelling) const {
	const LocalVarId id = localVarIdFor(resolved_symbol, spelling);
	if (id.value != 0) {
		return VariableKey{id};
	}
	return VariableKey{spelling};
}

VariableKey AstToIr::resolvedVariableKey(StringHandle name) const {
	const StringHandle interned = name.isValid() ? name : StringTable::getOrInternStringHandle(StringTable::getStringView(name));
	const std::optional<ASTNode> symbol = lookupSymbol(interned);
	const VariableKey key = variableKeyForSymbol(symbol.value_or(ASTNode{}), interned);
	if (const auto* local = std::get_if<LocalVarId>(&key); local != nullptr && local->value != 0) {
		return key;
	}
	if (symbol.has_value()) {
		if (const auto it = global_variable_names_.find(interned); it != global_variable_names_.end()) {
			return VariableKey{it->second};
		}
		if (const DeclarationNode* declaration = get_decl_from_symbol(*symbol); declaration != nullptr && declaration->has_mangled_name()) {
			return VariableKey{declaration->mangled_name_handle()};
		}
	}
	return key;
}

VariableKey AstToIr::resolvedVariableKey(std::string_view name) const {
	return resolvedVariableKey(StringTable::getOrInternStringHandle(name));
}

ConstExpr::EvaluationContext AstToIr::makeEvalContext(const SymbolTable& symbols) const {
	ConstExpr::EvaluationContext ctx(symbols, parser_);
	if (global_symbol_table_) {
		ctx.global_symbols = global_symbol_table_;
	}
	TemplateEnvironment function_environment;
	bool has_function_environment = false;
	if (current_function_node_ != nullptr &&
		current_function_node_->has_outer_template_bindings()) {
		has_function_environment = true;
		OuterTemplateBinding function_binding;
		function_binding.param_names.assign(
			current_function_node_->outer_template_param_names().begin(),
			current_function_node_->outer_template_param_names().end());
		const auto function_args = toTemplateTypeArgList(
			std::span<const TypeInfo::TemplateArgInfo>(
				current_function_node_->outer_template_args().data(),
				current_function_node_->outer_template_args().size()));
		function_binding.param_args.assign(function_args.begin(), function_args.end());
		function_binding.all_args = function_args;
		function_environment = buildTemplateEnvironment(function_binding);
		function_environment.bindings.insert(
			function_environment.bindings.end(),
			ctx.template_environment.bindings.begin(),
			ctx.template_environment.bindings.end());
		ctx.template_environment = std::move(function_environment);
		ctx.template_param_names.reserve(
			current_function_node_->outer_template_param_names().size());
		ctx.template_args.reserve(function_binding.all_args.size());
		for (StringHandle param_name :
			 current_function_node_->outer_template_param_names()) {
			ctx.template_param_names.push_back(StringTable::getStringView(param_name));
		}
		ctx.template_args.assign(
			function_binding.all_args.begin(),
			function_binding.all_args.end());
	}
	if (current_struct_name_.isValid()) {
		const auto& types_by_name = getTypesByNameMap();
		auto struct_type_it = types_by_name.find(current_struct_name_);
		if (struct_type_it != types_by_name.end() && struct_type_it->second != nullptr) {
			const TypeInfo* struct_type_info = struct_type_it->second;
			ctx.struct_info = struct_type_info->getStructInfo();
			if (ctx.struct_info != nullptr) {
				ctx.struct_type_index = struct_type_info->registeredTypeIndex().withCategory(struct_type_info->typeEnum());
				if (const auto* inst_ctx = struct_type_info->instantiationContext()) {
					TemplateEnvironment struct_environment = buildTemplateEnvironment(*inst_ctx);
					if (has_function_environment) {
						function_environment.bindings.insert(
							function_environment.bindings.end(),
							struct_environment.bindings.begin(),
							struct_environment.bindings.end());
						ctx.template_environment = std::move(function_environment);
					} else {
						ctx.template_environment = std::move(struct_environment);
					}
					ctx.template_param_names.reserve(inst_ctx->param_names.size());
					ctx.template_args.reserve(inst_ctx->param_args().size());
					for (StringHandle param_name : inst_ctx->param_names) {
						ctx.template_param_names.push_back(StringTable::getStringView(param_name));
					}
					for (const auto& arg_info : inst_ctx->param_args()) {
						ctx.template_args.push_back(toTemplateTypeArg(arg_info));
					}
				}
			}
		}
	}
	return ctx;
}

void AstToIr::queueDeferredMemberFunctionFromNode(
	StringHandle struct_name,
	ASTNode function_node,
	NamespaceHandle namespace_handle) {
	const void* function_node_key = function_node.raw_pointer();
	if (function_node_key == nullptr ||
		!deferred_member_function_nodes_.insert(function_node_key).second) {
		return;
	}
	DeferredMemberFunctionInfo deferred_info;
	deferred_info.struct_name = struct_name;
	deferred_info.function_node = function_node;
	deferred_info.namespace_handle = namespace_handle;
	if (!deferred_info.namespace_handle.isValid()) {
		deferred_info.namespace_handle = buildNamespaceHandleForStructName(struct_name);
	}
	deferred_member_functions_.push_back(std::move(deferred_info));
}

bool AstToIr::hasPendingOdrUsedSpecialMembers() const {
	return odr_used_special_members_processed_ < sema_.odrUsedSpecialMembers().size();
}

void AstToIr::queueOdrUsedSpecialMembers() {
	const std::span<const OdrUsedSpecialMember> published = sema_.odrUsedSpecialMembers();
	while (odr_used_special_members_processed_ < published.size()) {
		const OdrUsedSpecialMember& entry = published[odr_used_special_members_processed_++];
		if (!entry.declaration.is<ConstructorDeclarationNode>() && !entry.declaration.is<FunctionDeclarationNode>()) {
			continue;
		}
		queueDeferredMemberFunctionFromNode(entry.owner_name, entry.declaration, entry.namespace_handle);
	}
}

const ConstructorDeclarationNode* AstToIr::ensureSynthesizedBaseConstructor(
	const TypeInfo& base_type_info,
	StructTypeInfo& base_struct_info,
	bool move) {
	auto [entry, inserted] = synthesized_implicit_base_constructors_.try_emplace(&base_struct_info);
	if (inserted) {
		entry->second = createUnregisteredImplicitSameTypeConstructors(
			base_struct_info, base_type_info.registeredTypeIndex(), base_type_info, base_struct_info.name);
		if (entry->second.copy_constructor.is<ConstructorDeclarationNode>()) {
			queueConstructorDefinition(base_type_info, &entry->second.copy_constructor.as<ConstructorDeclarationNode>());
		}
		if (entry->second.move_constructor.is<ConstructorDeclarationNode>()) {
			queueConstructorDefinition(base_type_info, &entry->second.move_constructor.as<ConstructorDeclarationNode>());
		}
	}
	ASTNode selected = move ? entry->second.move_constructor : entry->second.copy_constructor;
	if (!selected.is<ConstructorDeclarationNode>()) {
		selected = entry->second.copy_constructor;
	}
	return selected.is<ConstructorDeclarationNode>() ? &selected.as<ConstructorDeclarationNode>() : nullptr;
}

const FunctionDeclarationNode* AstToIr::ensureSynthesizedAssignment(const TypeInfo& type_info, StructTypeInfo& struct_info, bool move) {
	if (move && !struct_info.isMoveAssignmentDeleted()) {
		if (const StructMemberFunction* existing = struct_info.findMoveAssignmentOperator(true);
			existing != nullptr && existing->function_decl.is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& assignment = existing->function_decl.as<FunctionDeclarationNode>();
			if (assignment.is_implicit()) {
				queueDeferredMemberFunctionFromNode(type_info.name(), existing->function_decl, struct_info.namespace_handle);
			}
			return &assignment;
		}
	}
	if (!struct_info.isCopyAssignmentDeleted()) {
		if (const StructMemberFunction* existing = struct_info.findCopyAssignmentOperator(true);
			existing != nullptr && existing->function_decl.is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& assignment = existing->function_decl.as<FunctionDeclarationNode>();
			if (assignment.is_implicit()) {
				queueDeferredMemberFunctionFromNode(type_info.name(), existing->function_decl, struct_info.namespace_handle);
			}
			return &assignment;
		}
	}
	auto [entry, inserted] = synthesized_implicit_assignments_.try_emplace(&struct_info);
	if (inserted) {
		entry->second = createUnregisteredImplicitSameTypeAssignments(
			struct_info, type_info.registeredTypeIndex(), type_info, struct_info.name);
		if (entry->second.copy_assignment.is<FunctionDeclarationNode>()) {
			queueDeferredMemberFunctionFromNode(type_info.name(), entry->second.copy_assignment, struct_info.namespace_handle);
		}
		if (entry->second.move_assignment.is<FunctionDeclarationNode>()) {
			queueDeferredMemberFunctionFromNode(type_info.name(), entry->second.move_assignment, struct_info.namespace_handle);
		}
	}
	ASTNode selected = move ? entry->second.move_assignment : entry->second.copy_assignment;
	if (!selected.is<FunctionDeclarationNode>()) {
		selected = entry->second.copy_assignment;
	}
	return selected.is<FunctionDeclarationNode>() ? &selected.as<FunctionDeclarationNode>() : nullptr;
}

void AstToIr::queueConstructorDefinition(
	const TypeInfo& type_info,
	const ConstructorDeclarationNode* constructor) {
	if (!constructor || constructor->has_template_parameters()) {
		return;
	}
	const ConstructorDeclarationNode* constructor_to_queue = constructor;
	if (!constructor_to_queue->is_materialized()) {
		if (std::optional<ASTNode> materialized_constructor =
				sema_.parserSemanticServices().ensureMemberFunctionMaterialized(
					type_info.name(),
					*constructor_to_queue);
			materialized_constructor.has_value() &&
			materialized_constructor->is<ConstructorDeclarationNode>()) {
			constructor_to_queue =
				&materialized_constructor->as<ConstructorDeclarationNode>();
		}
	}
	// Unique out-of-line constructors are defined in another TU. Do not emit a
	// local body; the call remains an EXTERNAL reference.
	if (!constructor_to_queue->is_materialized() && !constructor_to_queue->is_implicit()) {
		return;
	}
	queueDeferredMemberFunctionFromNode(
		type_info.name(),
		ASTNode(constructor_to_queue),
		type_info.getStructInfo() != nullptr
			? type_info.getStructInfo()->namespace_handle
			: NamespaceHandle{});
}

void AstToIr::requestInlineFunctionEmission(const FunctionDeclarationNode& node) {
	if (!node.is_inline() || !node.is_materialized()) {
		return;
	}
	const void* node_key = static_cast<const void*>(&node);
	if (!needed_inline_function_nodes_.insert(node_key).second) {
		return;
	}
	if (node.is_member_function()) {
		// [class.mfct]/1: an in-class member definition is inline, so its body is
		// needed only when this TU ODR-uses it. Emit through the member queue so
		// the owning class and namespace context survive until the deferred pass.
		StringHandle owner_name = StringTable::getOrInternStringHandle(node.parent_struct_name());
		if (!owner_name.isValid()) {
			owner_name = current_struct_name_;
		}
		if (!owner_name.isValid()) {
			throw InternalError("Inline member function ODR-use has no owning class");
		}
		queueDeferredMemberFunctionFromNode(owner_name, ASTNode(&node), node.namespace_handle());
		return;
	}
	auto deferred_it = deferred_inline_function_nodes_.find(node_key);
	if (deferred_it != deferred_inline_function_nodes_.end()) {
		inline_emission_worklist_.push_back(deferred_it->second);
	}
}

void AstToIr::requestVtableSlotMemberBodies(const StructTypeInfo& struct_info) {
	if (!struct_info.has_vtable) {
		return;
	}
	// A published vftable names every non-pure virtual function it dispatches to,
	// including the primary and secondary slots inherited from base subobjects, so
	// the same ODR-use that compiles one member body also needs the deferred inline
	// bodies of the whole hierarchy. Walk explicitly to keep virtual-base diamonds
	// from repeating a class.
	std::vector<const StructTypeInfo*> pending{&struct_info};
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		pending.pop_back();
		if (current == nullptr || !current->has_vtable ||
			!vtable_slot_bodies_requested_.insert(current).second) {
			continue;
		}
		for (const StructMemberFunction& member : current->member_functions) {
			if (member.is_pure_virtual || (member.vtable_index < 0 && member.secondary_vtable_index < 0)) {
				continue;
			}
			if (member.is_destructor) {
				requestDestructorBody(current->name);
				continue;
			}
			if (member.function_decl.is<FunctionDeclarationNode>()) {
				requestInlineFunctionEmission(member.function_decl.as<FunctionDeclarationNode>());
			}
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
				base_type_info != nullptr && base_type_info->getStructInfo() != nullptr) {
				pending.push_back(base_type_info->getStructInfo());
			}
		}
		for (const BaseClassSpecifier& virtual_base : current->virtual_bases) {
			if (const TypeInfo* base_type_info = tryGetTypeInfo(virtual_base.type_index);
				base_type_info != nullptr && base_type_info->getStructInfo() != nullptr) {
				pending.push_back(base_type_info->getStructInfo());
			}
		}
	}
}

void AstToIr::requestDestructorBody(StringHandle owner_name) {
	if (!owner_name.isValid()) {
		return;
	}
	const TypeInfo* type_info = findTypeByName(owner_name);
	const StructTypeInfo* struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
	const StructMemberFunction* destructor = struct_info != nullptr ? struct_info->findDestructor() : nullptr;
	if (destructor == nullptr || !destructor->function_decl.is<DestructorDeclarationNode>()) {
		return;
	}
	const DestructorDeclarationNode& node = destructor->function_decl.as<DestructorDeclarationNode>();
	if (!node.is_inline() || !node.is_materialized()) {
		return;
	}
	if (!needed_inline_function_nodes_.insert(static_cast<const void*>(&node)).second) {
		return;
	}
	queueDeferredMemberFunctionFromNode(owner_name, destructor->function_decl, NamespaceHandle{});
}

void AstToIr::requestOdrUsedDestructorBodies() {
	const std::span<const IrInstruction> instructions = ir_.getInstructions();
	const size_t instruction_count = instructions.size();
	if (destructor_use_scan_processed_ > instruction_count) {
		// A rolled-back member body truncated the IR; only scan what remains.
		destructor_use_scan_processed_ = instruction_count;
	}
	for (size_t index = destructor_use_scan_processed_; index < instruction_count; ++index) {
		const IrInstruction& instruction = instructions[index];
		if (instruction.getOpcode() != IrOpcode::DestructorCall) {
			continue;
		}
		requestDestructorBody(instruction.getTypedPayload<DestructorCallOp>().struct_name);
	}
	destructor_use_scan_processed_ = instruction_count;
}

void AstToIr::requestSameTypeConstructorBodies(const StructTypeInfo& struct_info, CVQualifier source_cv) {
	// The backend selects through sema's class-level view for both the throw
	// operand and catch-by-value copies, so request the same choice for each
	// preference. Duplicate requests collapse on the queue's node identity.
	// Semantic analysis already diagnosed a deleted or inaccessible winner at
	// the throw or handler, so a deleted selection has no body to emit here.
	// The caller passes the throw operand's published cv (or None where the
	// source is a non-const lvalue) so this view matches sema's selection.
	for (const bool prefer_move : {false, true}) {
		SemanticConstructorSelectionDetails selection_details;
		const ConstructorDeclarationNode* selected = sema_.selectSameTypeConstructorForClass(struct_info,
			prefer_move ? ValueCategory::XValue : ValueCategory::LValue,
			source_cv, Token{}, selection_details);
		if (selected == nullptr || hasFlag(selection_details.flags, ConstructorSelectionWinnerFlags::WinnerIsDeleted)) {
			continue;
		}
		needed_inline_function_nodes_.insert(static_cast<const void*>(selected));
		queueDeferredMemberFunctionFromNode(struct_info.name, ASTNode(selected), struct_info.namespace_handle);
	}
}

void AstToIr::generateDeferredInlineFunctions() {
	while (inline_emission_worklist_processed_ < inline_emission_worklist_.size()) {
		ASTNode function_node = inline_emission_worklist_[inline_emission_worklist_processed_++];
		if (!function_node.is<FunctionDeclarationNode>()) {
			continue;
		}
		const FunctionDeclarationNode& func = function_node.as<FunctionDeclarationNode>();
		StringHandle saved_function = current_function_name_;
		auto saved_namespace = current_namespace_stack_;
		current_function_name_ = StringHandle();
		try {
			recordCodegenToParserCallback();
			parser_.enqueuePendingSemanticRootIfNeeded(function_node);
			normalizePendingSemanticRoots();
			visitFunctionDeclarationNode(func);
		} catch (...) {
			current_function_name_ = saved_function;
			current_namespace_stack_ = saved_namespace;
			throw;
		}
		current_function_name_ = saved_function;
		current_namespace_stack_ = saved_namespace;
	}
}

bool AstToIr::shouldDeferImplicitConstructorCodegen(const ConstructorDeclarationNode& ctor) const {
	if (!ctor.is_implicit()) {
		return false;
	}
	// [class.copy.ctor]/8 and [class.default.ctor]/1: implicitly-declared
	// copy, move, and default constructors are inline functions. Their bodies
	// are needed only when this TU ODR-uses the class through a constructor
	// call, which queues the declaration from finalizeConstructorCallOp.
	// Gating default constructors on `std::is_trivial` kept polymorphic classes
	// eager, because a class with a vtable is never trivially default-constructible.
	return true;
}

void AstToIr::exitScope() {
	if (!scope_stack_.empty()) {
		// If try-cleanup capture is active and this is the target scope depth,
		// record vars in LIFO order before emitting their destructors.
		if (capture_try_cleanup_ && scope_stack_.size() == capture_try_cleanup_depth_) {
			for (auto it = scope_stack_.back().rbegin(); it != scope_stack_.back().rend(); ++it) {
				captured_try_cleanup_vars_.push_back(*it);
			}
		}
		// Generate destructor calls for all variables in this scope (in reverse order)
		const auto& scope_vars = scope_stack_.back();
		for (auto it = scope_vars.rbegin(); it != scope_vars.rend(); ++it) {
			// Generate destructor call
			DestructorCallOp dtor_op;
			dtor_op.struct_name = it->struct_name;
			dtor_op.object = toVariableBase(it->variable_key);
			ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), Token()));
		}
		scope_stack_.pop_back();
	}
}

void AstToIr::emitActiveCatchScopeDestructors() {
	if (catch_scope_stack_.empty()) {
		return;
	}

	size_t catch_scope_index = catch_scope_stack_.size();
	for (size_t i = catch_scope_stack_.size(); i > 0; --i) {
		size_t candidate_index = i - 1;
		if (catch_scope_stack_[candidate_index].try_depth == active_try_statement_depth_) {
			catch_scope_index = candidate_index;
			break;
		}
	}

	if (catch_scope_index == catch_scope_stack_.size()) {
		return;
	}

	// The try-depth match answers whether this throw/rethrow is leaving an active
	// catch context at all. Once it is, frontend-emitted cleanup must cover the
	// full active catch chain because Windows catch-body locals are not yet
	// modeled as first-class unwind actions in the FH3 unwind map.
	size_t catch_scope_base_depth = catch_scope_stack_.front().base_depth;

	if (scope_stack_.size() <= catch_scope_base_depth) {
		return;
	}

	for (size_t scope_index = scope_stack_.size(); scope_index > catch_scope_base_depth; --scope_index) {
		const auto& scope_vars = scope_stack_[scope_index - 1];
		for (auto it = scope_vars.rbegin(); it != scope_vars.rend(); ++it) {
			DestructorCallOp dtor_op;
			dtor_op.struct_name = it->struct_name;
			dtor_op.object = toVariableBase(it->variable_key);
			ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), Token()));
		}
	}
}

void AstToIr::exitFunctionScope() {
	if (scope_stack_.empty())
		return;

	// Capture vars in LIFO order for the cleanup LP, but only those with destructors
	pending_function_cleanup_vars_.clear();
	for (auto it = scope_stack_.back().rbegin(); it != scope_stack_.back().rend(); ++it) {
		pending_function_cleanup_vars_.push_back(CleanupAction{it->struct_name, it->variable_key, false, LocalVarId{}});
	}

	// Call normal exitScope to emit destructor IR instructions
	exitScope();
}

void AstToIr::emitPendingFunctionCleanupLP(const Token& token) {
	// Always emit FunctionCleanupLP when either:
	// (a) There are function-scope locals awaiting cleanup (the common case), OR
	// (b) A return expression constructed a hidden-slot result that must be
	//     destroyed if later cleanup throws, OR
	// (c) The function has typed catch handlers (function_has_typed_catch_ flag).
	//     On ELF, ElfCatchNoMatch emits a forward reference to __elf_no_match_lp_<n>
	//     that must be resolved by handleFunctionCleanupLP().  On Windows, the
	//     ElfCatchNoMatch handler is a no-op, but emitting an extra FunctionCleanupLP
	//     with empty cleanup actions is also a no-op there (early return in the handler).
	if (pending_function_cleanup_vars_.empty() && pending_return_slot_cleanup_actions_.empty() &&
		pending_subobject_cleanup_actions_.empty() && !function_has_typed_catch_) {
		return;
	}

	FunctionCleanupLPOp cleanup_op;
	cleanup_op.cleanup_actions = std::move(pending_function_cleanup_vars_);
	// A return-slot result is constructed before local destruction starts, so it
	// unwinds after the locals it outlives.
	for (CleanupAction& action : pending_return_slot_cleanup_actions_) {
		cleanup_op.cleanup_actions.push_back(std::move(action));
	}
	pending_return_slot_cleanup_actions_.clear();
	// Subobject cleanups are registered in construction order; unwind runs them
	// in reverse. They are skipped once the owning object is fully constructed.
	for (auto it = pending_subobject_cleanup_actions_.rbegin(); it != pending_subobject_cleanup_actions_.rend(); ++it) {
		cleanup_op.cleanup_actions.push_back(*it);
	}
	pending_subobject_cleanup_actions_.clear();
	ir_.addInstruction(IrInstruction(IrOpcode::FunctionCleanupLP, std::move(cleanup_op), token));
	function_has_typed_catch_ = false;
}

void AstToIr::registerHiddenReturnSlotCleanup(const Token& token) {
	const TypeInfo* type_info = tryGetTypeInfo(current_function_return_type_index_);
	const StructTypeInfo* struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
	if (struct_info == nullptr || !needsDestructorCleanup(*struct_info)) {
		return;
	}
	// The flag starts zeroed and is set only after the result construction
	// completes, so unwinding from an earlier partial construction skips it.
	const LocalVarId flag_id{next_synthetic_construction_flag_id_++};
	LocalConstructionOp init_op;
	init_op.local_id = flag_id;
	ir_.addInstruction(IrInstruction(IrOpcode::InitLocalConstruction, std::move(init_op), token));
	LocalConstructionOp mark_op;
	mark_op.local_id = flag_id;
	ir_.addInstruction(IrInstruction(IrOpcode::MarkConstructed, std::move(mark_op), token));
	pending_return_slot_cleanup_actions_.push_back(CleanupAction{
		struct_info->name,
		StringTable::getOrInternStringHandle("__return_slot"),
		true,
		flag_id});
}

void AstToIr::registerVariableWithDestructor(VariableKey variable_key, StringHandle struct_name) {
	registerVariableWithDestructor(variable_key, struct_name, DestructorSkip::None);
}

void AstToIr::registerVariableWithDestructor(VariableKey variable_key, StringHandle struct_name, DestructorSkip skip) {
	if (!scope_stack_.empty()) {
		for (auto& variable : scope_stack_.back()) {
			if (variable.variable_key == variable_key) {
				if (skip == DestructorSkip::OnSuccessfulReturn) { variable.skip = DestructorSkip::OnSuccessfulReturn; }
				return;
			}
		}
		scope_stack_.back().push_back({variable_key, struct_name, skip});
	}
}

LocalVarId AstToIr::trackConstructorObject(const Token& token) {
	const LocalVarId flag{next_synthetic_construction_flag_id_++};
	ir_.addInstruction(IrInstruction(IrOpcode::InitLocalConstruction, LocalConstructionOp{.local_id = flag}, token));
	return flag;
}

void AstToIr::markConstructorObjectConstructed(LocalVarId flag, const Token& token) {
	ir_.addInstruction(IrInstruction(IrOpcode::MarkConstructed, LocalConstructionOp{.local_id = flag}, token));
}

void AstToIr::finishTrackedConstructor(LocalVarId owner_flag, const Token& token) {
	markConstructorObjectConstructed(owner_flag, token);
	emitVoidReturn(token);
	emitPendingFunctionCleanupLP(token);
}

void AstToIr::emitTrackedSubobjectConstruction(ConstructorCallOp&& call, const TypeInfo& type, LocalVarId owner_flag, ConstructorSubobject subobject,
	const Token& token) {
	const StructTypeInfo* record = type.getStructInfo();
	if (record == nullptr || !needsDestructorCleanup(*record)) {
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(call), token));
		return;
	}

	const auto flag = trackConstructorObject(token);
	const int offset = call.base_class_offset;
	ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(call), token));
	markConstructorObjectConstructed(flag, token);

	CleanupAction action;
	action.struct_name = type.name();
	action.variable_key = StringTable::getOrInternStringHandle("this");
	action.construction_flag_id = flag;
	action.skip_if_constructed_id = owner_flag;
	action.base_class_offset = offset;
	action.object_is_pointer = true;
	action.call_base_object_variant = subobject == ConstructorSubobject::Base;
	pending_subobject_cleanup_actions_.push_back(std::move(action));
}

void AstToIr::registerFullExpressionTempDestructor(StringHandle struct_name,
												   std::variant<StringHandle, TempVar, LocalVarId> object,
												   bool object_is_pointer) {
	pending_full_expression_temp_dtors_.push_back(FullExpressionTempDestructorInfo{
		struct_name,
		std::move(object),
		object_is_pointer});
}

void AstToIr::emitAndClearFullExpressionTempDestructors() {
	for (auto it = pending_full_expression_temp_dtors_.rbegin();
		 it != pending_full_expression_temp_dtors_.rend();
		 ++it) {
		DestructorCallOp dtor_op;
		dtor_op.struct_name = it->struct_name;
		dtor_op.object = it->object;
		dtor_op.object_is_pointer = it->object_is_pointer;
		ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), Token()));
	}
	pending_full_expression_temp_dtors_.clear();
}

void AstToIr::emitDestructorsForNonLocalExit(size_t target_depth, DestructorSkip skip) {
	// Emit destructor calls for all variables in scopes from the current innermost scope
	// down to (but not including) target_depth, in LIFO order (innermost scope first).
	// Does NOT modify scope_stack_ — the normal exitScope() calls will still run later
	// (emitting dead code after the jump), which is harmless.
	for (size_t scope_index = scope_stack_.size(); scope_index > target_depth; --scope_index) {
		const auto& scope_vars = scope_stack_[scope_index - 1];
		for (auto it = scope_vars.rbegin(); it != scope_vars.rend(); ++it) {
			if (skip == DestructorSkip::OnSuccessfulReturn && it->skip == DestructorSkip::OnSuccessfulReturn) {
				continue;
			}
			DestructorCallOp dtor_op;
			dtor_op.struct_name = it->struct_name;
			dtor_op.object = toVariableBase(it->variable_key);
			ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), Token()));
		}
	}
}

// Pre-scan a statement subtree to populate label_scope_depth_map_ before the main IR
// generation pass.  This mirrors the scope-creation rules in the main visitor so that
// every LabelStatementNode is recorded with the scope_stack_ depth it would have during
// the real visit.  Both forward and backward goto statements can then look up the
// target depth from the map.
void AstToIr::prescanLabels(const ASTNode& node, size_t depth) {
	if (node.is<LabelStatementNode>()) {
		const auto& label = node.as<LabelStatementNode>();
		// getOrInternStringHandle accepts string_view directly — no extra allocation needed.
		label_scope_depth_map_[StringTable::getOrInternStringHandle(label.label_name())] = depth;
	} else if (node.is<BlockNode>()) {
		const auto& block = node.as<BlockNode>();
		// Mirror the scope-creation rule from visitBlockNode: a block whose statements
		// are ALL VariableDeclarationNodes (two or more) does NOT push a new scope.
		bool only_var_decls = true;
		size_t var_decl_count = 0;
		// Single pass: gather the scope-creation predicate AND recurse into children.
		block.get_statements().visit([&](const ASTNode& stmt) {
			if (stmt.is<VariableDeclarationNode>())
				var_decl_count++;
			else
				only_var_decls = false;
		});
		bool enter_scope = !(only_var_decls && var_decl_count > 1);
		size_t new_depth = enter_scope ? depth + 1 : depth;
		block.get_statements().visit([&](const ASTNode& stmt) {
			prescanLabels(stmt, new_depth);
		});
	} else if (node.is<IfStatementNode>()) {
		const auto& if_stmt = node.as<IfStatementNode>();
		// if / if constexpr: then/else bodies are BlockNodes which manage their own scope.
		prescanLabels(if_stmt.get_then_statement(), depth);
		if (if_stmt.has_else()) {
			prescanLabels(*if_stmt.get_else_statement(), depth);
		}
	} else if (node.is<ForStatementNode>()) {
		// visitForStatementNode (IrGenerator_Stmt_Control.cpp) calls enterScope() explicitly
		// before visiting the body, adding one scope level for the for-init variables.
		// The body is then a BlockNode which adds another level of its own.
		// Passing depth + 1 here lets the BlockNode branch above handle that second increment.
		prescanLabels(node.as<ForStatementNode>().get_body_statement(), depth + 1);
	} else if (node.is<WhileStatementNode>()) {
		// visitWhileStatementNode does NOT call enterScope(); the body BlockNode does.
		prescanLabels(node.as<WhileStatementNode>().get_body_statement(), depth);
	} else if (node.is<DoWhileStatementNode>()) {
		prescanLabels(node.as<DoWhileStatementNode>().get_body_statement(), depth);
	} else if (node.is<RangedForStatementNode>()) {
		const auto& ranged_for = node.as<RangedForStatementNode>();
		// Range-for lowering enters one scope for the loop variable and, when present,
		// another outer scope for the C++20 init-statement before visiting the body.
		size_t body_depth = depth + 1 + (ranged_for.has_init_statement() ? 1 : 0);
		prescanLabels(ranged_for.get_body_statement(), body_depth);
	} else if (node.is<SwitchStatementNode>()) {
		// The switch visitor iterates the body block's children inline without calling
		// enterScope(), so we must NOT let the body go through the BlockNode handler
		// (which would increment depth).  Instead, iterate children at the current depth.
		const auto& body = node.as<SwitchStatementNode>().get_body();
		if (body.is<BlockNode>()) {
			body.as<BlockNode>().get_statements().visit([&](const ASTNode& stmt) {
				prescanLabels(stmt, depth);
			});
		}
	} else if (node.is<CaseLabelNode>()) {
		const auto& case_node = node.as<CaseLabelNode>();
		if (case_node.has_statement()) {
			ASTNode case_stmt = *case_node.get_statement();
			// The switch visitor unwraps case-body BlockNodes inline (no enterScope),
			// so mirror that here: iterate the block's children at the same depth.
			if (case_stmt.is<BlockNode>()) {
				case_stmt.as<BlockNode>().get_statements().visit([&](const ASTNode& s) {
					prescanLabels(s, depth);
				});
			} else {
				prescanLabels(case_stmt, depth);
			}
		}
	} else if (node.is<DefaultLabelNode>()) {
		const auto& def_node = node.as<DefaultLabelNode>();
		if (def_node.has_statement()) {
			ASTNode def_stmt = *def_node.get_statement();
			if (def_stmt.is<BlockNode>()) {
				def_stmt.as<BlockNode>().get_statements().visit([&](const ASTNode& s) {
					prescanLabels(s, depth);
				});
			} else {
				prescanLabels(def_stmt, depth);
			}
		}
	} else if (node.is<TryStatementNode>()) {
		const auto& try_stmt = node.as<TryStatementNode>();
		// The try block manages its own scope, while catch lowering opens an
		// additional handler scope before visiting the catch body BlockNode.
		prescanLabels(try_stmt.try_block(), depth);
		for (const auto& catch_node : try_stmt.catch_clauses()) {
			prescanLabels(catch_node.as<CatchClauseNode>().body(), depth + 1);
		}
	}
	// All other node types (expressions, plain declarations, break, continue, return,
	// goto, case values, etc.) cannot contain LabelStatementNodes — no recursion needed.
}

// Helper functions to emit store instructions
// These can be used by both the unified handler and special-case code

// Emit ArrayStore instruction
void AstToIr::emitArrayStore(TypeCategory element_type, int element_size_bits,
							 std::variant<StringHandle, TempVar, LocalVarId> array,
							 const TypedValue& index, const TypedValue& value,
							 int64_t member_offset, bool base_holds_address,
							 const Token& token) {
	ArrayStoreOp payload;
	payload.element_type_index = TypeIndex{0, element_type};
	payload.element_size_in_bits = element_size_bits;
	payload.array = array;
	payload.index = index;
	payload.value = value;
	payload.member_offset = member_offset;
	payload.base_holds_address = base_holds_address;

	ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(payload), token));
}

// Emit MemberStore instruction
void AstToIr::emitMemberStore(const TypedValue& value,
							  std::variant<StringHandle, TempVar, LocalVarId> object,
							  StringHandle member_name, int offset,
							  CVReferenceQualifier ref_qualifier,
							  bool is_pointer_to_member,
							  const Token& token,
							  std::optional<size_t> bitfield_width,
							  size_t bitfield_bit_offset) {
	MemberStoreOp member_store;
	member_store.value = value;
	member_store.object = object;
	member_store.member_name = member_name;
	member_store.offset = offset;
	member_store.struct_type_info = nullptr;
	member_store.ref_qualifier = ref_qualifier;
	member_store.vtable_symbol = StringHandle();
	member_store.is_pointer_to_member = is_pointer_to_member;
	member_store.bitfield_width = bitfield_width;
	member_store.bitfield_bit_offset = bitfield_bit_offset;

	ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
}

// Emit DereferenceStore instruction
void AstToIr::emitDereferenceStore(const TypedValue& value, TypeCategory pointee_type, [[maybe_unused]] int pointee_size_bits,
								   std::variant<StringHandle, TempVar, LocalVarId> pointer,
								   const Token& token) {
	DereferenceStoreOp store_op;
	store_op.value = value;

	// Populate pointer TypedValue
	store_op.pointer.setType(pointee_type);
	store_op.pointer.type_index = TypeIndex{0, pointee_type};
	store_op.pointer.size_in_bits = SizeInBits{64};	// Pointer is always 64 bits
	store_op.pointer.pointer_depth = PointerDepth{1};  // Single pointer dereference
	// Convert std::variant<StringHandle, TempVar, LocalVarId> to IrValue
	if (const auto* string = std::get_if<StringHandle>(&pointer)) {
		store_op.pointer.value = *string;
	} else if (const auto* local_id = std::get_if<LocalVarId>(&pointer)) {
		store_op.pointer.value = *local_id;
	} else {
		store_op.pointer.value = std::get<TempVar>(pointer);
	}

	ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_op), token));
}

const DeclarationNode& AstToIr::requireDeclarationNode(const ASTNode& node, std::string_view context) const {
	try {
		return node.as<DeclarationNode>();
	} catch (...) {
		FLASH_LOG(Codegen, Error, "BAD DeclarationNode cast in ", context,
				  ": type_name=", node.type_name(),
				  " has_value=", node.has_value());
		throw;
	}
}

// Helper to get the size of a type in bytes
// Reuses the same logic as sizeof() operator
// Used for pointer arithmetic (++/-- operators need sizeof(pointee_type))
size_t AstToIr::getSizeInBytes(TypeIndex type_index, int size_in_bits) const {
	const TypeCategory type = type_index.category();
	// Use IrType to catch both TypeCategory::Struct and TypeCategory::UserDefined (which maps
	// to IrType::Struct) so that typedef-to-struct aliases use the struct-layout
	// path and get total_size instead of falling through to the scalar path.
	if (isIrStructType(toIrType(type))) {
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
				return toSizeT(struct_info->sizeInBytes());
			}
		}
		// TypeCategory::Struct must always have a valid StructInfo; reaching here for
		// a genuine Struct is a compiler bug.  TypeCategory::UserDefined may be a
		// typedef to a primitive, so fall through to the generic path.
		assert(type != TypeCategory::Struct && "TypeCategory::Struct without valid StructInfo is a compiler bug");
	}
	// Non-struct path: size the runtime value representation for a non-pointer.
	return static_cast<size_t>(getRuntimeValueSizeBits(type_index, size_in_bits, PointerDepth{}) / 8);
}

int AstToIr::getPointerElementSize(TypeIndex type_index, int pointer_depth) const {
	if (pointer_depth > 1) {
		return 8;
	}
	int size = static_cast<int>(getSizeInBytes(type_index, get_type_size_bits(type_index.category())));
	return size != 0 ? size : 1;
}

TypeCategory AstToIr::getRuntimeValueType(TypeIndex semantic_type_index, PointerDepth pointer_depth) const {
	const TypeCategory semantic_type = semantic_type_index.category();
	if (pointer_depth.is_pointer()) {
		return semantic_type;
	}

	const CanonicalTypeAlias canonical_type = canonicalize_type_alias(semantic_type_index);
	const TypeIndex runtime_type_index = canonical_type.resolvedTypeIndex();
	const TypeCategory lowered_cat = canonical_type.typeEnum();

	if (lowered_cat == TypeCategory::Enum) {
		if (const TypeInfo* ti = tryGetTypeInfo(runtime_type_index)) {
			if (const EnumTypeInfo* enum_info = ti->getEnumInfo()) {
				return enum_info->underlying_type;
			}
		}
	}

	return lowered_cat;
}

int AstToIr::getRuntimeValueSizeBits(TypeIndex type_index, int semantic_size_bits, PointerDepth pointer_depth) const {
	if (pointer_depth.is_pointer()) {
		return semantic_size_bits;
	}

	const CanonicalTypeAlias canonical_type = canonicalize_type_alias(type_index);
	const TypeIndex runtime_type_index = canonical_type.resolvedTypeIndex();
	const TypeCategory lowered_cat = canonical_type.typeEnum();
	const TypeCategory semantic_cat = type_index.category();
	if (isIrStructType(toIrType(lowered_cat))) {
		const TypeInfo* type_info = tryGetTypeInfo(runtime_type_index);
		const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
		if (!struct_info || !struct_info->hasCompleteObjectLayout()) {
			std::string_view type_name = type_info ? StringTable::getStringView(type_info->name()) : "<unknown>";
			throw InternalError(std::string(StringBuilder()
				.append("Runtime aggregate value requires complete canonical layout metadata for '")
				.append(type_name)
				.append("'")
				.commit()));
		}
		return struct_info->sizeInBits().value;
	}

	if (lowered_cat == TypeCategory::Enum) {
		if (const TypeInfo* ti = tryGetTypeInfo(runtime_type_index)) {
			if (const EnumTypeInfo* enum_info = ti->getEnumInfo()) {
				return enum_info->sizeInBits().value;
			}
			// Forward-declared enums / aliases may only have fallback_size_bits_.
			if (ti->hasStoredSize()) {
				return ti->sizeInBits().value;
			}
		}
	}

	if (semantic_cat == TypeCategory::UserDefined) {
		if (const TypeInfo* ti = tryGetTypeInfo(type_index)) {
			if (ti->hasStoredSize()) {
				return ti->sizeInBits().value;
			}
		}
	}

	return semantic_size_bits;
}

std::optional<ExprResult> AstToIr::tryMakeEnumeratorConstantExpr(const TypeSpecifierNode& type_node, StringHandle identifier_handle) const {
	if (type_node.category() != TypeCategory::Enum || type_node.is_reference() || type_node.runtime_pointer_depth() > 0) {
		return std::nullopt;
	}

	if (!tryGetTypeInfo(type_node.type_index())) {
		return std::nullopt;
	}

	const EnumTypeInfo* enum_info = getTypeInfo(type_node.type_index()).getEnumInfo();
	if (!enum_info) {
		return std::nullopt;
	}

	return tryMakeEnumeratorConstantExpr(*enum_info, identifier_handle);
}

std::optional<ExprResult> AstToIr::tryMakeEnumeratorConstantExpr(const EnumTypeInfo& enum_info, StringHandle identifier_handle) const {
	const Enumerator* enumerator = enum_info.findEnumerator(identifier_handle);
	if (!enumerator) {
		return std::nullopt;
	}

	return makeExprResult(nativeTypeIndex(enum_info.underlying_type), enum_info.underlying_size, static_cast<unsigned long long>(enumerator->value), PointerDepth{}, ValueStorage::ContainsData);
}

// ── inline private helpers (IrGenerator_Lambdas.cpp) ──
/// Unified symbol lookup: searches local scope first, then falls back to global scope
std::optional<ASTNode> AstToIr::lookupSymbol(StringHandle handle) const {
	auto symbol = symbol_table.lookup(handle);
	if (!symbol.has_value() && global_symbol_table_) {
		symbol = global_symbol_table_->lookup(handle);
	}
	return symbol;
}

std::optional<ASTNode> AstToIr::lookupSymbol(std::string_view name) const {
	auto symbol = symbol_table.lookup(name);
	if (!symbol.has_value() && global_symbol_table_) {
		symbol = global_symbol_table_->lookup(name);
	}
	return symbol;
}

/// Emit an AddressOf IR instruction and return the result TempVar holding the address.
TempVar AstToIr::emitAddressOf(TypeCategory type, int size_in_bits, IrValue source, Token token) {
	TempVar addr_var = var_counter.next();
	AddressOfOp addr_op;
	addr_op.result = addr_var;
	addr_op.operand.setType(type);
	addr_op.operand.size_in_bits = SizeInBits{size_in_bits};
	addr_op.operand.pointer_depth = PointerDepth{};
	addr_op.operand.value = source;
	ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), token));
	return addr_var;
}

/// Emit a Dereference IR instruction and return the result TempVar holding the loaded value.
TempVar AstToIr::emitDereference(TypeCategory pointee_type, int pointer_size_bits, int pointer_depth, IrValue pointer_value, Token token) {
	TempVar result_var = var_counter.next();
	DereferenceOp deref_op;
	deref_op.result = result_var;
	deref_op.pointer.setType(pointee_type);
	deref_op.pointer.type_index = TypeIndex{0, pointee_type};
	deref_op.pointer.size_in_bits = SizeInBits{static_cast<int>(pointer_size_bits)};
	deref_op.pointer.pointer_depth = PointerDepth{pointer_depth};
	deref_op.pointer.value = pointer_value;
	ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(deref_op), token));
	return result_var;
}

// ============================================================================
// Return IR helper
// ============================================================================
void AstToIr::emitReturn(
	IrValue return_value,
	TypeIndex return_type_index,
	int return_size,
	const Token& token,
	ValueStorage return_storage) {
	// Normalize ULL immediates to the declared return type width and signedness.
	// This ensures the ReturnOp carries a consistently-typed value rather than an
	// overwide carrier (e.g. int(-1) sign-extended to 0xFFFFFFFFFFFFFFFF for a char32_t return).
	// Doing this at IR generation time keeps the codegen backend free of semantic concerns.
	if (auto* ull_val = std::get_if<unsigned long long>(&return_value)) {
		*ull_val = normalizeIntegralImmediateValue(*ull_val, return_type_index.category(), return_size);
	}
	ReturnOp ret_op;
	ret_op.return_value = return_value;
	ret_op.return_type_index = return_type_index;
	ret_op.return_size = return_size;
	ret_op.return_storage = return_storage;
	ret_op.reuses_return_slot = emit_return_slot_return_;
	emit_return_slot_return_ = false;
	ir_.addInstruction(IrInstruction(IrOpcode::Return, std::move(ret_op), token));
}
