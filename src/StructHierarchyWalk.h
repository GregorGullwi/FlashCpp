#pragma once

#include <cstdint>

#include "AstNodeTypes_DeclNodes.h"
#include "InlineVector.h"
#include "StructInfoSet.h"

enum class StructWalkAction : uint8_t {
	Continue,
	Stop,
	SkipSubtree,
};

enum class StructWalkOutcome : uint8_t {
	Completed,
	Stopped,
	InvalidChild,
};

enum class StructWalkFlags : uint16_t {
	None = 0,
	FollowMembers = 1u << 0,
	SkipInvalidChildren = 1u << 1,
	ManualChildEdges = 1u << 2,
	FollowDeferredBases = 1u << 3,
};

enum class StructWalkOrder : uint8_t {
	MembersFirst = 0,
	DeclarationPreOrder = 1,
};

// The edge that reached the node currently being visited. Kept alongside the
// pending worklist so consumers can distinguish a base subobject from a data
// member without changing the two-argument visitor signature used elsewhere.
enum class StructWalkEdge : uint8_t {
	Root,
	Base,
	Member,
};

constexpr StructWalkFlags operator|(StructWalkFlags lhs, StructWalkFlags rhs) {
	return static_cast<StructWalkFlags>(static_cast<uint16_t>(lhs) | static_cast<uint16_t>(rhs));
}

constexpr bool hasStructWalkFlag(StructWalkFlags flags, StructWalkFlags flag) {
	return (static_cast<uint16_t>(flags) & static_cast<uint16_t>(flag)) != 0;
}

struct StructWalkOptions {
	StructWalkFlags flags;
	StructWalkOrder order;
};

inline const StructTypeInfo* structInfoFromWalkTypeIndex(TypeIndex type_index) {
	const TypeInfo* type_info = tryGetTypeInfo(type_index);
	return type_info == nullptr ? nullptr : type_info->getStructInfo();
}

inline bool structHasDeferredBase(const StructTypeInfo& info) {
	for (const BaseClassSpecifier& base : info.base_classes) {
		if (base.is_deferred) {
			return true;
		}
	}
	return false;
}

// The visited set keys on resolved StructTypeInfo* identity.
class StructWalkQueue {
public:
	StructWalkQueue(TemplateVector<const StructTypeInfo*, 8>& pending, TemplateVector<StructWalkEdge, 8>& edges, StructWalkFlags flags)
		: pending_(pending), edges_(edges), flags_(flags) {}

	bool enqueue(const StructTypeInfo* info, StructWalkEdge edge = StructWalkEdge::Member) {
		if (info == nullptr) {
			if (hasStructWalkFlag(flags_, StructWalkFlags::SkipInvalidChildren)) {
				return true;
			}
			invalid_child_ = true;
			return false;
		}
		pending_.push_back(info);
		edges_.push_back(edge);
		return true;
	}

	bool enqueue(TypeIndex type_index, StructWalkEdge edge = StructWalkEdge::Member) {
		return enqueue(structInfoFromWalkTypeIndex(type_index), edge);
	}

	bool invalid() const {
		return invalid_child_;
	}

	bool current_via_base() const {
		return current_edge_ == StructWalkEdge::Base;
	}

	void set_current_edge(StructWalkEdge edge) {
		current_edge_ = edge;
	}

private:
	TemplateVector<const StructTypeInfo*, 8>& pending_;
	TemplateVector<StructWalkEdge, 8>& edges_;
	StructWalkFlags flags_;
	bool invalid_child_ = false;
	StructWalkEdge current_edge_ = StructWalkEdge::Root;
};

template <typename Visitor>
StructWalkOutcome walkStructSubobjects(const StructTypeInfo* root, StructWalkOptions options, Visitor&& visitor) {
	if (root == nullptr) {
		return StructWalkOutcome::InvalidChild;
	}
	TemplateVector<const StructTypeInfo*, 8> pending;
	TemplateVector<StructWalkEdge, 8> edges;
	StructInfoSet visited;
	StructWalkQueue queue(pending, edges, options.flags);
	if (!queue.enqueue(root, StructWalkEdge::Root)) {
		return StructWalkOutcome::InvalidChild;
	}
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		const StructWalkEdge edge = edges.back();
		pending.pop_back();
		edges.pop_back();
		if (current == nullptr) {
			if (hasStructWalkFlag(options.flags, StructWalkFlags::SkipInvalidChildren)) {
				continue;
			}
			return StructWalkOutcome::InvalidChild;
		}
		if (!visited.insert(current)) {
			continue;
		}
		queue.set_current_edge(edge);
		const StructWalkAction action = visitor(*current, queue);
		if (queue.invalid()) {
			return StructWalkOutcome::InvalidChild;
		}
		if (action == StructWalkAction::Stop) {
			return StructWalkOutcome::Stopped;
		}
		if (action == StructWalkAction::SkipSubtree ||
			hasStructWalkFlag(options.flags, StructWalkFlags::ManualChildEdges)) {
			continue;
		}
		auto enqueueBase = [&](const BaseClassSpecifier& base) -> bool {
			if (base.is_deferred && !hasStructWalkFlag(options.flags, StructWalkFlags::FollowDeferredBases)) {
				return true;
			}
			return queue.enqueue(base.type_index, StructWalkEdge::Base);
		};
		auto enqueueMember = [&](const StructMember& member) -> bool {
			if (member.pointer_depth > 0 || member.is_reference() || !is_struct_type(member.type_index.category())) {
				return true;
			}
			return queue.enqueue(member.type_index, StructWalkEdge::Member);
		};
		const bool follow_members = hasStructWalkFlag(options.flags, StructWalkFlags::FollowMembers);
		if (options.order == StructWalkOrder::DeclarationPreOrder) {
			// Push members first in reverse so bases end up on top and are expanded depth-first in declaration order.
			if (follow_members) {
				for (auto member_it = current->members.rbegin(); member_it != current->members.rend(); ++member_it) {
					if (!enqueueMember(*member_it)) {
						return StructWalkOutcome::InvalidChild;
					}
				}
			}
			for (auto base_it = current->base_classes.rbegin(); base_it != current->base_classes.rend(); ++base_it) {
				if (!enqueueBase(*base_it)) {
					return StructWalkOutcome::InvalidChild;
				}
			}
			continue;
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (!enqueueBase(base)) {
				return StructWalkOutcome::InvalidChild;
			}
		}
		if (follow_members) {
			for (const StructMember& member : current->members) {
				if (!enqueueMember(member)) {
					return StructWalkOutcome::InvalidChild;
				}
			}
		}
	}
	return StructWalkOutcome::Completed;
}

// True when the record graph reachable through bases and struct members still
// contains an unresolved (deferred) base edge, either directly or through a base
// that itself has deferred bases. The walk stops at the first such node.
inline bool structHasReachableDeferredSubobject(const StructTypeInfo& root) {
	bool deferred = false;
	const StructWalkOptions options{
		StructWalkFlags::FollowMembers | StructWalkFlags::SkipInvalidChildren,
		StructWalkOrder::MembersFirst};
	walkStructSubobjects(&root, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		if (current.has_deferred_base_classes || structHasDeferredBase(current)) {
			deferred = true;
			return StructWalkAction::Stop;
		}
		return StructWalkAction::Continue;
	});
	return deferred;
}
