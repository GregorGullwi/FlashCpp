#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "AggregateElementCursor.h"
#include "AstNodeTypes_Stmt.h"
#include "OverloadResolution.h"

namespace AggregateInitialization {

struct ClauseRange {
	size_t begin = 0;
	size_t end = 0;

	bool empty() const {
		return begin == end;
	}
};

enum class InitializationForm : uint8_t {
	None,
	Braced,
	WholeExpression,
	BraceElided,
};

struct ElementAssignment {
	ClauseRange range;
	InitializationForm form = InitializationForm::None;
};

struct BasePartition {
	std::vector<ElementAssignment> base_elements;
	std::vector<ElementAssignment> member_elements;
	size_t member_begin = 0;
	std::optional<size_t> empty_element_clause;
	std::optional<size_t> excess_clause;
};

// All variants that share one union storage form a single activity cluster.
// Nested anonymous unions are separate groups for canonical identity, but their
// variants still overlap the enclosing group's storage, so aggregate
// initialization may activate at most one member across the whole cluster.
inline std::optional<std::pair<size_t, size_t>> unionStorageCluster(const StructTypeInfo& struct_info, size_t member_index) {
	if (member_index >= struct_info.members.size()) {
		return std::nullopt;
	}
	const StructMember& anchor = struct_info.members[member_index];
	if (!struct_info.is_union && !anchor.anonymous_union_group_index.has_value()) {
		return std::nullopt;
	}
	const auto shares_storage = [&](size_t index) {
		const StructMember& member = struct_info.members[index];
		if (struct_info.is_union) {
			return true;
		}
		return member.anonymous_union_group_index.has_value() && *member.anonymous_union_group_index == *anchor.anonymous_union_group_index;
	};
	if (!shares_storage(member_index)) {
		return std::nullopt;
	}
	size_t first = member_index;
	while (first > 0 && shares_storage(first - 1)) {
		--first;
	}
	size_t last = member_index;
	while (last + 1 < struct_info.members.size() && shares_storage(last + 1)) {
		++last;
	}
	return std::pair<size_t, size_t>{first, last};
}

// Skip a variant that cannot be activated because another member of its storage
// cluster already owns an explicit clause. Descending leaves carry the root
// member identity, so consuming until that identity changes leaves the cursor
// on the element after the whole cluster.
inline void skipUnionVariant(AggregateElements::ClauseCursor& cursor, size_t member_index) {
	for (;;) {
		const std::optional<AggregateElements::Element> element = cursor.current();
		if (!element.has_value() || !element->root_element.has_value() || element->root_element->kind != AggregateElements::RootElementKind::Member ||
			element->root_element->index != member_index) {
			return;
		}
		cursor.consumeCurrent();
	}
}

inline size_t selectUnionActiveVariant(const StructTypeInfo& struct_info, std::pair<size_t, size_t> cluster, const std::vector<ElementAssignment>& assigned) {
	for (size_t index = cluster.first; index <= cluster.second; ++index) {
		if (!assigned[index].range.empty()) {
			return index;
		}
	}
	for (size_t index = cluster.first; index <= cluster.second; ++index) {
		if (struct_info.members[index].default_initializer.has_value()) {
			return index;
		}
	}
	// An empty-list initializer value-initializes the first union variant.
	return cluster.first;
}

inline bool acceptsWholeExpression(
	const AggregateElements::Element& element,
	const TypeSpecifierNode& source_type,
	const ASTNode& clause) {
	if (!element.is_aggregate) {
		return true;
	}
	if (element.is_array) {
		return false;
	}
	// [dcl.init.aggr]/[dcl.init.list]: an aggregate has no user-provided
	// constructors, so a non-aggregate (scalar/pointer/enum) clause cannot
	// initialize the whole aggregate object; its subobjects must be filled by
	// brace elision. Aggregate-typed clauses still need the normal conversion
	// check (e.g. copy/move from the same or a derived type). Skipping only
	// the non-aggregate case avoids O(depth^2) work on deep aggregate
	// (especially inheritance) chains without changing appertainment results.
	if (element.struct_info != nullptr && !element.struct_info->hasUserDeclaredConstructor() &&
		!is_struct_type(source_type.category())) {
		return false;
	}
	const TypeSpecifierNode target_type = AggregateElements::makeTypeSpecifier(element);
	const ConversionPlan plan = buildConversionPlan(source_type, target_type, &clause);
	if (!plan.is_valid) {
		return false;
	}
	const auto implicit_selection = trySelectUserDefinedConversionOperator(source_type, target_type, false);
	const bool has_implicit_selection = implicit_selection.has_value() && implicit_selection->function != nullptr &&
		!implicit_selection->function->is_explicit();
	if (!has_implicit_selection) {
		const auto explicit_selection = trySelectUserDefinedConversionOperator(source_type, target_type, true);
		if (explicit_selection.has_value() && explicit_selection->function != nullptr &&
			explicit_selection->function->is_explicit()) {
			return false;
		}
	}
	return true;
}

struct ClauseSettlement {
	std::optional<AggregateElements::Element> element;
	bool empty_element_requires_braces = false;
};

template <typename AppertainsWhole>
ClauseSettlement settleClause(
	AggregateElements::ClauseCursor& cursor,
	bool is_braced,
	AppertainsWhole&& appertains_whole) {
	for (;;) {
		std::optional<AggregateElements::Element> element = cursor.current();
		if (!element.has_value()) {
			return {};
		}
		const bool appertains = is_braced || !element->is_aggregate || appertains_whole(*element);
		if (!appertains) {
			if (element->is_aggregate && !element->has_elements) {
				cursor.consumeCurrent();
				return ClauseSettlement{element, true};
			}
			cursor.descendCurrent();
			continue;
		}
		cursor.consumeCurrent();
		return ClauseSettlement{element, false};
	}
}

template <typename AppertainsWhole>
BasePartition partitionBases(
	const StructTypeInfo& root_struct_info,
	const InitializerListNode& init_list,
	AppertainsWhole&& appertains_whole) {
	BasePartition partition;
	partition.base_elements.resize(root_struct_info.base_classes.size());
	partition.member_elements.resize(root_struct_info.members.size());
	AggregateElements::ClauseCursor cursor(root_struct_info);
	bool member_seen = false;
	// One cluster owns exactly one active variant. A sentinel equal to the member
	// count cannot collide with a real index, so no extra per-cluster storage is
	// needed: every variant of a chosen cluster records the same owner index.
	const size_t no_active_variant = root_struct_info.members.size();
	std::vector<size_t> active_variant(root_struct_info.members.size(), no_active_variant);

	for (size_t clause_index = 0; clause_index < init_list.size(); ++clause_index) {
		if (init_list.is_designated(clause_index)) {
			if (!member_seen) {
				partition.member_begin = clause_index;
				member_seen = true;
			}
			const StringHandle designated_name = init_list.member_name(clause_index);
			for (size_t member_index = 0; member_index < root_struct_info.members.size(); ++member_index) {
				if (root_struct_info.members[member_index].getName() != designated_name) {
					continue;
				}
				partition.member_elements[member_index] = ElementAssignment{
					ClauseRange{clause_index, clause_index + 1},
					init_list.initializers()[clause_index].is<InitializerListNode>()
						? InitializationForm::Braced
						: InitializationForm::WholeExpression};
				break;
			}
			continue;
		}

		const ASTNode& clause = init_list.initializers()[clause_index];
		const bool is_braced = clause.is<InitializerListNode>();
		auto clause_appertains = [&](const AggregateElements::Element& element) {
			return appertains_whole(element, clause);
		};
		ClauseSettlement settlement;
		for (;;) {
			settlement = settleClause(cursor, is_braced, clause_appertains);
			if (!settlement.element.has_value()) {
				partition.excess_clause = clause_index;
				return partition;
			}
			const std::optional<AggregateElements::RootElementIdentity>& root = settlement.element->root_element;
			if (root.has_value() && root->kind == AggregateElements::RootElementKind::Member) {
				const auto cluster = unionStorageCluster(root_struct_info, root->index);
				if (cluster.has_value()) {
					const size_t owner = active_variant[root->index];
					if (owner != no_active_variant) {
						if (owner != root->index) {
							skipUnionVariant(cursor, root->index);
							continue;
						}
					} else {
						for (size_t index = cluster->first; index <= cluster->second; ++index) {
							active_variant[index] = root->index;
						}
					}
				}
			}
			break;
		}
		if (settlement.empty_element_requires_braces) {
			partition.empty_element_clause = clause_index;
			return partition;
		}

		const AggregateElements::Element& element = *settlement.element;
		InitializationForm form = InitializationForm::BraceElided;
		if (element.is_root_element) {
			form = is_braced ? InitializationForm::Braced : InitializationForm::WholeExpression;
		}
		if (element.root_element.has_value() && element.root_element->kind == AggregateElements::RootElementKind::Base) {
			ElementAssignment& assignment = partition.base_elements[element.root_element->index];
			if (assignment.range.empty()) {
				assignment = ElementAssignment{ClauseRange{clause_index, clause_index + 1}, form};
			} else {
				assignment.range.end = clause_index + 1;
			}
		} else {
			if (!member_seen) {
				partition.member_begin = clause_index;
				member_seen = true;
			}
			if (element.root_element.has_value()) {
				ElementAssignment& assignment = partition.member_elements[element.root_element->index];
				if (assignment.range.empty()) {
					assignment = ElementAssignment{ClauseRange{clause_index, clause_index + 1}, form};
				} else {
					assignment.range.end = clause_index + 1;
				}
			}
		}
	}

	if (!member_seen) {
		partition.member_begin = init_list.size();
	}
	return partition;
}

} // namespace AggregateInitialization
