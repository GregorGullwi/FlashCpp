#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <iomanip>
#include <sstream>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <cstdlib>
#include <utility>
#include <vector>

#include "AstNodeTypes.h"
#include "CanonicalShapeQueries.h"
#include "CanonicalTypeAdapter.h"
#include "FrontendContext.h"
#include "MemberFunctionLookupShared.h"
#include "LazyMemberResolver.h"
#include "StringBuilder.h"
#include "NameMangling.h"
#include "NamespaceRegistry.h"
#include "StructHierarchyWalk.h"
#include "StructInfoSet.h"
#include "TemplateExpressionEquivalence.h"
#include "TemplateEnvironment.h"
#include "Log.h"

CanonicalTypeImport importCanonicalClassTypeInfo(CanonicalTypeTable& table, const TypeInfo& type_info) {
	return importCanonicalClassSource(table, &type_info, nullptr);
}

// Helper class for cycle detection in recursive member lookup
// Uses RAII to manage the resolution stack
class RecursionGuard {
private:
	static thread_local std::unordered_set<const StructTypeInfo*> resolution_stack_;
	static thread_local int recursion_depth_;
	static constexpr int MAX_RECURSION_DEPTH = 100;

	const StructTypeInfo* type_;
	bool is_active_;

public:
	// Constructor: check for cycles and register this type
	explicit RecursionGuard(const StructTypeInfo* type)
		: type_(type), is_active_(false) {
		// Check if we're already resolving this type (cycle detection)
		if (resolution_stack_.contains(type_)) {
			return; // Cycle detected, leave is_active_ as false
		}

		// Check depth limit
		if (recursion_depth_ >= MAX_RECURSION_DEPTH) {
			return; // Depth limit exceeded, leave is_active_ as false
		}

		// Add this type to the resolution stack
		resolution_stack_.insert(type_);
		++recursion_depth_;
		is_active_ = true;
	}

	// Destructor: cleanup
	~RecursionGuard() {
		if (is_active_) {
			resolution_stack_.erase(type_);
			--recursion_depth_;
		}
	}

	// Check if this guard is active (no cycle/depth limit detected)
	bool isActive() const { return is_active_; }

	// Disable copy and move
	RecursionGuard(const RecursionGuard&) = delete;
	RecursionGuard& operator=(const RecursionGuard&) = delete;
};

// Initialize static members
thread_local std::unordered_set<const StructTypeInfo*> RecursionGuard::resolution_stack_;
thread_local int RecursionGuard::recursion_depth_ = 0;

// Global target data model - default is platform-dependent
#if defined(_WIN32) || defined(_WIN64)
TargetDataModel g_target_data_model = TargetDataModel::LLP64; // Windows: long = 32 bits
#else
TargetDataModel g_target_data_model = TargetDataModel::LP64; // Linux/Unix: long = 64 bits
#endif

namespace {

struct TypeInfoAllocatorCounters {
	size_t element_alloc_calls = 0;
	size_t element_dealloc_calls = 0;
	size_t element_allocated_bytes = 0;
	size_t element_deallocated_bytes = 0;
	size_t element_live_bytes = 0;
	size_t element_peak_live_bytes = 0;
	size_t map_alloc_calls = 0;
	size_t map_dealloc_calls = 0;
	size_t map_allocated_bytes = 0;
	size_t map_deallocated_bytes = 0;
	size_t map_live_bytes = 0;
	size_t map_peak_live_bytes = 0;
};

struct TypeInfoAllocationSnapshot {
	size_t element_alloc_calls = 0;
	size_t element_allocated_bytes = 0;
	size_t element_live_bytes = 0;
	size_t map_alloc_calls = 0;
	size_t map_allocated_bytes = 0;
	size_t map_live_bytes = 0;
};

struct TypeInfoGrowthEvent {
	const char* reason = nullptr;
	size_t size_before = 0;
	size_t size_after = 0;
	size_t alloc_calls_delta = 0;
	size_t allocated_bytes_delta = 0;
	size_t live_bytes_after = 0;
};

struct TypeNameMapRehashEvent {
	const char* reason = nullptr;
	size_t size_before = 0;
	size_t size_after = 0;
	size_t buckets_before = 0;
	size_t buckets_after = 0;
};

bool gTypeTableStatsEnabled = false;
TypeInfoAllocatorCounters gTypeInfoAllocatorCounters;
std::vector<TypeInfoGrowthEvent> gTypeInfoBlockGrowthEvents;
std::vector<TypeInfoGrowthEvent> gTypeInfoDequeMapGrowthEvents;
std::vector<TypeNameMapRehashEvent> gTypesByNameRehashEvents;
size_t gTypesByNameInsertAttempts = 0;
size_t gTypesByNameInserted = 0;
size_t gTypesByNameDuplicateInserts = 0;
size_t gTypesByNamePeakSize = 0;
size_t gTypesByNamePeakBuckets = 0;

enum class TypeInfoAllocationKind {
	ElementBlock,
	DequeMap,
};

void resetTypeTableStats() {
	gTypeInfoAllocatorCounters = {};
	gTypeInfoBlockGrowthEvents.clear();
	gTypeInfoDequeMapGrowthEvents.clear();
	gTypesByNameRehashEvents.clear();
	gTypesByNameInsertAttempts = 0;
	gTypesByNameInserted = 0;
	gTypesByNameDuplicateInserts = 0;
	gTypesByNamePeakSize = 0;
	gTypesByNamePeakBuckets = 0;
}

void noteTypeInfoAllocation(TypeInfoAllocationKind kind, size_t bytes) {
	if (!gTypeTableStatsEnabled) {
		return;
	}
	if (kind == TypeInfoAllocationKind::ElementBlock) {
		++gTypeInfoAllocatorCounters.element_alloc_calls;
		gTypeInfoAllocatorCounters.element_allocated_bytes += bytes;
		gTypeInfoAllocatorCounters.element_live_bytes += bytes;
		gTypeInfoAllocatorCounters.element_peak_live_bytes = std::max(
			gTypeInfoAllocatorCounters.element_peak_live_bytes,
			gTypeInfoAllocatorCounters.element_live_bytes);
		return;
	}
	++gTypeInfoAllocatorCounters.map_alloc_calls;
	gTypeInfoAllocatorCounters.map_allocated_bytes += bytes;
	gTypeInfoAllocatorCounters.map_live_bytes += bytes;
	gTypeInfoAllocatorCounters.map_peak_live_bytes = std::max(
		gTypeInfoAllocatorCounters.map_peak_live_bytes,
		gTypeInfoAllocatorCounters.map_live_bytes);
}

void noteTypeInfoDeallocation(TypeInfoAllocationKind kind, size_t bytes) {
	if (!gTypeTableStatsEnabled) {
		return;
	}
	if (kind == TypeInfoAllocationKind::ElementBlock) {
		++gTypeInfoAllocatorCounters.element_dealloc_calls;
		gTypeInfoAllocatorCounters.element_deallocated_bytes += bytes;
		gTypeInfoAllocatorCounters.element_live_bytes -= std::min(gTypeInfoAllocatorCounters.element_live_bytes, bytes);
		return;
	}
	++gTypeInfoAllocatorCounters.map_dealloc_calls;
	gTypeInfoAllocatorCounters.map_deallocated_bytes += bytes;
	gTypeInfoAllocatorCounters.map_live_bytes -= std::min(gTypeInfoAllocatorCounters.map_live_bytes, bytes);
}

TypeInfoAllocationSnapshot captureTypeInfoAllocationSnapshot() {
	return TypeInfoAllocationSnapshot{
		gTypeInfoAllocatorCounters.element_alloc_calls,
		gTypeInfoAllocatorCounters.element_allocated_bytes,
		gTypeInfoAllocatorCounters.element_live_bytes,
		gTypeInfoAllocatorCounters.map_alloc_calls,
		gTypeInfoAllocatorCounters.map_allocated_bytes,
		gTypeInfoAllocatorCounters.map_live_bytes,
	};
}

template <typename T>
constexpr TypeInfoAllocationKind getTypeInfoAllocationKind() {
	if constexpr (std::is_same_v<T, TypeInfo>) {
		return TypeInfoAllocationKind::ElementBlock;
	}
	return TypeInfoAllocationKind::DequeMap;
}

template <typename T>
struct TypeInfoTrackingAllocator {
	using value_type = T;

	TypeInfoTrackingAllocator() noexcept = default;

	template <typename U>
	TypeInfoTrackingAllocator(const TypeInfoTrackingAllocator<U>&) noexcept {}

	T* allocate(std::size_t n) {
		noteTypeInfoAllocation(getTypeInfoAllocationKind<T>(), n * sizeof(T));
		return std::allocator<T>{}.allocate(n);
	}

	void deallocate(T* p, std::size_t n) noexcept {
		noteTypeInfoDeallocation(getTypeInfoAllocationKind<T>(), n * sizeof(T));
		std::allocator<T>{}.deallocate(p, n);
	}

	template <typename U>
	struct rebind {
		using other = TypeInfoTrackingAllocator<U>;
	};

	using propagate_on_container_move_assignment = std::true_type;
	using is_always_equal = std::true_type;
};

template <typename T, typename U>
bool operator==(const TypeInfoTrackingAllocator<T>&, const TypeInfoTrackingAllocator<U>&) {
	return true;
}

template <typename T, typename U>
bool operator!=(const TypeInfoTrackingAllocator<T>&, const TypeInfoTrackingAllocator<U>&) {
	return false;
}

} // namespace

std::deque<TypeInfo, TypeInfoTrackingAllocator<TypeInfo>> gTypeInfo;
std::unordered_map<StringHandle, TypeInfo*, StringHash, StringEqual> gTypesByName;
std::unordered_map<TypeCategory, const TypeInfo*> gNativeTypes;

void clearLegacyTypeTablesForTesting() {
	gTypeInfo.clear();
	gTypesByName.clear();
	gNativeTypes.clear();
}

// Explicit chunk size: default ChunkSize=sizeof(T)*4 would reserve ~25k *huge* elements.
ChunkedVector<TypeInfo::DependentQualifiedNameRecord, 4> gDependentQualifiedNameRecords;
ChunkedVector<TemplateArgInfoVector, 8> gTypeInfoTemplateArgLists;
ChunkedVector<TypeInfo::InstantiationContext, 8> gInstantiationContexts;
ChunkedVector<TypeInfo::TemplateArgInfoColdPayload, 16> gTemplateArgInfoColdPayloads;

struct TypeInfoTemplateArgListInternEntry {
	uint32_t list_index = 0;
	size_t identity_hash = 0;
};

struct TypeInfoTemplateArgListInternStats {
	size_t store_calls = 0;
	size_t intern_hits = 0;
	size_t size_histogram[9] = {}; // [0]=empty skipped, [1..8]=arg counts, [8]=9+
	size_t hash_filters = 0;
	size_t equality_checks = 0;
};

constexpr size_t kTemplateArgListInternInlineBucketCount = 4;
constexpr uint32_t kTemplateArgListInternBucketChunkSize = 512;
ChunkedVector<TypeInfoTemplateArgListInternEntry, kTemplateArgListInternBucketChunkSize> gTypeInfoTemplateArgListsBySize[kTemplateArgListInternInlineBucketCount];
ChunkedVector<TypeInfoTemplateArgListInternEntry, kTemplateArgListInternBucketChunkSize> gTypeInfoTemplateArgListsBySizeOverflow;
TypeInfoTemplateArgListInternStats gTypeInfoTemplateArgListInternStats;

ChunkedVector<TypeInfoTemplateArgListInternEntry, kTemplateArgListInternBucketChunkSize>& typeInfoTemplateArgListInternBucketForSize(size_t arg_count) {
	if (arg_count >= 1 && arg_count <= kTemplateArgListInternInlineBucketCount) {
		return gTypeInfoTemplateArgListsBySize[arg_count - 1];
	}
	return gTypeInfoTemplateArgListsBySizeOverflow;
}
// StructTypeInfo is large; keep chunks small to avoid huge reserved slabs.
ChunkedVector<StructTypeInfo, 4> gStructTypeInfos;
ChunkedVector<EnumTypeInfo, 16> gEnumTypeInfos;

uint32_t storeDependentQualifiedNameRecord(TypeInfo::DependentQualifiedNameRecord record) {
	const uint32_t index = static_cast<uint32_t>(gDependentQualifiedNameRecords.size());
	gDependentQualifiedNameRecords.push_back(std::move(record));
	return index;
}

const TypeInfo::DependentQualifiedNameRecord* getDependentQualifiedNameRecord(uint32_t index) {
	if (index == TypeInfo::kNoDependentQualifiedName) {
		return nullptr;
	}
	assert(index < gDependentQualifiedNameRecords.size());
	return &gDependentQualifiedNameRecords[index];
}

size_t getDependentQualifiedNameRecordCount() {
	return gDependentQualifiedNameRecords.size();
}

bool TypeInfo::hasDependentQualifiedName() const {
	return dependent_qualified_name_index_ != kNoDependentQualifiedName;
}

const TypeInfo::DependentQualifiedNameRecord* TypeInfo::dependentQualifiedName() const {
	return getDependentQualifiedNameRecord(dependent_qualified_name_index_);
}

void TypeInfo::clearDependentQualifiedName() {
	journalLegacyTypeInfoInPlaceMutation(*this);
	dependent_qualified_name_index_ = kNoDependentQualifiedName;
}

void TypeInfo::setDependentQualifiedName(DependentQualifiedNameRecord record) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	dependent_qualified_name_index_ = storeDependentQualifiedNameRecord(std::move(record));
}

uint32_t storeTypeInfoTemplateArgs(TemplateArgInfoVector args) {
	if (args.empty()) {
		return TypeInfo::kNoTemplateArgs;
	}
	++gTypeInfoTemplateArgListInternStats.store_calls;
	const size_t arg_count = args.size();
	const size_t hist_bucket = arg_count >= 8 ? 8 : arg_count;
	++gTypeInfoTemplateArgListInternStats.size_histogram[hist_bucket];
	const std::span<const TypeInfo::TemplateArgInfo> args_span(args.data(), arg_count);
	ChunkedVector<TypeInfoTemplateArgListInternEntry, kTemplateArgListInternBucketChunkSize>& candidates =
		typeInfoTemplateArgListInternBucketForSize(arg_count);
	size_t identity_hash = 0;
	if (!candidates.empty()) {
		identity_hash = FlashCpp::hashTemplateArgInfoListIdentity(args_span);
		for (const TypeInfoTemplateArgListInternEntry& candidate : candidates) {
			if (candidate.identity_hash != identity_hash) {
				++gTypeInfoTemplateArgListInternStats.hash_filters;
				continue;
			}
			++gTypeInfoTemplateArgListInternStats.equality_checks;
			const TemplateArgInfoVector& existing_args =
				gTypeInfoTemplateArgLists[candidate.list_index];
			// Semantic equality ignores expansion provenance and the legacy builtin TypeIndex
			// projection. Storage sharing must retain both for later syntax-aware substitution.
			if (!std::equal(args.begin(), args.end(), existing_args.begin(), existing_args.end(),
				[](const auto& argument, const auto& existing) { return argument.type_index == existing.type_index && argument.is_pack == existing.is_pack; })) {
				continue;
			}
			if (FlashCpp::equalTemplateArgInfoListIdentity(
					args_span,
					std::span<const TypeInfo::TemplateArgInfo>(
						existing_args.data(), existing_args.size()))) {
				++gTypeInfoTemplateArgListInternStats.intern_hits;
				return candidate.list_index;
			}
		}
	}
	const uint32_t index = static_cast<uint32_t>(gTypeInfoTemplateArgLists.size());
	gTypeInfoTemplateArgLists.push_back(std::move(args));
	if (identity_hash == 0) {
		const TemplateArgInfoVector& stored_args = gTypeInfoTemplateArgLists[index];
		identity_hash = FlashCpp::hashTemplateArgInfoListIdentity(
			std::span<const TypeInfo::TemplateArgInfo>(stored_args.data(), stored_args.size()));
	}
	candidates.push_back(TypeInfoTemplateArgListInternEntry{index, identity_hash});
	return index;
}

const TemplateArgInfoVector& getTypeInfoTemplateArgs(uint32_t index) {
	static const TemplateArgInfoVector empty_args;
	if (index == TypeInfo::kNoTemplateArgs) {
		return empty_args;
	}
	assert(index < gTypeInfoTemplateArgLists.size());
	return gTypeInfoTemplateArgLists[index];
}

size_t getTypeInfoTemplateArgsCount() {
	return gTypeInfoTemplateArgLists.size();
}

uint32_t storeTemplateArgInfoColdPayload(TypeInfo::TemplateArgInfoColdPayload payload) {
	if (!payload.function_signature.has_value() && !payload.dependent_expr.has_value() &&
		!payload.template_owner_specialization) {
		return TypeInfo::TemplateArgInfo::kNoColdPayload;
	}
	const uint32_t index = static_cast<uint32_t>(gTemplateArgInfoColdPayloads.size());
	gTemplateArgInfoColdPayloads.push_back(std::move(payload));
	return index;
}

const TypeInfo::TemplateArgInfoColdPayload* getTemplateArgInfoColdPayload(uint32_t index) {
	if (index == TypeInfo::TemplateArgInfo::kNoColdPayload) {
		return nullptr;
	}
	assert(index < gTemplateArgInfoColdPayloads.size());
	return &gTemplateArgInfoColdPayloads[index];
}

TypeInfo::TemplateArgInfoColdPayload* getTemplateArgInfoColdPayloadMut(uint32_t index) {
	if (index == TypeInfo::TemplateArgInfo::kNoColdPayload) {
		return nullptr;
	}
	assert(index < gTemplateArgInfoColdPayloads.size());
	return &gTemplateArgInfoColdPayloads[index];
}

uint32_t cloneTemplateArgInfoColdPayload(uint32_t index) {
	if (index == TypeInfo::TemplateArgInfo::kNoColdPayload) {
		return TypeInfo::TemplateArgInfo::kNoColdPayload;
	}
	return storeTemplateArgInfoColdPayload(*getTemplateArgInfoColdPayload(index));
}

size_t getTemplateArgInfoColdPayloadCount() {
	return gTemplateArgInfoColdPayloads.size();
}

namespace {

const std::optional<FunctionSignature> kEmptyFunctionSignature;
const std::optional<ASTNode> kEmptyDependentExpr;

TypeInfo::TemplateArgInfoColdPayload& ensureTemplateArgInfoColdPayload(uint32_t& index) {
	if (index == TypeInfo::TemplateArgInfo::kNoColdPayload) {
		index = static_cast<uint32_t>(gTemplateArgInfoColdPayloads.size());
		gTemplateArgInfoColdPayloads.push_back({});
	}
	return *getTemplateArgInfoColdPayloadMut(index);
}

void copyTemplateArgInfoScalarFields(TypeInfo::TemplateArgInfo& dst, const TypeInfo::TemplateArgInfo& src) {
	dst.type_index = src.type_index;
	dst.pointer_cv_qualifiers = src.pointer_cv_qualifiers;
	dst.pointer_depth = src.pointer_depth;
	dst.cv_qualifier = src.cv_qualifier;
	dst.ref_qualifier = src.ref_qualifier;
	dst.value = src.value;
	dst.is_value = src.is_value;
	dst.is_pack = src.is_pack;
	dst.is_array = src.is_array;
	dst.pointee_array_declarator = src.pointee_array_declarator;
	dst.has_unsized_outer_array_dimension = src.has_unsized_outer_array_dimension;
	dst.array_dimensions = src.array_dimensions;
	dst.array_dimension_parameter_names = src.array_dimension_parameter_names;
	dst.ordered_declarator = src.ordered_declarator;
	dst.dependent_name = src.dependent_name;
	dst.is_template_template_arg = src.is_template_template_arg;
	dst.template_name = src.template_name;
	dst.template_decl_id = src.template_decl_id;
	dst.member_pointer_kind = src.member_pointer_kind;
	dst.member_class_name = src.member_class_name;
	dst.injected_class_declaration = src.injected_class_declaration;
	dst.nttp_kind = src.nttp_kind;
	dst.class_value_binding = src.class_value_binding;
	dst.nttp_entity_name = src.nttp_entity_name;
	dst.nttp_object_target = src.nttp_object_target;
	dst.nttp_address_source = src.nttp_address_source;
	dst.nttp_member_name = src.nttp_member_name;
	dst.nttp_pointer_offset = src.nttp_pointer_offset;
	dst.structural_value = src.structural_value;
	dst.nttp_expr = src.nttp_expr;
}

} // namespace

TypeInfo::TemplateArgInfo::TemplateArgInfo()
	: type_index(),
	  pointer_depth(0),
	  cv_qualifier(CVQualifier::None),
	  ref_qualifier(ReferenceQualifier::None),
	  value(int64_t{0}),
	  is_value(false),
	  is_pack(false),
	  is_array(false),
	  pointee_array_declarator(false),
	  is_template_template_arg(false),
	  member_pointer_kind(MemberPointerKind::None),
	  member_class_name(),
	  injected_class_declaration(nullptr),
	  nttp_pointer_offset(0) {}

TypeInfo::TemplateArgInfo::TemplateArgInfo(const TemplateArgInfo& other)
	: type_index(other.type_index),
	  pointer_cv_qualifiers(other.pointer_cv_qualifiers),
	  pointer_depth(other.pointer_depth),
	  cv_qualifier(other.cv_qualifier),
	  ref_qualifier(other.ref_qualifier),
	  value(other.value),
	  is_value(other.is_value),
	  is_pack(other.is_pack),
	  is_array(other.is_array),
	  pointee_array_declarator(other.pointee_array_declarator),
	  has_unsized_outer_array_dimension(other.has_unsized_outer_array_dimension),
	  nttp_kind(other.nttp_kind),
	  array_dimensions(other.array_dimensions),
	  array_dimension_parameter_names(other.array_dimension_parameter_names),
	  ordered_declarator(other.ordered_declarator),
	  dependent_name(other.dependent_name),
	  is_template_template_arg(other.is_template_template_arg),
	  template_name(other.template_name),
	  template_decl_id(other.template_decl_id),
	  member_pointer_kind(other.member_pointer_kind),
	  member_class_name(other.member_class_name),
	  injected_class_declaration(other.injected_class_declaration),
	  class_value_binding(other.class_value_binding),
	  nttp_entity_name(other.nttp_entity_name),
	  nttp_object_target(other.nttp_object_target),
	  nttp_address_source(other.nttp_address_source),
	  nttp_member_name(other.nttp_member_name),
	  nttp_pointer_offset(other.nttp_pointer_offset),
	  structural_value(other.structural_value),
	  nttp_expr(other.nttp_expr),
	  cold_payload_index_(cloneTemplateArgInfoColdPayload(other.cold_payload_index_)) {}

TypeInfo::TemplateArgInfo::TemplateArgInfo(TemplateArgInfo&& other) noexcept
	: type_index(other.type_index),
	  pointer_cv_qualifiers(std::move(other.pointer_cv_qualifiers)),
	  pointer_depth(other.pointer_depth),
	  cv_qualifier(other.cv_qualifier),
	  ref_qualifier(other.ref_qualifier),
	  value(std::move(other.value)),
	  is_value(other.is_value),
	  is_pack(other.is_pack),
	  is_array(other.is_array),
	  pointee_array_declarator(other.pointee_array_declarator),
	  has_unsized_outer_array_dimension(other.has_unsized_outer_array_dimension),
	  nttp_kind(other.nttp_kind),
	  array_dimensions(std::move(other.array_dimensions)),
	  array_dimension_parameter_names(std::move(other.array_dimension_parameter_names)),
	  ordered_declarator(std::move(other.ordered_declarator)),
	  dependent_name(other.dependent_name),
	  is_template_template_arg(other.is_template_template_arg),
	  template_name(other.template_name),
	  template_decl_id(other.template_decl_id),
	  member_pointer_kind(other.member_pointer_kind),
	  member_class_name(other.member_class_name),
	  injected_class_declaration(other.injected_class_declaration),
	  class_value_binding(other.class_value_binding),
	  nttp_entity_name(other.nttp_entity_name),
	  nttp_object_target(other.nttp_object_target),
	  nttp_address_source(other.nttp_address_source),
	  nttp_member_name(other.nttp_member_name),
	  nttp_pointer_offset(other.nttp_pointer_offset),
	  structural_value(std::move(other.structural_value)),
	  nttp_expr(other.nttp_expr),
	  cold_payload_index_(other.cold_payload_index_) {
	other.cold_payload_index_ = kNoColdPayload;
}

TypeInfo::TemplateArgInfo& TypeInfo::TemplateArgInfo::operator=(const TemplateArgInfo& other) {
	if (this != &other) {
		copyTemplateArgInfoScalarFields(*this, other);
		cold_payload_index_ = cloneTemplateArgInfoColdPayload(other.cold_payload_index_);
	}
	return *this;
}

TypeInfo::TemplateArgInfo& TypeInfo::TemplateArgInfo::operator=(TemplateArgInfo&& other) noexcept {
	if (this != &other) {
		copyTemplateArgInfoScalarFields(*this, other);
		cold_payload_index_ = other.cold_payload_index_;
		other.cold_payload_index_ = kNoColdPayload;
	}
	return *this;
}

const std::optional<FunctionSignature>& TypeInfo::TemplateArgInfo::function_signature() const {
	if (const TypeInfo::TemplateArgInfoColdPayload* payload = getTemplateArgInfoColdPayload(cold_payload_index_)) {
		return payload->function_signature;
	}
	return kEmptyFunctionSignature;
}

std::optional<FunctionSignature>& TypeInfo::TemplateArgInfo::function_signature() {
	return ensureTemplateArgInfoColdPayload(cold_payload_index_).function_signature;
}

const std::optional<ASTNode>& TypeInfo::TemplateArgInfo::dependent_expr() const {
	if (const TypeInfo::TemplateArgInfoColdPayload* payload = getTemplateArgInfoColdPayload(cold_payload_index_)) {
		return payload->dependent_expr;
	}
	return kEmptyDependentExpr;
}

std::optional<ASTNode>& TypeInfo::TemplateArgInfo::dependent_expr() {
	return ensureTemplateArgInfoColdPayload(cold_payload_index_).dependent_expr;
}

TypeId TypeInfo::TemplateArgInfo::template_owner_specialization() const {
	if (const TypeInfo::TemplateArgInfoColdPayload* payload = getTemplateArgInfoColdPayload(cold_payload_index_)) {
		return payload->template_owner_specialization;
	}
	return TypeId{};
}

void TypeInfo::TemplateArgInfo::set_template_owner_specialization(TypeId type) {
	ensureTemplateArgInfoColdPayload(cold_payload_index_).template_owner_specialization = type;
}

void TypeInfo::TemplateArgInfo::resetColdPayload() {
	cold_payload_index_ = kNoColdPayload;
}

uint32_t storeInstantiationContext(TypeInfo::InstantiationContext ctx) {
	const uint32_t index = static_cast<uint32_t>(gInstantiationContexts.size());
	gInstantiationContexts.push_back(std::move(ctx));
	return index;
}

const TypeInfo::InstantiationContext* getInstantiationContext(uint32_t index) {
	if (index == TypeInfo::kNoInstantiationContext) {
		return nullptr;
	}
	assert(index < gInstantiationContexts.size());
	return &gInstantiationContexts[index];
}

TypeInfo::InstantiationContext* getInstantiationContextMut(uint32_t index) {
	if (index == TypeInfo::kNoInstantiationContext) {
		return nullptr;
	}
	assert(index < gInstantiationContexts.size());
	return &gInstantiationContexts[index];
}

size_t getInstantiationContextCount() {
	return gInstantiationContexts.size();
}

size_t getStructTypeInfoCount() {
	return gStructTypeInfos.size();
}

size_t getEnumTypeInfoCount() {
	return gEnumTypeInfos.size();
}

const TypeInfo::InstantiationContext* TypeInfo::instantiationContext() const {
	return getInstantiationContext(instantiation_context_index_);
}

const TemplateArgInfoVector& TypeInfo::InstantiationContext::param_args() const {
	return getTypeInfoTemplateArgs(param_args_index);
}

const TemplateArgInfoVector& TypeInfo::templateArgs() const {
	return getTypeInfoTemplateArgs(template_args_index_);
}

void TypeInfo::clearTemplateArgs() {
	journalLegacyTypeInfoInPlaceMutation(*this);
	template_args_index_ = kNoTemplateArgs;
}

void TypeInfo::setTemplateInstantiationInfo(QualifiedIdentifier base_template,
											TemplateArgInfoVector args,
											TemplateDeclId published_primary) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	base_template_ = base_template;
	template_args_index_ = storeTypeInfoTemplateArgs(std::move(args));
	// Every instantiation row decides its published primary at the stamp site.
	// A site that cannot resolve one passes an empty id and the row stays
	// unpublishable; a later stamp with a resolved primary fills it in. Keeping
	// an earlier id when the new one is empty avoids losing a publication when
	// a dependent placeholder is restamped with the same resolved primary.
	if (published_primary) {
		published_class_primary_ = published_primary;
	}
}

template <typename... Args>
TypeInfo& emplaceTypeInfoTracked(const char* reason, Args&&... args) {
	if (!gTypeTableStatsEnabled) {
		return gTypeInfo.emplace_back(std::forward<Args>(args)...);
	}

	size_t size_before = gTypeInfo.size();
	TypeInfoAllocationSnapshot before = captureTypeInfoAllocationSnapshot();
	auto& type_info = gTypeInfo.emplace_back(std::forward<Args>(args)...);
	TypeInfoAllocationSnapshot after = captureTypeInfoAllocationSnapshot();

	size_t element_alloc_calls_delta = after.element_alloc_calls - before.element_alloc_calls;
	size_t element_bytes_delta = after.element_allocated_bytes - before.element_allocated_bytes;
	if (element_alloc_calls_delta > 0) {
		gTypeInfoBlockGrowthEvents.push_back(TypeInfoGrowthEvent{
			reason,
			size_before,
			gTypeInfo.size(),
			element_alloc_calls_delta,
			element_bytes_delta,
			after.element_live_bytes,
		});
	}

	size_t map_alloc_calls_delta = after.map_alloc_calls - before.map_alloc_calls;
	size_t map_bytes_delta = after.map_allocated_bytes - before.map_allocated_bytes;
	if (map_alloc_calls_delta > 0) {
		gTypeInfoDequeMapGrowthEvents.push_back(TypeInfoGrowthEvent{
			reason,
			size_before,
			gTypeInfo.size(),
			map_alloc_calls_delta,
			map_bytes_delta,
			after.map_live_bytes,
		});
		FLASH_LOG(General, Info, "[TypeTableGrowth] gTypeInfo deque-map expanded: reason=", reason,
			", size=", size_before, "->", gTypeInfo.size(),
			", alloc_calls+=", map_alloc_calls_delta,
			", bytes+=", map_bytes_delta,
			", live_map_bytes=", after.map_live_bytes);
	}

	return type_info;
}

bool emplaceTypeNameTracked(const char* reason, StringHandle name, TypeInfo* type_info) {
	if (!gTypeTableStatsEnabled) {
		return gTypesByName.emplace(name, type_info).second;
	}

	++gTypesByNameInsertAttempts;
	size_t size_before = gTypesByName.size();
	size_t buckets_before = gTypesByName.bucket_count();
	bool inserted = gTypesByName.emplace(name, type_info).second;
	if (inserted) {
		++gTypesByNameInserted;
	} else {
		++gTypesByNameDuplicateInserts;
	}
	size_t size_after = gTypesByName.size();
	size_t buckets_after = gTypesByName.bucket_count();
	gTypesByNamePeakSize = std::max(gTypesByNamePeakSize, size_after);
	gTypesByNamePeakBuckets = std::max(gTypesByNamePeakBuckets, buckets_after);
	if (buckets_after != buckets_before) {
		gTypesByNameRehashEvents.push_back(TypeNameMapRehashEvent{
			reason,
			size_before,
			size_after,
			buckets_before,
			buckets_after,
		});
		FLASH_LOG(General, Info, "[TypeTableGrowth] gTypesByName rehash: reason=", reason,
			", size=", size_before, "->", size_after,
			", buckets=", buckets_before, "->", buckets_after);
	}
	return inserted;
}

TypeCreationResult add_user_type(StringHandle name, int type_size_in_bits, NamespaceHandle ns) {
	TypeIndex idx{gTypeInfo.size(), TypeCategory::UserDefined};
	auto& type_info = emplaceTypeInfoTracked("add_user_type", std::move(name), idx, type_size_in_bits);
	type_info.setNamespaceHandle(ns);
	emplaceTypeNameTracked("add_user_type", type_info.name(), &type_info);
	return TypeCreationResult{type_info, idx};
}

TypeCreationResult add_struct_type(StringHandle name, NamespaceHandle ns) {
	// Only the declaration's registered name can reuse its identity. An unqualified
	// lookup alias for another scope must not make a new class overwrite that class.
	auto existing_it = gTypesByName.find(name);
	if (existing_it != gTypesByName.end() && existing_it->second->name() == name) {
		TypeInfo& existing = *existing_it->second;
		journalLegacyTypeInfoInPlaceMutation(existing);
		// Upgrade an incomplete class-template placeholder registered under the
		// final instantiation name into a Struct identity so layout completion
		// can attach StructTypeInfo in place (C++20 [temp.inst]).
		if (existing.needsClassTemplateLayoutCompletion()) {
			TypeIndex struct_idx{existing.registeredTypeIndex().index(), TypeCategory::Struct};
			existing.type_index_ = struct_idx;
			existing.registered_type_index_ = struct_idx;
			existing.is_incomplete_instantiation_ = false;
			existing.placeholder_kind_ = DependentPlaceholderKind::None;
			if (!existing.namespaceHandle().isValid()) {
				existing.setNamespaceHandle(ns);
			}
			return TypeCreationResult{existing, struct_idx};
		}
		// Type already exists - return the existing one
		// This handles the case where we have a forward declaration followed by a full definition
		// Update namespace if not yet explicitly set (forward declaration may not have had context).
		// We check !isValid() (INVALID_HANDLE) which means "not yet assigned", as opposed to
		// isGlobal() which is a legitimate namespace (index 0) for types at file scope.
		if (!existing.namespaceHandle().isValid()) {
			existing.setNamespaceHandle(ns);
		}
		return TypeCreationResult{existing, existing.type_index_};
	}

	TypeIndex idx{gTypeInfo.size(), TypeCategory::Struct};
	auto& type_info = emplaceTypeInfoTracked("add_struct_type", name, idx, 0);
	type_info.setNamespaceHandle(ns);
	if (existing_it != gTypesByName.end()) {
		existing_it->second = &type_info;
	} else {
		emplaceTypeNameTracked("add_struct_type", type_info.name(), &type_info);
	}
	return TypeCreationResult{type_info, idx};
}

TypeCreationResult add_enum_type(StringHandle name, NamespaceHandle ns) {
	TypeIndex idx{gTypeInfo.size(), TypeCategory::Enum};
	auto& type_info = emplaceTypeInfoTracked("add_enum_type", std::move(name), idx, 0);
	type_info.setNamespaceHandle(ns);
	emplaceTypeNameTracked("add_enum_type", type_info.name(), &type_info);
	return TypeCreationResult{type_info, idx};
}

TypeCreationResult register_type_alias(StringHandle name, const TypeSpecifierNode& type_spec, NamespaceHandle ns) {
	TypeIndex alias_idx{gTypeInfo.size(), TypeCategory::TypeAlias};
	auto& info = emplaceTypeInfoTracked("register_type_alias", name, type_spec.type_index(), type_spec.size_in_bits());
	info.registered_type_index_ = alias_idx;
	info.setNamespaceHandle(ns);
	update_type_alias_copy(
		info,
		type_spec.type_index(),
		type_spec.size_in_bits(),
		&type_spec,
		tryGetTypeInfo(type_spec.type_index()));
	if (type_spec.category() == TypeCategory::Enum && type_spec.type_index().index() < gTypeInfo.size()) {
		if (const EnumTypeInfo* enum_info = gTypeInfo[type_spec.type_index().index()].getEnumInfo()) {
			info.setEnumInfo(EnumTypeInfo(*enum_info));
		}
	}
	emplaceTypeNameTracked("register_type_alias", info.name(), &info);
	return TypeCreationResult{info, alias_idx};
}

// --- Type table accessor API (Milestone 6 / Option D Step 0) ---

const TypeInfo& getTypeInfo(TypeIndex idx) {
	assert(idx.index() < gTypeInfo.size() && "TypeIndex out of range");
	return gTypeInfo[idx.index()];
}

TypeInfo& getTypeInfoMut(TypeIndex idx) {
	assert(idx.index() < gTypeInfo.size() && "TypeIndex out of range");
	journalLegacyTypeInfoInPlaceMutation(idx);
	return gTypeInfo[idx.index()];
}

const TypeInfo* tryGetTypeInfo(TypeIndex idx) {
	if (!idx.is_valid() || idx.index() >= gTypeInfo.size()) {
		return nullptr;
	}
	return &gTypeInfo[idx.index()];
}

TypeInfo* tryGetTypeInfoMut(TypeIndex idx) {
	if (!idx.is_valid() || idx.index() >= gTypeInfo.size()) {
		return nullptr;
	}
	journalLegacyTypeInfoInPlaceMutation(idx);
	return &gTypeInfo[idx.index()];
}

const TypeInfo* findTypeByName(StringHandle name) {
	auto it = gTypesByName.find(name);
	return it != gTypesByName.end() ? it->second : nullptr;
}

const TypeInfo* findNativeType(TypeCategory cat) {
	auto it = gNativeTypes.find(cat);
	return it != gNativeTypes.end() ? it->second : nullptr;
}

TypeIndex nativeTypeIndex(TypeCategory cat) {
	const TypeInfo* ti = findNativeType(cat);
	// For native types, return the real gTypeInfo slot (index >= 1, so is_valid() == true).
	// For non-native categories (Struct, Enum, UserDefined, …), fall back to TypeIndex{0, cat}
	// to preserve category information for callers that use .category() on placeholders.
	return ti ? ti->type_index_ : TypeIndex{0, cat};
}

size_t getTypeInfoCount() {
	return gTypeInfo.size();
}

bool isExactComparisonCategoryType(TypeIndex type_index) {
	if (!type_index.is_valid()) {
		return false;
	}

	// Cache interned StringHandles so repeated calls avoid re-interning.
	// StringHandle values are stable once interned, so function-local statics are safe.
	static const StringHandle cached_handles[] = {
		StringTable::getOrInternStringHandle("std::strong_ordering"),
		StringTable::getOrInternStringHandle("std::weak_ordering"),
		StringTable::getOrInternStringHandle("std::partial_ordering"),
		StringTable::getOrInternStringHandle("strong_ordering"),
		StringTable::getOrInternStringHandle("weak_ordering"),
		StringTable::getOrInternStringHandle("partial_ordering"),
	};
	for (StringHandle handle : cached_handles) {
		const TypeInfo* type_info = findTypeByName(handle);
		if (type_info && type_info->type_index_ == type_index) {
			return true;
		}
	}
	return false;
}

TypeInfo& add_template_param_type(StringHandle name, TypeCategory kind, uint32_t size_bits) {
	auto& type_info = emplaceTypeInfoTracked("add_template_param_type", name, TypeIndex{static_cast<uint32_t>(gTypeInfo.size()), kind}, size_bits);
	emplaceTypeNameTracked("add_template_param_type", type_info.name(), &type_info);
	return type_info;
}

TypeInfo& add_instantiated_type(StringHandle name, TypeCategory kind, uint32_t size_bits) {
	auto& type_info = emplaceTypeInfoTracked("add_instantiated_type", name, TypeIndex{static_cast<uint32_t>(gTypeInfo.size()), kind}, size_bits);
	emplaceTypeNameTracked("add_instantiated_type", type_info.name(), &type_info);
	return type_info;
}

namespace {

void resetTypeAliasSemanticMetadata(TypeInfo& alias_type_info) {
	alias_type_info.placeholder_kind_ = DependentPlaceholderKind::None;
	alias_type_info.clearDependentQualifiedName();
	alias_type_info.clearDeferredDecltypeExpression();
	alias_type_info.base_template_ = QualifiedIdentifier{};
	alias_type_info.clearTemplateArgs();
	alias_type_info.clearInstantiationContext();
	alias_type_info.is_incomplete_instantiation_ = false;
}

void copyTypeAliasSemanticMetadata(TypeInfo& alias_type_info, const TypeInfo& semantic_source_type_info) {
	alias_type_info.placeholder_kind_ = semantic_source_type_info.placeholder_kind_;
	// Share the cold-arena index; records are immutable after store.
	alias_type_info.dependent_qualified_name_index_ =
		semantic_source_type_info.dependent_qualified_name_index_;
	if (const ASTNode* deferred_decltype_expr = semantic_source_type_info.deferredDecltypeExpression();
		deferred_decltype_expr != nullptr) {
		alias_type_info.setDeferredDecltypeExpression(*deferred_decltype_expr);
	} else {
		alias_type_info.clearDeferredDecltypeExpression();
	}
	alias_type_info.base_template_ = semantic_source_type_info.base_template_;
	// Share the cold-arena index; arg lists are immutable after store.
	alias_type_info.template_args_index_ = semantic_source_type_info.template_args_index_;
	alias_type_info.is_incomplete_instantiation_ = semantic_source_type_info.is_incomplete_instantiation_;
	// Share the cold-arena index; contexts are immutable after store.
	alias_type_info.instantiation_context_index_ =
		semantic_source_type_info.instantiation_context_index_;
}

} // namespace

void update_type_alias_copy(
	TypeInfo& alias_type_info,
	TypeIndex source_type_index,
	uint32_t size_bits,
	const TypeSpecifierNode* alias_type_spec,
	const TypeInfo* semantic_source_type_info) {
	journalLegacyTypeInfoInPlaceMutation(alias_type_info);
	const uint32_t alias_slot = alias_type_info.registeredTypeIndex().index();
	alias_type_info.type_index_ = source_type_index;
	alias_type_info.registered_type_index_ = TypeIndex{alias_slot, TypeCategory::TypeAlias};
	alias_type_info.fallback_size_bits_ = size_bits;
	alias_type_info.is_type_alias_ = true;
	alias_type_info.clearEnumInfo();
	const TypeInfo* enum_source_type_info = semantic_source_type_info;
	if (enum_source_type_info == nullptr &&
		alias_type_spec != nullptr &&
		alias_type_spec->type_index().is_valid()) {
		enum_source_type_info = tryGetTypeInfo(alias_type_spec->type_index());
	}
	if (enum_source_type_info != nullptr) {
		if (const EnumTypeInfo* enum_info = enum_source_type_info->getEnumInfo()) {
			alias_type_info.setEnumInfo(EnumTypeInfo(*enum_info));
		}
	}
	resetTypeAliasSemanticMetadata(alias_type_info);
	if (semantic_source_type_info != nullptr) {
		copyTypeAliasSemanticMetadata(alias_type_info, *semantic_source_type_info);
	}
	alias_type_info.clearAliasTypeSpecifier();
	if (alias_type_spec != nullptr) {
		alias_type_info.setAliasTypeSpecifier(*alias_type_spec);
	} else if (semantic_source_type_info != nullptr) {
		if (const TypeSpecifierNode* source_alias_type_spec =
				semantic_source_type_info->aliasTypeSpecifier();
			source_alias_type_spec != nullptr) {
			alias_type_info.setAliasTypeSpecifier(*source_alias_type_spec);
		}
	}
}

TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits) {
	TypeIndex alias_idx{gTypeInfo.size(), TypeCategory::TypeAlias};
	auto& type_info = emplaceTypeInfoTracked("add_type_alias_copy", name, source_type_index, size_bits);
	type_info.registered_type_index_ = alias_idx;
	update_type_alias_copy(type_info, source_type_index, size_bits, nullptr, nullptr);
	emplaceTypeNameTracked("add_type_alias_copy", type_info.name(), &type_info);
	return type_info;
}

TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits, const TypeSpecifierNode& alias_type_spec) {
	const TypeInfo* semantic_source_type_info = tryGetTypeInfo(alias_type_spec.type_index());
	auto& type_info = add_type_alias_copy(name, source_type_index, size_bits);
	if (!type_info.type_index_.is_valid() && alias_type_spec.type() != TypeCategory::Invalid) {
		TypeIndex canonical_source = alias_type_spec.type_index();
		if (canonical_source.is_valid()) {
			canonical_source = canonical_source.withCategory(alias_type_spec.type());
		} else if (TypeIndex native_type_index = nativeTypeIndex(alias_type_spec.type()); native_type_index.is_valid()) {
			canonical_source = native_type_index;
		} else {
			canonical_source = type_info.registeredTypeIndex().withCategory(alias_type_spec.type());
		}
		type_info.type_index_ = canonical_source;
	}
	update_type_alias_copy(type_info, type_info.type_index_, size_bits, &alias_type_spec, semantic_source_type_info);
	return type_info;
}

TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits, const TypeSpecifierNode& alias_type_spec, const TypeInfo& semantic_source_type_info) {
	auto& type_info = add_type_alias_copy(name, source_type_index, size_bits);
	if (!type_info.type_index_.is_valid() && alias_type_spec.type() != TypeCategory::Invalid) {
		TypeIndex canonical_source = alias_type_spec.type_index();
		if (canonical_source.is_valid()) {
			canonical_source = canonical_source.withCategory(alias_type_spec.type());
		} else if (TypeIndex native_type_index = nativeTypeIndex(alias_type_spec.type()); native_type_index.is_valid()) {
			canonical_source = native_type_index;
		} else {
			canonical_source = type_info.registeredTypeIndex().withCategory(alias_type_spec.type());
		}
		type_info.type_index_ = canonical_source;
	}
	update_type_alias_copy(type_info, type_info.type_index_, size_bits, &alias_type_spec, &semantic_source_type_info);
	return type_info;
}

TypeInfo& add_type_alias_copy(StringHandle name, const TypeInfo& source_type_info, uint32_t size_bits) {
	auto& type_info = add_type_alias_copy(name, source_type_info.registeredTypeIndex().withCategory(source_type_info.typeEnum()), size_bits);
	update_type_alias_copy(type_info, type_info.type_index_, size_bits, source_type_info.aliasTypeSpecifier(), &source_type_info);
	return type_info;
}

TypeCreationResult add_empty_type_entry() {
	TypeIndex idx{gTypeInfo.size(), TypeCategory::UserDefined};
	auto& type_info = emplaceTypeInfoTracked("add_empty_type_entry");
	type_info.type_index_ = idx;
	type_info.registered_type_index_ = idx;
	return TypeCreationResult{type_info, idx};
}

namespace {

struct TypeInfoInPlaceSnapshot {
	TypeIndex index;
	StringHandle name;
	NamespaceHandle namespace_handle;
	TypeIndex type_index;
	TypeIndex registered_type_index;
	bool is_incomplete_instantiation = false;
	DependentPlaceholderKind placeholder_kind = DependentPlaceholderKind::None;
	bool is_type_alias = false;
	StructTypeInfo* struct_info = nullptr;
	EnumTypeInfo* enum_info = nullptr;
	int fallback_size_bits = 0;
	std::unique_ptr<TypeSpecifierNode> alias_type_spec;
	std::optional<ASTNode> deferred_decltype_expression;
	QualifiedIdentifier base_template;
	TemplateDeclId published_class_primary;
	uint32_t template_args_index = TypeInfo::kNoTemplateArgs;
	uint32_t dependent_qualified_name_index = TypeInfo::kNoDependentQualifiedName;
	uint32_t instantiation_context_index = TypeInfo::kNoInstantiationContext;

	TypeInfoInPlaceSnapshot() = default;
	TypeInfoInPlaceSnapshot(TypeInfoInPlaceSnapshot&&) = default;
	TypeInfoInPlaceSnapshot& operator=(TypeInfoInPlaceSnapshot&&) = default;
	TypeInfoInPlaceSnapshot(const TypeInfoInPlaceSnapshot&) = delete;
	TypeInfoInPlaceSnapshot& operator=(const TypeInfoInPlaceSnapshot&) = delete;
};

TypeInfoInPlaceSnapshot captureTypeInfoInPlaceSnapshot(TypeIndex index) {
	const TypeInfo& row = gTypeInfo[index.index()];
	TypeInfoInPlaceSnapshot snapshot;
	snapshot.index = index;
	snapshot.name = row.name_;
	snapshot.namespace_handle = row.namespace_handle_;
	snapshot.type_index = row.type_index_;
	snapshot.registered_type_index = row.registered_type_index_;
	snapshot.is_incomplete_instantiation = row.is_incomplete_instantiation_;
	snapshot.placeholder_kind = row.placeholder_kind_;
	snapshot.is_type_alias = row.is_type_alias_;
	snapshot.struct_info = row.struct_info_;
	snapshot.enum_info = row.enum_info_;
	snapshot.fallback_size_bits = row.fallback_size_bits_;
	if (row.alias_type_spec_ != nullptr) {
		snapshot.alias_type_spec = std::make_unique<TypeSpecifierNode>(*row.alias_type_spec_);
	}
	snapshot.deferred_decltype_expression = row.deferred_decltype_expression_;
	snapshot.base_template = row.base_template_;
	snapshot.published_class_primary = row.published_class_primary_;
	snapshot.template_args_index = row.template_args_index_;
	snapshot.dependent_qualified_name_index = row.dependent_qualified_name_index_;
	snapshot.instantiation_context_index = row.instantiation_context_index_;
	return snapshot;
}

void restoreTypeInfoInPlaceSnapshot(TypeInfoInPlaceSnapshot&& snapshot) {
	TypeInfo& row = gTypeInfo[snapshot.index.index()];
	row.name_ = snapshot.name;
	row.namespace_handle_ = snapshot.namespace_handle;
	row.type_index_ = snapshot.type_index;
	row.registered_type_index_ = snapshot.registered_type_index;
	row.is_incomplete_instantiation_ = snapshot.is_incomplete_instantiation;
	row.placeholder_kind_ = snapshot.placeholder_kind;
	row.is_type_alias_ = snapshot.is_type_alias;
	row.struct_info_ = snapshot.struct_info;
	row.enum_info_ = snapshot.enum_info;
	row.fallback_size_bits_ = snapshot.fallback_size_bits;
	row.alias_type_spec_ = std::move(snapshot.alias_type_spec);
	row.deferred_decltype_expression_ = std::move(snapshot.deferred_decltype_expression);
	row.base_template_ = snapshot.base_template;
	row.published_class_primary_ = snapshot.published_class_primary;
	row.template_args_index_ = snapshot.template_args_index;
	row.dependent_qualified_name_index_ = snapshot.dependent_qualified_name_index;
	row.instantiation_context_index_ = snapshot.instantiation_context_index;
}

struct LegacyTypeRegistryJournalFrame {
	size_t type_info_count = 0;
	size_t dependent_qualified_name_count = 0;
	size_t template_arg_list_count = 0;
	size_t cold_payload_count = 0;
	size_t instantiation_context_count = 0;
	size_t struct_type_info_count = 0;
	size_t enum_type_info_count = 0;
	std::array<size_t, kTemplateArgListInternInlineBucketCount + 1> template_arg_list_bucket_counts{};
	std::unordered_map<StringHandle, TypeInfo*, StringHash, StringEqual> names;
	std::unordered_map<TypeCategory, const TypeInfo*> native_types;
	std::vector<TypeInfoInPlaceSnapshot> in_place_rewrites;
	struct StructMemberFunctionsSnapshot {
		StructTypeInfo* owner = nullptr;
		std::deque<StructMemberFunction> entries;
		std::vector<const StructMemberFunction*> entry_addresses;
		std::vector<const StructMemberFunction*> vtable;
		bool has_vtable = false;
		bool is_abstract = false;
		std::string_view vtable_symbol;
		std::string finalization_error;
		StructFinalizationErrorKind finalization_error_kind = StructFinalizationErrorKind::None;
		SourceLocation finalization_error_location;
		StructEntityParticipation entity_participation = StructEntityParticipation::Unclassified;
		StructSemanticReadiness semantic_readiness = StructSemanticReadiness::AwaitingSema;

		StructMemberFunctionsSnapshot(StructTypeInfo* owner_info, const StructTypeInfo& info)
			: owner(owner_info)
			, entries(info.member_functions)
			, vtable(info.vtable)
			, has_vtable(info.has_vtable)
			, is_abstract(info.is_abstract)
			, vtable_symbol(info.vtable_symbol)
			, finalization_error(info.finalization_error_)
			, finalization_error_kind(info.finalization_error_kind_)
			, finalization_error_location(info.finalization_error_location_)
			, entity_participation(info.entity_participation)
			, semantic_readiness(info.semantic_readiness) {
			entry_addresses.reserve(info.member_functions.size());
			for (const StructMemberFunction& entry : info.member_functions) {
				entry_addresses.push_back(&entry);
			}
		}
	};
	std::vector<StructMemberFunctionsSnapshot> struct_member_function_rewrites;

	LegacyTypeRegistryJournalFrame() = default;
	LegacyTypeRegistryJournalFrame(LegacyTypeRegistryJournalFrame&&) = delete;
	LegacyTypeRegistryJournalFrame& operator=(LegacyTypeRegistryJournalFrame&&) = delete;
	LegacyTypeRegistryJournalFrame(const LegacyTypeRegistryJournalFrame&) = delete;
	LegacyTypeRegistryJournalFrame& operator=(const LegacyTypeRegistryJournalFrame&) = delete;
};

template <typename Vector>
void truncateChunkedVectorTo(Vector& vector, size_t count) {
	while (vector.size() > count) {
		vector.pop_back();
	}
}

bool isDiscardedStructRecord(const StructTypeInfo* record, size_t start) {
	if (record == nullptr) return false;
	for (size_t index = start; index < gStructTypeInfos.size(); ++index) {
		if (&gStructTypeInfos[index] == record) return true;
	}
	return false;
}

bool isDiscardedEnumRecord(const EnumTypeInfo* record, size_t start) {
	if (record == nullptr) return false;
	for (size_t index = start; index < gEnumTypeInfos.size(); ++index) {
		if (&gEnumTypeInfos[index] == record) return true;
	}
	return false;
}

bool isDiscardedInstantiationContext(const TypeInfo::InstantiationContext* context, size_t start) {
	if (context == nullptr) return false;
	for (size_t index = start; index < gInstantiationContexts.size(); ++index) {
		if (&gInstantiationContexts[index] == context) return true;
	}
	return false;
}

bool templateArgReferencesColdPayload(const TypeInfo::TemplateArgInfo& argument, size_t start) {
	return argument.cold_payload_index_ != TypeInfo::TemplateArgInfo::kNoColdPayload &&
		argument.cold_payload_index_ >= start;
}

// A cold record or index is reachable from a surviving owner when an in-place
// rewrite escaped the rows that the transaction discards. Retain the whole
// newly published range in that case so nothing dangles. Allocation-free: this
// runs from a noexcept rollback destructor.
bool hasSurvivingColdReference(const LegacyTypeRegistryJournalFrame& frame) {
	if (gStructTypeInfos.size() > frame.struct_type_info_count) {
		for (size_t index = 0; index < frame.struct_type_info_count; ++index) {
			const StructTypeInfo& record = gStructTypeInfos[index];
			if (isDiscardedStructRecord(record.getEnclosingClass(), frame.struct_type_info_count)) return true;
			for (const StructTypeInfo* nested : record.getNestedClasses()) {
				if (isDiscardedStructRecord(nested, frame.struct_type_info_count)) return true;
			}
			for (const StructMemberFunction* function : record.vtable) {
				for (size_t new_index = frame.struct_type_info_count; new_index < gStructTypeInfos.size(); ++new_index) {
					const auto& functions = gStructTypeInfos[new_index].member_functions;
					for (const StructMemberFunction& candidate : functions) {
						if (&candidate == function) return true;
					}
				}
			}
		}
	}
	if (gEnumTypeInfos.size() > frame.enum_type_info_count) {
		for (const TypeInfo& row : gTypeInfo) {
			if (isDiscardedEnumRecord(row.getEnumInfo(), frame.enum_type_info_count)) return true;
		}
	}
	for (const TypeInfo& row : gTypeInfo) {
		if (isDiscardedStructRecord(row.getStructInfo(), frame.struct_type_info_count)) return true;
		if (row.template_args_index_ != TypeInfo::kNoTemplateArgs &&
			row.template_args_index_ >= frame.template_arg_list_count) return true;
		if (row.instantiation_context_index_ != TypeInfo::kNoInstantiationContext &&
			row.instantiation_context_index_ >= frame.instantiation_context_count) return true;
		if (row.dependent_qualified_name_index_ != TypeInfo::kNoDependentQualifiedName &&
			row.dependent_qualified_name_index_ >= frame.dependent_qualified_name_count) return true;
	}
	for (size_t index = 0; index < frame.template_arg_list_count; ++index) {
		for (const TypeInfo::TemplateArgInfo& argument : gTypeInfoTemplateArgLists[index]) {
			if (templateArgReferencesColdPayload(argument, frame.cold_payload_count)) return true;
		}
	}
	for (size_t index = 0; index < frame.instantiation_context_count; ++index) {
		const TypeInfo::InstantiationContext& context = gInstantiationContexts[index];
		if (isDiscardedInstantiationContext(context.parent, frame.instantiation_context_count)) return true;
		if (context.param_args_index != TypeInfo::kNoTemplateArgs && context.param_args_index >= frame.template_arg_list_count) return true;
		for (const TypeInfo::InstantiationContext::Binding& binding : context.bindings) {
			for (const TypeInfo::TemplateArgInfo& argument : binding.args) {
				if (templateArgReferencesColdPayload(argument, frame.cold_payload_count)) return true;
			}
		}
	}
	for (size_t index = 0; index < frame.dependent_qualified_name_count; ++index) {
		const TypeInfo::DependentQualifiedNameRecord& record = gDependentQualifiedNameRecords[index];
		for (const TypeInfo::TemplateArgInfo& argument : record.owner_template_arguments) {
			if (templateArgReferencesColdPayload(argument, frame.cold_payload_count)) return true;
		}
		for (const TypeInfo::DependentQualifiedNameRecord::Member& member : record.member_chain) {
			for (const TypeInfo::TemplateArgInfo& argument : member.template_arguments) {
				if (templateArgReferencesColdPayload(argument, frame.cold_payload_count)) return true;
			}
		}
	}
	return false;
}

// Production speculative parsing is not yet routed through frontend
// transactions, so this stack stays process-global and single-context, like
// gNamespaceRegistry. Keep one context's journal alive at a time.
std::deque<LegacyTypeRegistryJournalFrame> gLegacyTypeRegistryJournal;

} // namespace

void journalLegacyTypeInfoInPlaceMutation(TypeIndex index) {
	if (gLegacyTypeRegistryJournal.empty() || !index.is_valid() || index.index() >= gTypeInfo.size()) {
		return;
	}
	for (LegacyTypeRegistryJournalFrame& frame : gLegacyTypeRegistryJournal) {
		if (index.index() >= frame.type_info_count) {
			continue;
		}
		bool already_captured = false;
		for (const TypeInfoInPlaceSnapshot& snapshot : frame.in_place_rewrites) {
			if (snapshot.index.index() == index.index()) {
				already_captured = true;
				break;
			}
		}
		if (!already_captured) {
			frame.in_place_rewrites.push_back(captureTypeInfoInPlaceSnapshot(index));
		}
	}
}

void journalLegacyTypeInfoInPlaceMutation(const TypeInfo& row) {
	const TypeIndex index = row.registeredTypeIndex();
	if (!index.is_valid() || index.index() >= gTypeInfo.size() || &gTypeInfo[index.index()] != &row) {
		return;
	}
	journalLegacyTypeInfoInPlaceMutation(index);
}

void journalLegacyStructTypeInfoMemberFunctionsMutation(StructTypeInfo& info) {
	if (gLegacyTypeRegistryJournal.empty()) {
		return;
	}
	size_t info_index = gStructTypeInfos.size();
	for (size_t index = 0; index < gStructTypeInfos.size(); ++index) {
		if (&gStructTypeInfos[index] == &info) {
			info_index = index;
			break;
		}
	}
	if (info_index == gStructTypeInfos.size()) {
		return;
	}
	for (LegacyTypeRegistryJournalFrame& frame : gLegacyTypeRegistryJournal) {
		if (info_index >= frame.struct_type_info_count) {
			continue;
		}
		bool already_captured = false;
		for (const LegacyTypeRegistryJournalFrame::StructMemberFunctionsSnapshot& snapshot : frame.struct_member_function_rewrites) {
			if (snapshot.owner == &info) {
				already_captured = true;
				break;
			}
		}
		if (!already_captured) {
			frame.struct_member_function_rewrites.emplace_back(&info, info);
		}
	}
}

LegacyTypeRegistryJournalMark beginLegacyTypeRegistryJournal() {
	gLegacyTypeRegistryJournal.emplace_back();
	LegacyTypeRegistryJournalFrame& frame = gLegacyTypeRegistryJournal.back();
	try {
		frame.type_info_count = gTypeInfo.size();
		frame.dependent_qualified_name_count = gDependentQualifiedNameRecords.size();
		frame.template_arg_list_count = gTypeInfoTemplateArgLists.size();
		frame.cold_payload_count = gTemplateArgInfoColdPayloads.size();
		frame.instantiation_context_count = gInstantiationContexts.size();
		frame.struct_type_info_count = gStructTypeInfos.size();
		frame.enum_type_info_count = gEnumTypeInfos.size();
		for (size_t index = 0; index < kTemplateArgListInternInlineBucketCount; ++index) {
			frame.template_arg_list_bucket_counts[index] = gTypeInfoTemplateArgListsBySize[index].size();
		}
		frame.template_arg_list_bucket_counts[kTemplateArgListInternInlineBucketCount] = gTypeInfoTemplateArgListsBySizeOverflow.size();
		frame.names = gTypesByName;
		frame.native_types = gNativeTypes;
	} catch (...) {
		gLegacyTypeRegistryJournal.pop_back();
		throw;
	}
	return gLegacyTypeRegistryJournal.size();
}

void validateLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark) {
	if (mark == 0 || mark != gLegacyTypeRegistryJournal.size()) {
		throw InternalError("legacy type registry journal: completion depth is out of order");
	}
}

void commitLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark) {
	validateLegacyTypeRegistryJournal(mark);
	gLegacyTypeRegistryJournal.pop_back();
}

void rollbackLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark) {
	validateLegacyTypeRegistryJournal(mark);
	// Restore directly from the stable frame; moving its maps could allocate during exception cleanup.
	LegacyTypeRegistryJournalFrame& frame = gLegacyTypeRegistryJournal.back();
	gTypesByName.swap(frame.names);
	gNativeTypes.swap(frame.native_types);
	while (gTypeInfo.size() > frame.type_info_count) {
		gTypeInfo.pop_back();
	}
	for (auto it = frame.in_place_rewrites.rbegin(); it != frame.in_place_rewrites.rend(); ++it) {
		restoreTypeInfoInPlaceSnapshot(std::move(*it));
	}
	for (auto it = frame.struct_member_function_rewrites.rbegin(); it != frame.struct_member_function_rewrites.rend(); ++it) {
		if (it->owner == nullptr) {
			continue;
		}
		// member_functions is a deque so existing element addresses stay stable;
		// restore entries in place instead of replacing the deque on rollback.
		auto& current = it->owner->member_functions;
		while (current.size() > it->entries.size()) {
			current.pop_back();
		}
		for (size_t index = 0; index < current.size(); ++index) {
			current[index] = std::move(it->entries[index]);
		}
		for (size_t index = current.size(); index < it->entries.size(); ++index) {
			current.push_back(std::move(it->entries[index]));
		}
		if (current.size() != it->entry_addresses.size()) {
			throw InternalError("legacy type registry journal: member function address snapshot size diverged");
		}
		for (size_t index = 0; index < current.size(); ++index) {
			if (&current[index] != it->entry_addresses[index]) {
				throw InternalError("legacy type registry journal: member function addresses changed before rollback");
			}
		}
		it->owner->vtable = std::move(it->vtable);
		it->owner->has_vtable = it->has_vtable;
		it->owner->is_abstract = it->is_abstract;
		it->owner->vtable_symbol = it->vtable_symbol;
		it->owner->finalization_error_ = std::move(it->finalization_error);
		it->owner->finalization_error_kind_ = it->finalization_error_kind;
		it->owner->finalization_error_location_ = it->finalization_error_location;
		it->owner->entity_participation = it->entity_participation;
		it->owner->semantic_readiness = it->semantic_readiness;
	}
	frame.struct_member_function_rewrites.clear();
	// Cold records created by the discarded rows are unreachable once those
	// rows are gone, unless an in-place rewrite left a surviving reference into
	// them. Keep the new range in that case rather than dangling or fabricating
	// a partial reclaim.
	if (hasSurvivingColdReference(frame)) {
		gLegacyTypeRegistryJournal.pop_back();
		return;
	}
	for (size_t index = 0; index < kTemplateArgListInternInlineBucketCount; ++index) {
		truncateChunkedVectorTo(gTypeInfoTemplateArgListsBySize[index], frame.template_arg_list_bucket_counts[index]);
	}
	truncateChunkedVectorTo(
		gTypeInfoTemplateArgListsBySizeOverflow,
		frame.template_arg_list_bucket_counts[kTemplateArgListInternInlineBucketCount]);
	truncateChunkedVectorTo(gTypeInfoTemplateArgLists, frame.template_arg_list_count);
	truncateChunkedVectorTo(gTemplateArgInfoColdPayloads, frame.cold_payload_count);
	truncateChunkedVectorTo(gInstantiationContexts, frame.instantiation_context_count);
	truncateChunkedVectorTo(gDependentQualifiedNameRecords, frame.dependent_qualified_name_count);
	truncateChunkedVectorTo(gStructTypeInfos, frame.struct_type_info_count);
	truncateChunkedVectorTo(gEnumTypeInfos, frame.enum_type_info_count);
	gLegacyTypeRegistryJournal.pop_back();
}

std::unordered_map<StringHandle, TypeInfo*, StringHash, StringEqual>& getTypesByNameMap() {
	return gTypesByName;
}

void tryBindPublishedMemberClassEntity(TypeSpecifierNode& type_spec) {
	FrontendContext& frontend_context = requireFrontendContext();
	if (type_spec.has_member_class_entity()) {
		return;
	}
	auto tryPublishOwnerBaseSchema = [&](CanonicalTypeTable& table, TypeId owner) {
		if (!type_spec.has_member_class()) {
			return false;
		}
		const auto owner_type_it = getTypesByNameMap().find(
			type_spec.member_class_name());
		if (owner_type_it == getTypesByNameMap().end() ||
			owner_type_it->second == nullptr) {
			return false;
		}
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(
			table, *owner_type_it->second);
		return imported.status == CanonicalTypeImportStatus::Supported &&
			imported.type == owner &&
			tryPublishCanonicalClassBaseSchema(
				table, owner, *owner_type_it->second);
	};
	if (type_spec.has_member_class_type_id()) {
		CanonicalTypeTable& table = frontend_context.canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		if (tryPublishOwnerBaseSchema(
				table, type_spec.member_class_type_id())) {
			transaction.commit();
		}
		return;
	}
	if (type_spec.has_injected_class_declaration()) {
		const StructDeclarationNode* declaration =
			type_spec.injected_class_declaration();
		if (declaration->has_entity_id()) {
			type_spec.set_member_class_entity(declaration->entity_id());
			return;
		}
		CanonicalTypeTable& table = frontend_context.canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported =
			importCanonicalClassDeclaration(table, *declaration);
		if (imported.status == CanonicalTypeImportStatus::Supported &&
				table.node(imported.type).kind ==
				CanonicalTypeKind::TemplateSpecialization) {
			type_spec.set_member_class_type_id(imported.type);
			(void)tryPublishOwnerBaseSchema(table, imported.type);
			transaction.commit();
		}
		return;
	}
	if (!type_spec.has_member_class()) {
		return;
	}
	const auto type_it = getTypesByNameMap().find(type_spec.member_class_name());
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return;
	}
	if (type_it->second->aliasTypeSpecifier() != nullptr) {
		CanonicalTypeTable& table = frontend_context.canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(
			table, *type_it->second);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			type_spec.set_member_class_type_id(imported.type);
			(void)tryPublishCanonicalClassBaseSchema(
				table, imported.type, *type_it->second);
			transaction.commit();
		}
		return;
	}
	if (!type_it->second->isStruct()) {
		return;
	}
	const StructTypeInfo* struct_info = type_it->second->getStructInfo();
	if (struct_info == nullptr || struct_info->declaration_node == nullptr) {
		return;
	}
	const StructDeclarationNode* declaration = struct_info->declaration_node;
	if (declaration->injected_class_pattern_declaration() != nullptr) {
		CanonicalTypeTable& table = frontend_context.canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported =
			importCanonicalClassTypeInfo(table, *type_it->second);
		if (imported.status == CanonicalTypeImportStatus::Supported &&
				table.node(imported.type).kind ==
					CanonicalTypeKind::TemplateSpecialization) {
			type_spec.set_member_class_type_id(imported.type);
			(void)tryPublishCanonicalClassBaseSchema(
				table, imported.type, *type_it->second);
			transaction.commit();
		}
		return;
	}
	if (!declaration->has_entity_id()) {
		return;
	}
	// EntityId is the owner identity. Leave injected-class binding to callers that
	// already have a declaration pointer; do not re-enter set_injected here.
	type_spec.set_member_class_entity(declaration->entity_id());
}

void tryBindPublishedMemberClassEntity(
	TypeSpecifierNode& type_spec,
	TypeIndex member_owner_type_index) {
	if (member_owner_type_index.is_valid() &&
		!type_spec.has_member_class_type_id()) {
		const TypeInfo* owner_type_info = tryGetTypeInfo(member_owner_type_index);
		if (owner_type_info != nullptr) {
			FrontendContext& frontend_context = requireFrontendContext();
			CanonicalTypeTable& table = frontend_context.canonicalTypes();
			CanonicalTypeTransaction transaction(table);
			const CanonicalTypeImport imported =
				importCanonicalClassTypeInfo(table, *owner_type_info);
			if (imported.status == CanonicalTypeImportStatus::Supported) {
				const CanonicalTypeKind owner_kind = table.node(imported.type).kind;
				if (owner_kind == CanonicalTypeKind::Record ||
					owner_kind == CanonicalTypeKind::TemplateSpecialization) {
					type_spec.set_member_class_type_id(imported.type);
					if (const StructTypeInfo* struct_info =
							canonicalClassStructInfoFromTypeInfo(*owner_type_info)) {
						(void)tryPublishCanonicalClassBaseSchema(
							table, imported.type, *struct_info);
					}
					transaction.commit();
					return;
				}
			}
		}
	}
	tryBindPublishedMemberClassEntity(type_spec);
}

void tryBindPublishedTypeEntity(TypeSpecifierNode& type_spec) {
	if (type_spec.has_type_entity()) {
		return;
	}
	if (type_spec.has_injected_class_declaration() &&
		type_spec.injected_class_declaration()->has_entity_id()) {
		type_spec.set_type_entity(type_spec.injected_class_declaration()->entity_id());
		return;
	}
	const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
	if (type_info == nullptr || type_info->isTypeAlias()) {
		return;
	}
	if (type_spec.category() == TypeCategory::Struct) {
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		if (struct_info == nullptr || struct_info->declaration_node == nullptr) {
			return;
		}
		const StructDeclarationNode* declaration = struct_info->declaration_node;
		if (!declaration->has_entity_id()) {
			// The pattern EntityId is shared by every enclosing specialization.
			// Bind the instantiated declaration so record import recovers that owner
			// instead of publishing one Record for all of them.
			const StructDeclarationNode* pattern = declaration->injected_class_pattern_declaration();
			if (pattern != nullptr && pattern->has_entity_id() && !pattern->has_template_decl_id() && declaration->enclosing_class() != nullptr) {
				type_spec.set_injected_class_declaration(declaration);
			}
			return;
		}
		type_spec.set_type_entity(declaration->entity_id());
		if (!type_spec.has_injected_class_declaration()) {
			type_spec.set_injected_class_declaration(declaration);
		}
		return;
	}
	if (type_spec.category() == TypeCategory::Enum) {
		const EnumTypeInfo* enum_info = type_info->getEnumInfo();
		if (enum_info != nullptr && enum_info->declaration_node != nullptr &&
			enum_info->declaration_node->has_entity_id()) {
			type_spec.set_type_entity(enum_info->declaration_node->entity_id());
		}
	}
}

// The ordered spine names which wrapper applies at each level; the extent
// itself is a canonical array fact. Only arrays outside the outermost pointer
// can change the total: a pointer resets every inner array to pointer size. The
// canonical leading extents are exactly those outer arrays, so the walk never
// reads DeclaratorComponent::payload.
int getCanonicalOrderedDeclaratorSizeBits(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode bound_spec = type_spec;
	tryBindPublishedTypeEntity(bound_spec);
	const std::span<const DeclaratorComponent> components = bound_spec.declarator_components();

	size_t first_pointer = components.size();
	size_t outer_array_count = 0;
	for (size_t index = 0; index < components.size(); ++index) {
		const DeclaratorComponentKind kind = components[index].kind;
		if (kind == DeclaratorComponentKind::Pointer || kind == DeclaratorComponentKind::MemberObjectPointer ||
			kind == DeclaratorComponentKind::MemberFunctionPointer) {
			first_pointer = index;
			break;
		}
		if (kind == DeclaratorComponentKind::Array || kind == DeclaratorComponentKind::UnknownBoundArray) {
			++outer_array_count;
		}
	}
	const bool has_pointer = first_pointer != components.size();
	if (has_pointer && outer_array_count == 0) {
		return 64;
	}

	size_t needed_extents = 0;
	for (const DeclaratorComponent& component : components) {
		if (component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray) {
			++needed_extents;
		}
	}
	if (has_pointer) {
		needed_extents = outer_array_count;
	}

	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalType(table, bound_spec);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		FLASH_LOG_FORMAT(Types, Debug, "ordered-size import gap status={} components={} needed_extents={}",
			canonicalTypeImportStatusName(imported.status), components.size(), needed_extents);
		return 0;
	}
	const size_t rank = canonicalArrayExtentCount(table, imported.type);
	if (rank < needed_extents) {
		FLASH_LOG_FORMAT(Types, Debug, "ordered-size extent gap rank={} needed_extents={} components={}", rank, needed_extents, components.size());
		return 0;
	}
	std::vector<size_t> extent_storage(rank);
	canonicalCopyArrayExtents(table, imported.type, extent_storage);

	if (has_pointer) {
		size_t size_bits = 64;
		size_t extent_index = 0;
		for (size_t index = 0; index < first_pointer; ++index) {
			switch (components[index].kind) {
			case DeclaratorComponentKind::LValueReference:
			case DeclaratorComponentKind::RValueReference:
				break;
			case DeclaratorComponentKind::Array: {
				const size_t extent = extent_storage[extent_index++];
				if (extent == 0 || size_bits > std::numeric_limits<size_t>::max() / extent) {
					return 0;
				}
				size_bits *= extent;
				break;
			}
			case DeclaratorComponentKind::UnknownBoundArray:
				return 0;
			default:
				return 0;
			}
		}
		if (size_bits > static_cast<size_t>(std::numeric_limits<int>::max())) {
			return 0;
		}
		if (!inSpeculativeParseRegion()) {
			transaction.commit();
		}
		return static_cast<int>(size_bits);
	}

	TypeSpecifierNode base_type = bound_spec;
	base_type.clear_declarator_shape();
	size_t size_bits = static_cast<size_t>(getTypeSpecSizeBits(base_type));
	std::vector<size_t> component_extents(components.size(), 0);
	size_t extent_index = 0;
	for (size_t index = 0; index < components.size(); ++index) {
		if (components[index].kind == DeclaratorComponentKind::Array ||
			components[index].kind == DeclaratorComponentKind::UnknownBoundArray) {
			component_extents[index] = extent_storage[extent_index++];
		}
	}
	bool incomplete = false;
	for (size_t index = components.size(); index-- > 0;) {
		switch (components[index].kind) {
		case DeclaratorComponentKind::LValueReference:
		case DeclaratorComponentKind::RValueReference:
			break;
		case DeclaratorComponentKind::Array:
			if (incomplete) {
				break;
			}
			if (component_extents[index] == 0 ||
				size_bits > std::numeric_limits<size_t>::max() / component_extents[index]) {
				return 0;
			}
			size_bits *= component_extents[index];
			break;
		case DeclaratorComponentKind::UnknownBoundArray:
			size_bits = 0;
			incomplete = true;
			break;
		case DeclaratorComponentKind::Function:
			// A function has no object size. An outer pointer still does; such a
			// spine never reaches this branch because it has a pointer component.
			size_bits = 0;
			incomplete = true;
			break;
		case DeclaratorComponentKind::Pointer:
		case DeclaratorComponentKind::MemberObjectPointer:
		case DeclaratorComponentKind::MemberFunctionPointer:
			return 0;
		}
	}
	if (incomplete || size_bits > static_cast<size_t>(std::numeric_limits<int>::max())) {
		return 0;
	}
	if (!inSpeculativeParseRegion()) {
		transaction.commit();
	}
	return static_cast<int>(size_bits);
}

const TypeInfo* tryFindTypeInfoByEntityId(EntityId entity) {
	if (!entity) {
		return nullptr;
	}
	const size_t count = getTypeInfoCount();
	for (size_t slot = 1; slot < count; ++slot) {
		const TypeInfo* info = tryGetTypeInfo(TypeIndex{slot});
		if (info == nullptr) {
			continue;
		}
		if (info->isStruct()) {
			const StructTypeInfo* struct_info = info->getStructInfo();
			if (struct_info != nullptr && struct_info->declaration_node != nullptr &&
				struct_info->declaration_node->has_entity_id() &&
				struct_info->declaration_node->entity_id() == entity) {
				return info;
			}
			continue;
		}
		if (info->category() == TypeCategory::Enum) {
			const EnumTypeInfo* enum_info = info->getEnumInfo();
			if (enum_info != nullptr && enum_info->declaration_node != nullptr &&
				enum_info->declaration_node->has_entity_id() &&
				enum_info->declaration_node->entity_id() == entity) {
				return info;
			}
		}
	}
	return nullptr;
}

const std::unordered_map<TypeCategory, const TypeInfo*>& getNativeTypesMap() {
	return gNativeTypes;
}

void setTypeTableStatsEnabled(bool enabled) {
	if (enabled && !gTypeTableStatsEnabled) {
		resetTypeTableStats();
		gTypesByNamePeakSize = gTypesByName.size();
		gTypesByNamePeakBuckets = gTypesByName.bucket_count();
	}
	gTypeTableStatsEnabled = enabled;
}

void printTypeTableStats() {
	// --- gTypeInfo (type-index table) ---
	size_t type_info_count = gTypeInfo.size();
	size_t type_info_bytes = type_info_count * sizeof(TypeInfo);
	FLASH_LOG(General, Info, "Type table stats:");
	FLASH_LOG(General, Info, "  gTypeInfo (type-index table): entries=", type_info_count,
			  ", sizeof(TypeInfo)=", sizeof(TypeInfo),
			  ", estimated storage=", type_info_bytes, " bytes (",
			  type_info_bytes / 1024, " KiB)");
	FLASH_LOG(General, Info, "  TypeInfo layout breakdown (bytes): ",
			  "TemplateArgInfo=", sizeof(TypeInfo::TemplateArgInfo),
			  ", TemplateArgInfoVector=", sizeof(TemplateArgInfoVector),
			  ", template_args_index_=", sizeof(uint32_t),
			  ", DependentQualifiedNameRecord=", sizeof(TypeInfo::DependentQualifiedNameRecord),
			  ", dependent_qualified_name_index_=", sizeof(uint32_t),
			  ", InstantiationContext=", sizeof(TypeInfo::InstantiationContext),
			  ", instantiation_context_index_=", sizeof(uint32_t),
			  ", FunctionSignature=", sizeof(FunctionSignature),
			  ", optional<FunctionSignature>=", sizeof(std::optional<FunctionSignature>),
			  ", optional<ASTNode>=", sizeof(std::optional<ASTNode>));

	size_t types_with_template_args = 0;
	size_t types_with_dependent_qualified_name = 0;
	size_t types_with_instantiation_context = 0;
	size_t types_with_struct_info = 0;
	size_t types_with_alias_spec = 0;
	for (size_t i = 0; i < type_info_count; ++i) {
		const TypeInfo& info = gTypeInfo[i];
		if (!info.templateArgs().empty()) {
			++types_with_template_args;
		}
		if (info.hasDependentQualifiedName()) {
			++types_with_dependent_qualified_name;
		}
		if (info.hasInstantiationContext()) {
			++types_with_instantiation_context;
		}
		if (info.getStructInfo() != nullptr) {
			++types_with_struct_info;
		}
		if (info.aliasTypeSpecifier() != nullptr) {
			++types_with_alias_spec;
		}
	}
	FLASH_LOG(General, Info, "  TypeInfo payload usage: with_template_args=", types_with_template_args,
			  ", with_dependent_qualified_name=", types_with_dependent_qualified_name,
			  ", with_instantiation_context=", types_with_instantiation_context,
			  ", with_struct_info=", types_with_struct_info,
			  ", with_alias_spec=", types_with_alias_spec);
	FLASH_LOG(General, Info, "  gDependentQualifiedNameRecords: entries=",
			  getDependentQualifiedNameRecordCount(),
			  ", record_bytes=", sizeof(TypeInfo::DependentQualifiedNameRecord),
			  ", estimated cold storage=",
			  getDependentQualifiedNameRecordCount() * sizeof(TypeInfo::DependentQualifiedNameRecord),
			  " bytes");
	FLASH_LOG(General, Info, "  gTypeInfoTemplateArgLists: entries=",
			  getTypeInfoTemplateArgsCount(),
			  ", list_bytes=", sizeof(TemplateArgInfoVector),
			  ", estimated cold storage=",
			  getTypeInfoTemplateArgsCount() * sizeof(TemplateArgInfoVector),
			  " bytes");
	FLASH_LOG(General, Info, "  gTypeInfoTemplateArgLists interning: store_calls=",
			  gTypeInfoTemplateArgListInternStats.store_calls,
			  ", intern_hits=", gTypeInfoTemplateArgListInternStats.intern_hits,
			  ", unique_lists=", getTypeInfoTemplateArgsCount(),
			  ", dedup_rate=",
			  (gTypeInfoTemplateArgListInternStats.store_calls > 0
				   ? (100.0 * gTypeInfoTemplateArgListInternStats.intern_hits) /
						 static_cast<double>(gTypeInfoTemplateArgListInternStats.store_calls)
				   : 0.0),
			  "%, hash_filters=", gTypeInfoTemplateArgListInternStats.hash_filters,
			  ", equality_checks=", gTypeInfoTemplateArgListInternStats.equality_checks);
	FLASH_LOG(General, Info, "  gTypeInfoTemplateArgLists size histogram: 1=",
			  gTypeInfoTemplateArgListInternStats.size_histogram[1],
			  ", 2=", gTypeInfoTemplateArgListInternStats.size_histogram[2],
			  ", 3=", gTypeInfoTemplateArgListInternStats.size_histogram[3],
			  ", 4=", gTypeInfoTemplateArgListInternStats.size_histogram[4],
			  ", 5=", gTypeInfoTemplateArgListInternStats.size_histogram[5],
			  ", 6=", gTypeInfoTemplateArgListInternStats.size_histogram[6],
			  ", 7=", gTypeInfoTemplateArgListInternStats.size_histogram[7],
			  ", 8+=", gTypeInfoTemplateArgListInternStats.size_histogram[8]);
	FLASH_LOG(General, Info, "  gTypeInfoTemplateArgLists intern buckets: size1=",
			  gTypeInfoTemplateArgListsBySize[0].size(),
			  ", size2=", gTypeInfoTemplateArgListsBySize[1].size(),
			  ", size3=", gTypeInfoTemplateArgListsBySize[2].size(),
			  ", size4=", gTypeInfoTemplateArgListsBySize[3].size(),
			  ", overflow=", gTypeInfoTemplateArgListsBySizeOverflow.size());
	FLASH_LOG(General, Info, "  gTemplateArgInfoColdPayloads: entries=",
			  getTemplateArgInfoColdPayloadCount(),
			  ", payload_bytes=", sizeof(TypeInfo::TemplateArgInfoColdPayload),
			  ", estimated cold storage=",
			  getTemplateArgInfoColdPayloadCount() * sizeof(TypeInfo::TemplateArgInfoColdPayload),
			  " bytes");
	FLASH_LOG(General, Info, "  gInstantiationContexts: entries=",
			  getInstantiationContextCount(),
			  ", context_bytes=", sizeof(TypeInfo::InstantiationContext),
			  ", estimated cold storage=",
			  getInstantiationContextCount() * sizeof(TypeInfo::InstantiationContext),
			  " bytes");
	FLASH_LOG(General, Info, "  gStructTypeInfos: entries=",
			  getStructTypeInfoCount(),
			  ", struct_bytes=", sizeof(StructTypeInfo),
			  ", estimated cold storage=",
			  getStructTypeInfoCount() * sizeof(StructTypeInfo),
			  " bytes");
	FLASH_LOG(General, Info, "  gEnumTypeInfos: entries=",
			  getEnumTypeInfoCount(),
			  ", enum_bytes=", sizeof(EnumTypeInfo),
			  ", estimated cold storage=",
			  getEnumTypeInfoCount() * sizeof(EnumTypeInfo),
			  " bytes");

	// Break down entries by category
	size_t cat_struct = 0, cat_enum = 0, cat_alias = 0, cat_native = 0, cat_other = 0;
	for (size_t i = 0; i < type_info_count; ++i) {
		TypeCategory cat = gTypeInfo[i].typeEnum();
		switch (cat) {
		case TypeCategory::Struct: ++cat_struct; break;
		case TypeCategory::Enum:   ++cat_enum;   break;
		case TypeCategory::TypeAlias: ++cat_alias; break;
		case TypeCategory::Invalid: break;  // slot 0 sentinel, skip
		default:
			// Native scalar types are registered in gNativeTypes
			if (gNativeTypes.count(cat)) {
				++cat_native;
			} else {
				++cat_other;
			}
			break;
		}
	}
	FLASH_LOG(General, Info, "  gTypeInfo breakdown: struct=", cat_struct,
			  ", enum=", cat_enum, ", alias=", cat_alias,
			  ", native=", cat_native, ", other/template=", cat_other);
	FLASH_LOG(General, Info, "  gTypeInfo storage growth: block_allocs=", gTypeInfoBlockGrowthEvents.size(),
			  ", block_bytes_allocated=", gTypeInfoAllocatorCounters.element_allocated_bytes,
			  ", peak_live_block_bytes=", gTypeInfoAllocatorCounters.element_peak_live_bytes,
			  ", deque_map_expansions=", gTypeInfoDequeMapGrowthEvents.size(),
			  ", deque_map_bytes_allocated=", gTypeInfoAllocatorCounters.map_allocated_bytes,
			  ", peak_live_deque_map_bytes=", gTypeInfoAllocatorCounters.map_peak_live_bytes);
	for (const auto& event : gTypeInfoDequeMapGrowthEvents) {
		FLASH_LOG(General, Info, "    gTypeInfo deque-map: reason=", event.reason,
				  ", size=", event.size_before, "->", event.size_after,
				  ", alloc_calls+=", event.alloc_calls_delta,
				  ", bytes+=", event.allocated_bytes_delta,
				  ", live_map_bytes=", event.live_bytes_after);
	}

	// --- gTypesByName (name-lookup map) ---
	size_t name_map_entries  = gTypesByName.size();
	size_t name_map_buckets  = gTypesByName.bucket_count();
	double name_map_load     = name_map_buckets > 0
		? static_cast<double>(name_map_entries) / static_cast<double>(name_map_buckets)
		: 0.0;
	size_t name_map_max_bucket = 0;
	for (size_t b = 0; b < name_map_buckets; ++b) {
		size_t len = gTypesByName.bucket_size(b);
		if (len > name_map_max_bucket) {
			name_map_max_bucket = len;
		}
	}
	FLASH_LOG(General, Info, "  gTypesByName (name-lookup map): entries=", name_map_entries,
			  ", buckets=", name_map_buckets,
			  ", load_factor=", std::fixed, std::setprecision(3), name_map_load,
			  ", max_bucket_len=", name_map_max_bucket);
	FLASH_LOG(General, Info, "  gTypesByName growth: insert_attempts=", gTypesByNameInsertAttempts,
			  ", unique_inserts=", gTypesByNameInserted,
			  ", duplicate_inserts=", gTypesByNameDuplicateInserts,
			  ", peak_size=", gTypesByNamePeakSize,
			  ", peak_buckets=", gTypesByNamePeakBuckets,
			  ", rehashes=", gTypesByNameRehashEvents.size());
	for (const auto& event : gTypesByNameRehashEvents) {
		FLASH_LOG(General, Info, "    gTypesByName rehash: reason=", event.reason,
				  ", size=", event.size_before, "->", event.size_after,
				  ", buckets=", event.buckets_before, "->", event.buckets_after);
	}

	// --- gNativeTypes ---
	FLASH_LOG(General, Info, "  gNativeTypes (native-type map): entries=", gNativeTypes.size());
}

void initialize_native_types() {
	// Initialize native types if not already done
	if (!gNativeTypes.empty()) {
		return;
	}

	// Index 0 is reserved as the null/invalid sentinel — TypeIndex::is_valid() returns
	// (index_ > 0), so gTypeInfo[0] must not be a real type. All real types start at 1.
	emplaceTypeInfoTracked("initialize_native_types:sentinel", StringTable::createStringHandle(""sv), TypeIndex{0, TypeCategory::Invalid}, 0);

	// Add basic native types
	auto& void_type = emplaceTypeInfoTracked("initialize_native_types:void", StringTable::createStringHandle("void"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Void}, 0);
	gNativeTypes[TypeCategory::Void] = &void_type;

	auto& bool_type = emplaceTypeInfoTracked("initialize_native_types:bool", StringTable::createStringHandle("bool"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Bool}, get_type_size_bits(TypeCategory::Bool));
	gNativeTypes[TypeCategory::Bool] = &bool_type;

	auto& char_type = emplaceTypeInfoTracked("initialize_native_types:char", StringTable::createStringHandle("char"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Char}, get_type_size_bits(TypeCategory::Char));
	gNativeTypes[TypeCategory::Char] = &char_type;

	auto& wchar_type = emplaceTypeInfoTracked("initialize_native_types:wchar_t", StringTable::createStringHandle("wchar_t"sv), TypeIndex{gTypeInfo.size(), TypeCategory::WChar}, get_wchar_size_bits());
	gNativeTypes[TypeCategory::WChar] = &wchar_type;

	auto& char8_type = emplaceTypeInfoTracked("initialize_native_types:char8_t", StringTable::createStringHandle("char8_t"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Char8}, get_type_size_bits(TypeCategory::Char8));
	gNativeTypes[TypeCategory::Char8] = &char8_type;

	auto& char16_type = emplaceTypeInfoTracked("initialize_native_types:char16_t", StringTable::createStringHandle("char16_t"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Char16}, get_type_size_bits(TypeCategory::Char16));
	gNativeTypes[TypeCategory::Char16] = &char16_type;

	auto& char32_type = emplaceTypeInfoTracked("initialize_native_types:char32_t", StringTable::createStringHandle("char32_t"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Char32}, get_type_size_bits(TypeCategory::Char32));
	gNativeTypes[TypeCategory::Char32] = &char32_type;

	auto& uchar_type = emplaceTypeInfoTracked("initialize_native_types:uchar", StringTable::createStringHandle("uchar"sv), TypeIndex{gTypeInfo.size(), TypeCategory::UnsignedChar}, get_type_size_bits(TypeCategory::UnsignedChar));
	gNativeTypes[TypeCategory::UnsignedChar] = &uchar_type;

	auto& short_type = emplaceTypeInfoTracked("initialize_native_types:short", StringTable::createStringHandle("short"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Short}, get_type_size_bits(TypeCategory::Short));
	gNativeTypes[TypeCategory::Short] = &short_type;

	auto& ushort_type = emplaceTypeInfoTracked("initialize_native_types:ushort", StringTable::createStringHandle("ushort"sv), TypeIndex{gTypeInfo.size(), TypeCategory::UnsignedShort}, get_type_size_bits(TypeCategory::UnsignedShort));
	gNativeTypes[TypeCategory::UnsignedShort] = &ushort_type;

	auto& int_type = emplaceTypeInfoTracked("initialize_native_types:int", StringTable::createStringHandle("int"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Int}, get_type_size_bits(TypeCategory::Int));
	gNativeTypes[TypeCategory::Int] = &int_type;

	auto& uint_type = emplaceTypeInfoTracked("initialize_native_types:uint", StringTable::createStringHandle("uint"sv), TypeIndex{gTypeInfo.size(), TypeCategory::UnsignedInt}, get_type_size_bits(TypeCategory::UnsignedInt));
	gNativeTypes[TypeCategory::UnsignedInt] = &uint_type;

	auto& long_type = emplaceTypeInfoTracked("initialize_native_types:long", StringTable::createStringHandle("long"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Long}, get_type_size_bits(TypeCategory::Long));
	gNativeTypes[TypeCategory::Long] = &long_type;

	auto& ulong_type = emplaceTypeInfoTracked("initialize_native_types:ulong", StringTable::createStringHandle("ulong"sv), TypeIndex{gTypeInfo.size(), TypeCategory::UnsignedLong}, get_type_size_bits(TypeCategory::UnsignedLong));
	gNativeTypes[TypeCategory::UnsignedLong] = &ulong_type;

	auto& longlong_type = emplaceTypeInfoTracked("initialize_native_types:longlong", StringTable::createStringHandle("longlong"sv), TypeIndex{gTypeInfo.size(), TypeCategory::LongLong}, get_type_size_bits(TypeCategory::LongLong));
	gNativeTypes[TypeCategory::LongLong] = &longlong_type;

	auto& ulonglong_type = emplaceTypeInfoTracked("initialize_native_types:ulonglong", StringTable::createStringHandle("ulonglong"sv), TypeIndex{gTypeInfo.size(), TypeCategory::UnsignedLongLong}, get_type_size_bits(TypeCategory::UnsignedLongLong));
	gNativeTypes[TypeCategory::UnsignedLongLong] = &ulonglong_type;

	auto& float_type = emplaceTypeInfoTracked("initialize_native_types:float", StringTable::createStringHandle("float"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Float}, get_type_size_bits(TypeCategory::Float));
	gNativeTypes[TypeCategory::Float] = &float_type;

	auto& double_type = emplaceTypeInfoTracked("initialize_native_types:double", StringTable::createStringHandle("double"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Double}, get_type_size_bits(TypeCategory::Double));
	gNativeTypes[TypeCategory::Double] = &double_type;

	auto& longdouble_type = emplaceTypeInfoTracked("initialize_native_types:longdouble", StringTable::createStringHandle("longdouble"sv), TypeIndex{gTypeInfo.size(), TypeCategory::LongDouble}, get_type_size_bits(TypeCategory::LongDouble));
	gNativeTypes[TypeCategory::LongDouble] = &longdouble_type;

	auto& auto_type = emplaceTypeInfoTracked("initialize_native_types:auto", StringTable::createStringHandle("auto"sv), TypeIndex{gTypeInfo.size(), TypeCategory::Auto}, 0);
	gNativeTypes[TypeCategory::Auto] = &auto_type;

	auto& decltype_auto_type = emplaceTypeInfoTracked("initialize_native_types:decltype(auto)", StringTable::createStringHandle("decltype(auto)"sv), TypeIndex{gTypeInfo.size(), TypeCategory::DeclTypeAuto}, 0);
	gNativeTypes[TypeCategory::DeclTypeAuto] = &decltype_auto_type;

	auto& function_pointer_type = emplaceTypeInfoTracked("initialize_native_types:function_pointer", StringTable::createStringHandle("function_pointer"sv), TypeIndex{gTypeInfo.size(), TypeCategory::FunctionPointer}, get_type_size_bits(TypeCategory::FunctionPointer));
	gNativeTypes[TypeCategory::FunctionPointer] = &function_pointer_type;

	auto& member_function_pointer_type = emplaceTypeInfoTracked("initialize_native_types:member_function_pointer", StringTable::createStringHandle("member_function_pointer"sv), TypeIndex{gTypeInfo.size(), TypeCategory::MemberFunctionPointer}, get_type_size_bits(TypeCategory::MemberFunctionPointer));
	gNativeTypes[TypeCategory::MemberFunctionPointer] = &member_function_pointer_type;

	// Register GCC builtin types used by libstdc++ headers
	// __builtin_va_list is the compiler's internal va_list type (a struct array on x86-64).
	// We register it as a user-defined type so lookupTypeInCurrentContext finds it,
	// allowing declarations like '__builtin_va_list args;' to parse correctly.
	auto va_list_handle = StringTable::createStringHandle("__builtin_va_list"sv);
	auto& va_list_type_info = emplaceTypeInfoTracked("initialize_native_types:__builtin_va_list", va_list_handle, TypeIndex{gTypeInfo.size(), TypeCategory::UserDefined}, 64); // Pointer-sized opaque handle
	emplaceTypeNameTracked("initialize_native_types:__builtin_va_list", va_list_handle, &va_list_type_info);

	auto gnuc_va_list_handle = StringTable::createStringHandle("__gnuc_va_list"sv);
	auto& gnuc_va_list_type_info = emplaceTypeInfoTracked("initialize_native_types:__gnuc_va_list", gnuc_va_list_handle, TypeIndex{gTypeInfo.size(), TypeCategory::UserDefined}, 64);
	emplaceTypeNameTracked("initialize_native_types:__gnuc_va_list", gnuc_va_list_handle, &gnuc_va_list_type_info);
}

int get_integer_rank(TypeCategory type) {
	// C++20 integer conversion rank (higher rank = larger type)
	// [conv.rank] specifies the conversion rank:
	// - bool has the lowest rank
	// - signed char/unsigned char have the same rank (less than short)
	// - short/unsigned short have the same rank (less than int)
	// - int/unsigned int have the same rank
	// - long/unsigned long have the same rank
	// - long long/unsigned long long have the highest standard integer rank
	switch (type) {
	case TypeCategory::Bool:
		return 0; // Bool has lowest rank
	case TypeCategory::Char:
	case TypeCategory::UnsignedChar:
		return 1;
	case TypeCategory::Short:
	case TypeCategory::UnsignedShort:
		return 2;
	case TypeCategory::Int:
	case TypeCategory::UnsignedInt:
		return 3;
	case TypeCategory::Long:
	case TypeCategory::UnsignedLong:
		return 4;
	case TypeCategory::LongLong:
	case TypeCategory::UnsignedLongLong:
		return 5;
	case TypeCategory::Char8:
		return 1; // Same rank as unsigned char
	case TypeCategory::Char16:
		return 2; // Same rank as uint_least16_t (short)
	case TypeCategory::Char32:
		return 3; // Same rank as uint_least32_t (int)
	case TypeCategory::WChar:
		// wchar_t rank is target-dependent: 16-bit on LLP64/Windows x64 (rank 2), 32-bit on LP64/Unix-like systems (rank 3)
		return (g_target_data_model == TargetDataModel::LLP64) ? 2 : 3;
	default:
		return -1; // Invalid/unknown type
	}
}

int get_floating_point_rank(TypeCategory type) {
	// Floating-point conversion rank (higher rank = larger type)
	switch (type) {
	case TypeCategory::Float:
		return 1;
	case TypeCategory::Double:
		return 2;
	case TypeCategory::LongDouble:
		return 3;
	default:
		return 0;
	}
}

int get_type_size_bits(TypeCategory cat) {
	switch (cat) {
	case TypeCategory::Bool:
		return 8;
	case TypeCategory::Char:
	case TypeCategory::UnsignedChar:
	case TypeCategory::Char8: // char8_t is always 8 bits
		return 8;
	case TypeCategory::Char16: // char16_t is always 16 bits
		return 16;
	case TypeCategory::Char32: // char32_t is always 32 bits
		return 32;
	case TypeCategory::WChar:
		return get_wchar_size_bits(); // Target-dependent: 16 bits (LLP64) or 32 bits (LP64)
	case TypeCategory::Short:
	case TypeCategory::UnsignedShort:
		return 16;
	case TypeCategory::Int:
	case TypeCategory::UnsignedInt:
		return 32;
	case TypeCategory::Long:
	case TypeCategory::UnsignedLong:
		return get_long_size_bits(); // Target-dependent: 32 bits (LLP64) or 64 bits (LP64)
	case TypeCategory::LongLong:
	case TypeCategory::UnsignedLongLong:
		return 64;
	case TypeCategory::Float:
		return 32;
	case TypeCategory::Double:
		return 64;
	case TypeCategory::LongDouble:
		// The Microsoft x64 ABI represents long double exactly like double.
		// SysV targets retain the compiler's x87 extended-precision model.
		return g_target_data_model == TargetDataModel::LLP64 ? 64 : 80;
	case TypeCategory::Enum:
		// Fallback only: when code still carries TypeCategory::Enum but lost the concrete
		// enum metadata, assume the common default underlying type (int, 32 bits).
		// This is expected only for still-buggy dependent/template instantiation paths;
		// normal enum sizing should come from the enum's TypeIndex/fallback_size_bits_.
		return 32;
	case TypeCategory::FunctionPointer:
	case TypeCategory::MemberFunctionPointer:
	case TypeCategory::MemberObjectPointer:
	case TypeCategory::Nullptr:
		return 64; // Function/member pointers and nullptr_t are 64-bit (sizeof(void*))
	case TypeCategory::TypeAlias:
		return 0; // Aliases have no intrinsic size; use the resolved type instead
	default:
		return 0;
	}
}

TypeCategory promote_integer_type(TypeCategory type) {
	// C++ integer promotion rules: bool, char, and short promote to int
	switch (type) {
	case TypeCategory::Bool:
	case TypeCategory::Char:
	case TypeCategory::Short:
	case TypeCategory::Char8: // char8_t (8-bit unsigned) promotes to int
	case TypeCategory::Char16: // char16_t (16-bit unsigned) promotes to int
		return TypeCategory::Int;
	case TypeCategory::UnsignedChar:
	case TypeCategory::UnsignedShort:
		// If int can represent all values of the original type, promote to int
		// Otherwise promote to unsigned int (but for char/short, int is always sufficient)
		return TypeCategory::Int;
	case TypeCategory::WChar:
		// The supported Windows and Linux target models use wchar_t underlying
		// types whose complete ranges are representable by int.
		return TypeCategory::Int;
	case TypeCategory::Char32:
		// char32_t uses a 32-bit unsigned underlying type, which promotes to
		// unsigned int because int cannot represent its full range.
		return TypeCategory::UnsignedInt;
	default:
		// Types int and larger don't get promoted
		return type;
	}
}

// Helper function to get the unsigned version of an integer type
static TypeCategory get_unsigned_version(TypeCategory type) {
	switch (type) {
	case TypeCategory::Char:
	case TypeCategory::UnsignedChar:
		return TypeCategory::UnsignedChar;
	case TypeCategory::Short:
	case TypeCategory::UnsignedShort:
		return TypeCategory::UnsignedShort;
	case TypeCategory::Int:
	case TypeCategory::UnsignedInt:
		return TypeCategory::UnsignedInt;
	case TypeCategory::Long:
	case TypeCategory::UnsignedLong:
		return TypeCategory::UnsignedLong;
	case TypeCategory::LongLong:
	case TypeCategory::UnsignedLongLong:
		return TypeCategory::UnsignedLongLong;
	default:
		return type; // Keep as-is for non-integer types
	}
}

// Check if a signed type can represent all values of an unsigned type
// This depends on platform-specific type sizes.
// Per C++20 [conv.rank], a signed type can represent all values of an unsigned type
// only if the signed type has strictly more bits. When bits are equal, the signed
// type cannot represent the upper half of the unsigned range (since half its range is negative).
// Example: signed long (64 bits) can represent all unsigned int (32 bits) values
// because max(long) = 2^63-1 > max(uint) = 2^32-1.
// But: signed int (32 bits) CANNOT represent all unsigned int (32 bits) values
// because max(int) = 2^31-1 < max(uint) = 2^32-1.
static bool can_represent_all_values(TypeCategory signed_type, TypeCategory unsigned_type) {
	// Get the bit sizes for comparison
	int signed_bits = get_type_size_bits(signed_type);
	int unsigned_bits = get_type_size_bits(unsigned_type);

	// Strictly greater means all values can be represented
	return signed_bits > unsigned_bits;
}

TypeCategory get_common_type(TypeCategory left, TypeCategory right) {
	// C++20 usual arithmetic conversions [conv.arith]

	// Floating-point types have higher precedence than integer types
	bool left_is_fp = isFloatingPointType(left);
	bool right_is_fp = isFloatingPointType(right);

	if (left_is_fp && right_is_fp) {
		// Both floating-point: higher rank wins
		int left_fp_rank = get_floating_point_rank(left);
		int right_fp_rank = get_floating_point_rank(right);
		return (left_fp_rank > right_fp_rank) ? left : right;
	}

	if (left_is_fp) {
		return left; // Floating-point wins over integer
	}

	if (right_is_fp) {
		return right; // Floating-point wins over integer
	}

	// Both are integer types: apply integer promotions first
	// This handles bool -> int, char -> int, short -> int, unsigned char/short -> int
	left = promote_integer_type(left);
	right = promote_integer_type(right);

	// After promotion, check if types are the same
	if (left == right) {
		return left;
	}

	// Get signedness and ranks
	auto is_unsigned_integer_category = [](TypeCategory type) {
		switch (type) {
		case TypeCategory::UnsignedChar:
		case TypeCategory::UnsignedShort:
		case TypeCategory::UnsignedInt:
		case TypeCategory::UnsignedLong:
		case TypeCategory::UnsignedLongLong:
		case TypeCategory::Char8:
		case TypeCategory::Char16:
		case TypeCategory::Char32:
			return true;
		case TypeCategory::WChar:
			return g_target_data_model == TargetDataModel::LLP64;
		default:
			return false;
		}
	};
	bool left_unsigned = is_unsigned_integer_category(left);
	bool right_unsigned = is_unsigned_integer_category(right);
	int left_rank = get_integer_rank(left);
	int right_rank = get_integer_rank(right);

	// Case 1: Same signedness - higher rank wins
	if (left_unsigned == right_unsigned) {
		return (left_rank > right_rank) ? left : right;
	}

	// Case 2: One is signed, one is unsigned - apply C++20 rules
	// Identify which is signed and which is unsigned
	TypeCategory signed_type = left_unsigned ? right : left;
	TypeCategory unsigned_type = left_unsigned ? left : right;
	int signed_rank = left_unsigned ? right_rank : left_rank;
	int unsigned_rank = left_unsigned ? left_rank : right_rank;

	// Rule 1: If unsigned type's rank >= signed type's rank, convert to unsigned
	if (unsigned_rank >= signed_rank) {
		return unsigned_type;
	}

	// Rule 2: If signed type can represent all values of unsigned type, convert to signed
	if (can_represent_all_values(signed_type, unsigned_type)) {
		return signed_type;
	}

	// Rule 3: Convert both to unsigned version of the signed type
	return get_unsigned_version(signed_type);
}

// Helper function to get CV-qualifier string
static std::string cv_qualifier_to_string(CVQualifier cv) {
	std::string result;
	if ((static_cast<uint8_t>(cv) & static_cast<uint8_t>(CVQualifier::Const)) != 0) {
		result += "const";
	}
	if ((static_cast<uint8_t>(cv) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0) {
		if (!result.empty())
			result += " ";
		result += "volatile";
	}
	return result;
}

// Render one FunctionType (a callable's return or parameter) as its specifier
// spelling. Shared by the readable renderer below so function and member
// pointer types are described by their signature instead of their category.
static std::string readableFunctionComponent(const FunctionType& type) {
	TypeSpecifierNode spec(type.type_index, TypeQualifier::None, 0, Token{}, type.cv_qualifier);
	if (type.type_entity) {
		spec.set_type_entity(type.type_entity);
	}
	spec.set_reference_qualifier(type.reference_qualifier);
	for (const CVQualifier pointer_cv : type.pointer_qualifiers) {
		spec.add_pointer_level(pointer_cv);
	}
	if (type.member_class_name.isValid()) {
		spec.set_member_class_name(type.member_class_name);
	}
	if (!type.array_dimensions.empty()) {
		if (type.pointee_array_declarator) {
			spec.set_pointee_array_declarator(true);
			spec.set_pointee_array_dimensions(type.array_dimensions);
		} else {
			spec.set_array_dimensions(type.array_dimensions);
		}
	}
	return spec.getReadableString();
}

// Render a function, function-pointer, or member-function-pointer specifier
// from its callable signature: return type, declarator, parameters, and
// cv/ref/noexcept qualifiers.
static std::string readableFunctionDeclarator(const TypeSpecifierNode& node, const FunctionSignature& signature) {
	std::string result = readableFunctionComponent(signature.return_type());
	result += " ";
	const bool is_member_pointer = node.category() == TypeCategory::MemberFunctionPointer;
	const bool is_function_pointer = node.category() == TypeCategory::FunctionPointer;
	if (is_member_pointer) {
		result += "(";
		if (node.has_member_class()) {
			result += StringTable::getStringView(node.member_class_name());
		}
		result += "::*";
	} else if (is_function_pointer) {
		result += "(*";
	}
	for (const PointerLevel& pointer_level : node.pointer_levels()) {
		const std::string pointer_cv = cv_qualifier_to_string(pointer_level.cv_qualifier);
		if (!pointer_cv.empty()) {
			result += " " + pointer_cv;
		}
	}
	if (is_member_pointer || is_function_pointer) {
		result += ")";
	}
	result += "(";
	const std::span<const FunctionType> parameters = signature.parameter_types();
	for (size_t index = 0; index < parameters.size(); ++index) {
		if (index != 0) {
			result += ", ";
		}
		result += readableFunctionComponent(parameters[index]);
	}
	if (signature.is_variadic) {
		result += parameters.empty() ? "..." : ", ...";
	}
	result += ")";
	if (signature.is_const) {
		result += " const";
	}
	if (signature.is_volatile) {
		result += " volatile";
	}
	if (signature.function_reference_qualifier == ReferenceQualifier::LValueReference) {
		result += " &";
	} else if (signature.function_reference_qualifier == ReferenceQualifier::RValueReference) {
		result += " &&";
	}
	if (signature.is_noexcept) {
		result += " noexcept";
	}
	return result;
}

std::string TypeSpecifierNode::getReadableString() const {
	if (has_function_signature() && function_signature().hasStructuredTypes() &&
		(category() == TypeCategory::Function || category() == TypeCategory::FunctionPointer ||
		 category() == TypeCategory::MemberFunctionPointer)) {
		return readableFunctionDeclarator(*this, function_signature());
	}

	std::ostringstream oss;

	// Start with base type CV-qualifiers
	std::string base_cv = cv_qualifier_to_string(cv_qualifier_);
	if (!base_cv.empty()) {
		oss << base_cv << " ";
	}

	// Add sign qualifier if present
	if (qualifier_ == TypeQualifier::Unsigned) {
		oss << "unsigned ";
	} else if (qualifier_ == TypeQualifier::Signed) {
		oss << "signed ";
	}

	// Add base type name
	std::string_view name = getTypeName(category());
	if (!name.empty()) {
		oss << name;
	} else {
		// getTypeName returns "" for non-primitive types; provide fallback names
		switch (category()) {
		case TypeCategory::UserDefined:
			oss << "user_defined";
			break;
		case TypeCategory::Auto:
			oss << "auto";
			break;
		case TypeCategory::DeclTypeAuto:
			oss << "decltype(auto)";
			break;
		case TypeCategory::Function:
			oss << "function";
			break;
		case TypeCategory::Struct:
			oss << "struct";
			break;
		case TypeCategory::Enum:
			oss << "enum";
			break;
		case TypeCategory::TypeAlias:
			oss << "type_alias";
			break;
		case TypeCategory::FunctionPointer:
			oss << "function_pointer";
			break;
		case TypeCategory::MemberFunctionPointer:
			oss << "member_function_pointer";
			break;
		case TypeCategory::MemberObjectPointer:
			oss << "member_object_pointer";
			break;
		case TypeCategory::Nullptr:
			oss << "nullptr_t";
			break;
		case TypeCategory::Template:
			oss << "template";
			break;
		case TypeCategory::Invalid:
			oss << "invalid";
			break;
		default:
			oss << "unknown";
			break;
		}
	}

	// Add pointer levels
	for (const auto& ptr_level : pointer_levels_) {
		oss << "*";
		std::string ptr_cv = cv_qualifier_to_string(ptr_level.cv_qualifier);
		if (!ptr_cv.empty()) {
			oss << " " << ptr_cv;
		}
	}

	// Add array dimensions (e.g. "char[5]" or "int[3][4]")
	for (const size_t dim : array_dimensions_) {
		oss << "[" << dim << "]";
	}

	// Add reference qualifier if present
	if (reference_qualifier_ == ReferenceQualifier::LValueReference) {
		oss << "&";
	} else if (reference_qualifier_ == ReferenceQualifier::RValueReference) {
		oss << "&&";
	}

	return oss.str();
}

// StructTypeInfo method implementations

EntityId StructTypeInfo::typeEntity() const {
	if (declaration_node != nullptr && declaration_node->has_entity_id()) {
		return declaration_node->entity_id();
	}
	return EntityId{};
}

void StructTypeInfo::classifyParticipation(StructEntityParticipation participation) {
	if (participation == StructEntityParticipation::Unclassified) {
		throw InternalError("StructTypeInfo cannot transition back to Unclassified participation");
	}
	if (entity_participation == participation) {
		return;
	}

	const bool can_promote_probe =
		entity_participation == StructEntityParticipation::Unclassified ||
		entity_participation == StructEntityParticipation::LookupProbe ||
		entity_participation == StructEntityParticipation::ShapeOnly;
	const bool promotes_to_program =
		participation == StructEntityParticipation::ProgramEntity ||
		participation == StructEntityParticipation::NestedProgramEntity;
	const bool refines_program_nesting =
		entity_participation == StructEntityParticipation::ProgramEntity &&
		participation == StructEntityParticipation::NestedProgramEntity;
	const bool materializes_shape_as_probe =
		entity_participation == StructEntityParticipation::ShapeOnly &&
		participation == StructEntityParticipation::LookupProbe;
	if ((can_promote_probe && promotes_to_program) ||
		(entity_participation == StructEntityParticipation::Unclassified) ||
		refines_program_nesting || materializes_shape_as_probe) {
		journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
		entity_participation = participation;
		return;
	}

	throw InternalError("Invalid StructTypeInfo participation transition");
}

void StructTypeInfo::markSemaReady() {
	if (!isProgramEntity()) {
		throw InternalError("Only program class entities can become sema-ready for codegen");
	}
	if (semantic_readiness != StructSemanticReadiness::SemaReady) {
		journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
	}
	semantic_readiness = StructSemanticReadiness::SemaReady;
}

const StructMemberFunction* StructTypeInfo::findDefaultConstructor() const {
	for (const auto& func : member_functions) {
		if (func.is_constructor) {
			// Check if it's a default constructor:
			// - Either has no parameters, OR
			// - All parameters have default values
			const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
			const auto& params = ctor_node.parameter_nodes();

			if (params.empty()) {
				// No parameters - this is a default constructor
				return &func;
			}

			// Check if all parameters have default values
			bool all_params_have_defaults = true;
			for (const auto& param : params) {
				if (param.is<DeclarationNode>()) {
					if (!param.as<DeclarationNode>().has_default_value()) {
						all_params_have_defaults = false;
						break;
					}
				} else {
					// Parameter is not a DeclarationNode - treat as not having a default
					all_params_have_defaults = false;
					break;
				}
			}

			if (all_params_have_defaults) {
				// All parameters have defaults - this can be called as a default constructor
				return &func;
			}
		}
	}
	return nullptr;
}

MemberOverloadCandidateVector4 StructTypeInfo::getConstructorsByParameterCount(
	size_t parameter_count,
	bool skip_implicit) const {
	MemberOverloadCandidateVector4 matches;
	bool hasNonImplicitMatch = false;
	for (const auto& func : member_functions) {
		if (!func.is_constructor) {
			continue;
		}
		if (!func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
		bool ctor_is_implicit = ctor_node.is_implicit() && !ctor_node.is_explicitly_defaulted();
		if (skip_implicit && ctor_is_implicit) {
			continue;
		}
		if (ctor_node.parameter_nodes().size() == parameter_count) {
			if (!ctor_is_implicit) {
				hasNonImplicitMatch = true;
			}
			matches.push_back(&func);
		}
	}

	if (!skip_implicit && hasNonImplicitMatch) {
		// Prefer user-declared constructors over implicit ones when both
		// match the same parameter count.
		MemberOverloadCandidateVector4 filtered_matches;
		for (const StructMemberFunction* match : matches) {
			const auto& ctor_node = match->function_decl.as<ConstructorDeclarationNode>();
			if (!ctor_node.is_implicit() || ctor_node.is_explicitly_defaulted()) {
				filtered_matches.push_back(match);
			}
		}
		return filtered_matches;
	}

	return matches;
}

bool StructTypeInfo::hasUserDefinedConstructor() const {
	for (const auto& func : member_functions) {
		if (!func.is_constructor)
			continue;
		const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
		if (ctor_node.is_implicit())
			continue;
		return true;
	}
	return false;
}

bool StructTypeInfo::hasUserDeclaredConstructor() const {
	if (has_deleted_constructor)
		return true;
	for (const auto& func : member_functions) {
		if (!func.is_constructor)
			continue;
		const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
		if (!ctor_node.is_implicit() || ctor_node.is_explicitly_defaulted())
			return true;
	}
	return false;
}

// Auto-extract is_noexcept and member qualifiers from the AST node stored in a
// StructMemberFunction. This centralises property propagation so that every
// addMemberFunction / addConstructor / addDestructor / addOperatorOverload call
// automatically picks up the flags — callers never need to do it manually.
// All parse and instantiation paths must set cv/ref qualifiers on the
// FunctionDeclarationNode before calling add*().
void StructTypeInfo::propagateAstProperties(StructMemberFunction& mf) {
	mf.conversion_target_type = {};
	if (const auto* fn = get_function_decl_node(mf.function_decl)) {
		OverloadableOperator derived_kind = overloadableOperatorFromFunctionName(StringTable::getStringView(mf.getName()));
		if (!isAssignOperator(mf.operator_kind) || mf.operator_kind == OverloadableOperator::None) {
			mf.operator_kind = derived_kind;
		}
		mf.is_noexcept = fn->is_noexcept();
		mf.is_explicit = fn->is_explicit();
		mf.ref_qualifier = fn->function_reference_qualifier();
		// Auto-derive cv_qualifier from the stored const/volatile member function flags.
		// Parse paths set these flags before addMemberFunction / addOperatorOverload.
		const bool is_c = fn->is_const_member_function();
		const bool is_v = fn->is_volatile_member_function();
		if (is_c && is_v)
			mf.cv_qualifier = CVQualifier::ConstVolatile;
		else if (is_c)
			mf.cv_qualifier = CVQualifier::Const;
		else if (is_v)
			mf.cv_qualifier = CVQualifier::Volatile;
		else
			mf.cv_qualifier = CVQualifier::None;

		if (!mf.is_constructor &&
			!mf.is_destructor &&
			mf.operator_kind == OverloadableOperator::None &&
			StringTable::getStringView(mf.getName()).starts_with("operator ")) {
			const ASTNode& type_node = fn->decl_node().type_node();
			if (type_node.is<TypeSpecifierNode>()) {
				mf.conversion_target_type = getCanonicalConversionTargetType(
					type_node.as<TypeSpecifierNode>());
			}
		}
	} else if (mf.function_decl.is<ConstructorDeclarationNode>()) {
		const auto& ctor = mf.function_decl.as<ConstructorDeclarationNode>();
		mf.is_noexcept = ctor.is_noexcept();
		mf.is_explicit = ctor.is_explicit();
	} else if (mf.function_decl.is<DestructorDeclarationNode>()) {
		const auto& dtor = mf.function_decl.as<DestructorDeclarationNode>();
		mf.is_noexcept = dtor.is_noexcept();
	}
}

// Helper to check if a parameter's type_index matches this struct's own type_index.
// Uses own_type_index_ cached by TypeInfo::setStructInfo() — no map lookup needed.
// For template instantiations (e.g., Wrapper<int>), also checks if the param_type_index
// refers to the base template pattern (e.g., Wrapper) that this struct was instantiated from,
// since self-referential parameters like operator=(const Wrapper&) may not have the
// instantiated type_index substituted.
void StructTypeInfo::addConstructor(ASTNode constructor_decl, AccessSpecifier access) {
	if (!constructor_decl.is<ConstructorDeclarationNode>()) {
		throw InternalError("StructTypeInfo::addConstructor requires a ConstructorDeclarationNode");
	}
	auto& declaration = constructor_decl.as<ConstructorDeclarationNode>();
	declaration.set_access(access);
	if (own_type_index_.has_value()) {
		declaration.set_owning_type_index(*own_type_index_);
	}
	journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
	auto& ctor = member_functions.emplace_back(getName(), constructor_decl, access, true, false);
	propagateAstProperties(ctor);
}

StructTypeInfo& TypeInfo::emplaceStructInfo(StringHandle n, AccessSpecifier default_acc, bool union_type,
											NamespaceHandle ns) {
	StructTypeInfo& info = gStructTypeInfos.emplace_back(n, default_acc, union_type, ns);
	info.own_type_index_ = type_index_;
	return info;
}

void TypeInfo::attachStructInfo(StructTypeInfo& info) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	if (struct_info_ != nullptr && struct_info_ != &info) {
		FlashCpp::gLazyMemberResolver.invalidateEntriesOwnedBy(type_index_);
	}
	info.own_type_index_ = type_index_;
	struct_info_ = &info;
}

StructTypeInfo& TypeInfo::createStructInfo(StringHandle n, AccessSpecifier default_acc, bool union_type,
										   NamespaceHandle ns) {
	StructTypeInfo& info = emplaceStructInfo(n, default_acc, union_type, ns);
	attachStructInfo(info);
	return info;
}

void TypeInfo::bindStructInfoOwnership() {
	if (struct_info_ == nullptr) {
		return;
	}
	struct_info_->own_type_index_ = type_index_;
	for (auto& member_func : struct_info_->member_functions) {
		if (member_func.is_constructor) {
			if (!member_func.function_decl.is<ConstructorDeclarationNode>()) {
				throw InternalError("Constructor member metadata does not contain a ConstructorDeclarationNode");
			}
			member_func.function_decl.as<ConstructorDeclarationNode>().set_owning_type_index(type_index_);
		}
	}
}

void TypeInfo::setStructInfo(StructTypeInfo info) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	if (struct_info_ != nullptr) {
		FlashCpp::gLazyMemberResolver.invalidateEntriesOwnedBy(type_index_);
	}
	info.own_type_index_ = type_index_;
	for (auto& member_func : info.member_functions) {
		if (member_func.is_constructor) {
			if (!member_func.function_decl.is<ConstructorDeclarationNode>()) {
				throw InternalError("Constructor member metadata does not contain a ConstructorDeclarationNode");
			}
			member_func.function_decl.as<ConstructorDeclarationNode>().set_owning_type_index(type_index_);
		}
	}
	struct_info_ = &gStructTypeInfos.push_back(std::move(info));
}

EnumTypeInfo& TypeInfo::createEnumInfo(StringHandle n, bool scoped) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	EnumTypeInfo& info = gEnumTypeInfos.emplace_back(n, scoped);
	fallback_size_bits_ = info.underlying_size.value;
	enum_info_ = &info;
	return info;
}

void TypeInfo::setEnumInfo(EnumTypeInfo info) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	fallback_size_bits_ = info.underlying_size.value;
	enum_info_ = &gEnumTypeInfos.push_back(std::move(info));
}

void TypeInfo::setInstantiationContext(TemplateParamNameVector param_names,
									   TemplateArgInfoVector param_args,
									   const InstantiationContext* parent) {
	setInstantiationContext(
		std::move(param_names),
		{},
		std::move(param_args),
		parent);
}

void TypeInfo::setInstantiationContext(TemplateParamNameVector param_names,
									   TemplateVector<TypeIndex, 4> parameter_type_indices,
									   TemplateArgInfoVector param_args,
									   const InstantiationContext* parent) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	InstantiationContext ctx;
	ctx.parent = parent;
	ctx.param_names = param_names;
	ctx.param_args_index = storeTypeInfoTemplateArgs(std::move(param_args));
	const auto& stored_param_args = getTypeInfoTemplateArgs(ctx.param_args_index);

	// Phase 5: Populate binding-based storage alongside legacy fields.
	// param_args may be a flattened pack list and can therefore be longer than
	// param_names in legacy callers. It can also be shorter when a trailing
	// parameter pack is empty: template<class T, class... Args> Foo<int>
	// has two names and one argument.
	if (stored_param_args.size() + 1 < param_names.size()) {
		StringBuilder error_builder;
		error_builder.append("TypeInfo::setInstantiationContext invalid size mismatch: param_names=");
		error_builder.append(param_names.size());
		error_builder.append(", param_args=");
		error_builder.append(stored_param_args.size());
		throw InternalError(std::string(error_builder.commit()));
	}
	const size_t estimated_binding_count = param_names.size();
	ctx.bindings.reserve(estimated_binding_count);

	size_t arg_index = 0;
	size_t name_index = 0;
	while (name_index < param_names.size()) {
		TemplateArgInfoSingleVector binding_args;
		const size_t binding_parameter_index = name_index;
		const StringHandle binding_name = param_names[name_index];
		if (arg_index < stored_param_args.size()) {
			binding_args.push_back(stored_param_args[arg_index]);
			++arg_index;
		}
		++name_index;
		while (name_index < param_names.size() &&
			   param_names[name_index] == binding_name &&
			   arg_index < stored_param_args.size()) {
			binding_args.push_back(stored_param_args[arg_index]);
			++arg_index;
			++name_index;
		}
		// Legacy callers may provide a flattened pack list where param_names has
		// one trailing pack parameter name and param_args carries every expanded
		// element. Preserve those elements by attaching the remaining args to the
		// final binding.
		if (name_index == param_names.size()) {
			while (arg_index < stored_param_args.size()) {
				binding_args.push_back(stored_param_args[arg_index]);
				++arg_index;
			}
		}
		if (binding_args.empty()) {
			TypeInfo::InstantiationContext::Binding empty_pack_binding;
			empty_pack_binding.name = binding_name;
			if (binding_parameter_index < parameter_type_indices.size()) {
				empty_pack_binding.parameter_type_index = parameter_type_indices[binding_parameter_index];
			}
			empty_pack_binding.kind = static_cast<uint8_t>(TemplateParameterKind::Type);
			empty_pack_binding.is_pack = true;
			ctx.bindings.push_back(std::move(empty_pack_binding));
			continue;
		}

		TypeInfo::InstantiationContext::Binding binding;
		binding.name = binding_name;
		if (binding_parameter_index < parameter_type_indices.size()) {
			binding.parameter_type_index = parameter_type_indices[binding_parameter_index];
		}
		binding.args = std::move(binding_args);
		TemplateParameterKind binding_kind = TemplateParameterKind::Type;
		if (binding.args.front().is_template_template_arg) {
			binding_kind = TemplateParameterKind::Template;
		} else if (binding.args.front().is_value) {
			binding_kind = TemplateParameterKind::NonType;
		}
		binding.kind = static_cast<uint8_t>(binding_kind);
		binding.is_pack = (binding.args.size() > 1);
		ctx.bindings.push_back(std::move(binding));
	}
	instantiation_context_index_ = storeInstantiationContext(std::move(ctx));
}

void TypeInfo::setInstantiationContextFromEnvironment(const TemplateEnvironment& environment, std::span<const TemplateParameterNode> params,
	const InstantiationContext* parent) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	if (environment.parent != nullptr) {
		throw InternalError("TypeInfo::setInstantiationContext requires a flattened template environment");
	}

	InstantiationContext ctx;
	ctx.parent = parent;
	ctx.bindings.reserve(environment.bindings.size());
	TemplateParamNameVector legacy_param_names;
	TemplateArgInfoVector legacy_param_args;
	size_t legacy_arg_count = 0;
	for (const TemplateBinding& binding : environment.bindings) {
		legacy_arg_count += binding.args.size();
	}
	legacy_param_names.reserve(legacy_arg_count);
	legacy_param_args.reserve(legacy_arg_count);

	for (const TemplateBinding& environment_binding : environment.bindings) {
		InstantiationContext::Binding binding;
		binding.name = environment_binding.name;
		binding.kind = static_cast<uint8_t>(environment_binding.kind);
		binding.is_pack = environment_binding.is_pack;
		for (const TemplateParameterNode& param : params) {
			if (param.nameHandle() == environment_binding.name) {
				binding.parameter_type_index = param.registered_type_index();
				break;
			}
		}
		binding.args.reserve(environment_binding.args.size());
		for (const TemplateTypeArg& arg : environment_binding.args) {
			TypeInfo::TemplateArgInfo arg_info = toTemplateArgInfo(arg);
			binding.args.push_back(arg_info);
			legacy_param_names.push_back(environment_binding.name);
			legacy_param_args.push_back(std::move(arg_info));
		}
		ctx.bindings.push_back(std::move(binding));
	}
	ctx.param_names = std::move(legacy_param_names);
	ctx.param_args_index = storeTypeInfoTemplateArgs(std::move(legacy_param_args));
	instantiation_context_index_ = storeInstantiationContext(std::move(ctx));
}

bool StructTypeInfo::isOwnTypeIndex(TypeIndex param_type_index) const {
	if (!own_type_index_.has_value())
		return false;

	constexpr size_t kMaxTypeAliasResolutionDepth = 8;

	auto resolveSemanticTypeIndex = [&](TypeIndex idx) {
		for (size_t depth = 0; depth < kMaxTypeAliasResolutionDepth; ++depth) {
			const TypeInfo* type_info = tryGetTypeInfo(idx);
			if (!type_info || !type_info->type_index_.is_valid()) {
				break;
			}
			if (type_info->type_index_ == idx) {
				break;
			}
			idx = type_info->type_index_;
		}
		return idx;
	};

	const TypeIndex own_type_index = resolveSemanticTypeIndex(*own_type_index_);
	const TypeIndex normalized_param_type_index = resolveSemanticTypeIndex(param_type_index);

	// Direct semantic match (works for non-template types and aliases forwarding to the same type).
	if (normalized_param_type_index == own_type_index) {
		return true;
	}

	if (own_type_index.index() >= gTypeInfo.size() || normalized_param_type_index.index() >= gTypeInfo.size()) {
		return false;
	}

	const TypeInfo& own_info = gTypeInfo[own_type_index.index()];
	const TypeInfo& param_info = gTypeInfo[normalized_param_type_index.index()];

	// Name-equivalent struct types are logically the same even when produced from different slots.
	if (own_info.name() == param_info.name()) {
		return true;
	}

	const auto namesPrimaryTemplate = [](const TypeInfo& instantiation, const TypeInfo& primary) {
		if (!instantiation.isTemplateInstantiation()) {
			return false;
		}
		StringHandle primary_name = instantiation.baseTemplateName();
		if (instantiation.sourceNamespace().isValid() &&
			!instantiation.sourceNamespace().isGlobal()) {
			primary_name = gNamespaceRegistry.buildQualifiedIdentifier(
				instantiation.sourceNamespace(),
				primary_name);
		}
		return primary_name == primary.name();
	};

	if (namesPrimaryTemplate(own_info, param_info) ||
		namesPrimaryTemplate(param_info, own_info)) {
		return true;
	}

	// Intentionally do NOT match different instantiations of the same template
	// (e.g., Wrapper<double> should not match Wrapper<int>).
	return false;
}

// ── Shared core for copy/move constructor lookup ────────────────────────
//
// Matches a constructor whose *first* parameter is a reference (lvalue or
// rvalue, selected by want_move) to the struct's own type.  Constructors
// with additional defaulted parameters also qualify (min-required == 1).
//
// This single helper replaces the two ad-hoc loops that previously lived in
// findCopyConstructor and findMoveConstructor, fixing two latent issues:
//   1. findCopyConstructor used is_reference() which matched rvalue-refs.
//   2. None of the finders accepted ctors with default arguments
//      (e.g. Foo(const Foo&, int = 0)).
const StructMemberFunction* StructTypeInfo::findSameTypeConstructorCore(
	bool want_move,
	bool include_implicit) const {
	for (const auto& func : member_functions) {
		if (!func.is_constructor || !func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}

		const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
		if (!include_implicit && ctor_node.is_implicit() && !ctor_node.is_explicitly_defaulted()) {
			continue;
		}

		const auto& params = ctor_node.parameter_nodes();
		if (params.empty() || !params[0].is<DeclarationNode>()) {
			continue;
		}

		// Accept ctors where only the first arg is required (rest have defaults).
		size_t min_required = computeMinRequiredArgs(params);
		if (min_required > 1) {
			continue;
		}

		const auto& param_decl = params[0].as<DeclarationNode>();
		const auto& param_type = param_decl.type_specifier_node();
		if (param_type.category() != TypeCategory::Struct || !isOwnTypeIndex(param_type.type_index())) {
			continue;
		}

		if (want_move) {
			if (param_type.is_rvalue_reference()) {
				return &func;
			}
		} else {
			if (param_type.is_lvalue_reference()) {
				return &func;
			}
		}
	}

	return nullptr;
}

const StructMemberFunction* StructTypeInfo::findCopyConstructor(bool include_implicit) const {
	return findSameTypeConstructorCore(/*want_move=*/false, include_implicit);
}

const StructMemberFunction* StructTypeInfo::findMoveConstructor(bool include_implicit) const {
	return findSameTypeConstructorCore(/*want_move=*/true, include_implicit);
}

CVQualifier sameTypeConstructorReferentCv(const ConstructorDeclarationNode& constructor) {
	const auto& parameters = constructor.parameter_nodes();
	if (parameters.empty() || !parameters.front().is<DeclarationNode>()) {
		throw InternalError("Same-type constructor has no declaration parameter");
	}
	return parameters.front().as<DeclarationNode>().type_specifier_node().cv_qualifier();
}

namespace {
bool referentIncludesConst(CVQualifier cv) {
	return (static_cast<uint8_t>(cv) & static_cast<uint8_t>(CVQualifier::Const)) != 0;
}

// A subobject copy taking M& is viable only for a mutable source. A defaulted
// copy taking const M& (or const volatile M&) must find a subobject copy whose
// referent carries at least the same qualifiers; an unqualified source keeps
// the historical behavior and accepts any accessible copy.
bool referentCoversSourceCv(CVQualifier referent, CVQualifier source) {
	const uint8_t required = static_cast<uint8_t>(source);
	return (static_cast<uint8_t>(referent) & required) == required;
}

bool isDeclaredCopyConstructor(const StructTypeInfo& struct_info, const ConstructorDeclarationNode& ctor) {
	if (ctor.has_template_parameters()) {
		return false;
	}
	const auto& parameters = ctor.parameter_nodes();
	if (parameters.empty() || !parameters.front().is<DeclarationNode>() || computeMinRequiredArgs(parameters) > 1) {
		return false;
	}
	const auto& parameter = parameters.front().as<DeclarationNode>().type_specifier_node();
	return parameter.category() == TypeCategory::Struct && parameter.is_lvalue_reference() &&
		!parameter.is_array() && parameter.runtime_pointer_depth() == 0 &&
		struct_info.isOwnTypeIndex(parameter.type_index());
}

// [class.copy.ctor]/8 only needs one copy constructor with a const referent,
// even when other non-const copy constructors are declared or deleted.
bool hasDeclaredCopyConstructor(const StructTypeInfo& struct_info, bool require_const_referent) {
	for (const StructMemberFunction& function : struct_info.member_functions) {
		if (!function.is_constructor || !function.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const auto& ctor = function.function_decl.as<ConstructorDeclarationNode>();
		if (isDeclaredCopyConstructor(struct_info, ctor) &&
			(!require_const_referent || referentIncludesConst(sameTypeConstructorReferentCv(ctor)))) {
			return true;
		}
	}
	for (const StructTypeInfo::DeletedConstructor& deleted : struct_info.deleted_constructors) {
		if (deleted.declaration == nullptr || !hasDeletedConstructorFlag(deleted.kind, DeletedConstructorFlags::Copy) ||
			!isDeclaredCopyConstructor(struct_info, *deleted.declaration)) {
			continue;
		}
		if (!require_const_referent || referentIncludesConst(sameTypeConstructorReferentCv(*deleted.declaration))) {
			return true;
		}
	}
	return false;
}

}

CVQualifier implicitCopyConstructorReferentCv(const StructTypeInfo& struct_info) {
	bool needs_mutable_referent = false;
	const StructWalkOptions options{StructWalkFlags::FollowMembers | StructWalkFlags::SkipInvalidChildren, StructWalkOrder::MembersFirst};
	walkStructSubobjects(&struct_info, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		// An explicitly declared copy constructor, including a deleted one,
		// fixes this subobject's signature. Its own subobjects cannot change it.
		if (hasDeclaredCopyConstructor(current, true)) {
			return StructWalkAction::SkipSubtree;
		}
		if (hasDeclaredCopyConstructor(current, false)) {
			needs_mutable_referent = true;
			return StructWalkAction::Stop;
		}
		// A user-declared move special member suppresses the implicit copy
		// constructor, but the deleted copy constructor still has the form
		// derived from this subobject's own subobjects, so keep walking.
		return StructWalkAction::Continue;
	});
	return needs_mutable_referent ? CVQualifier::None : CVQualifier::Const;
}

namespace {
enum class SubobjectCopyDecision : uint8_t {
	InspectSubobjects,
	UsableCopy,
	BlocksCopy,
};

// Classify how the enclosing class can copy this subobject. Declarations are
// read by real signature, never by a spelling-derived flag, so aliases and
// template instantiations take the same path. A defaulted copy derives its
// deleted state from the subobjects that the walk visits next. A protected copy
// is callable only through a base subobject; through a data member it is
// inaccessible from the class whose implicit copy is being synthesized.
// source_cv is the referent of the enclosing defaulted copy: a const referent
// requires a subobject copy that can actually bind a const source. Passing
// CVQualifier::None retains the synthesized implicit copy's existing rule.
SubobjectCopyDecision classifySubobjectCopy(const StructTypeInfo& info, bool via_base, CVQualifier source_cv) {
	bool usable_copy = false;
	bool deleted_const_copy = false;
	bool defaulted_copy = false;
	bool defaulted_cv_incompatible = false;
	bool declared_copy = false;
	for (const StructMemberFunction& function : info.member_functions) {
		if (!function.is_constructor || !function.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const auto& ctor = function.function_decl.as<ConstructorDeclarationNode>();
		if (!isDeclaredCopyConstructor(info, ctor)) {
			continue;
		}
		declared_copy = true;
		if (ctor.is_deleted()) {
			if (referentIncludesConst(sameTypeConstructorReferentCv(ctor))) {
				deleted_const_copy = true;
			}
			continue;
		}
		if (ctor.is_explicitly_defaulted()) {
			// A defaulted M& copy is not a transparent edge for a const source:
			// it cannot bind that source, so its own subobjects are irrelevant.
			// A cv-compatible defaulted copy still derives its deleted state
			// from the subobjects the walk visits next.
			if (referentCoversSourceCv(sameTypeConstructorReferentCv(ctor), source_cv)) {
				defaulted_copy = true;
			} else {
				defaulted_cv_incompatible = true;
			}
			continue;
		}
		// Friendship is not modeled: a friend enclosing class still sees a
		// non-public member copy as blocking. See docs/KNOWN_ISSUES.md.
		if ((function.access == AccessSpecifier::Public ||
				(function.access == AccessSpecifier::Protected && via_base)) &&
			referentCoversSourceCv(sameTypeConstructorReferentCv(ctor), source_cv)) {
			usable_copy = true;
		}
	}
	for (const StructTypeInfo::DeletedConstructor& deleted : info.deleted_constructors) {
		if (deleted.declaration == nullptr || !isDeclaredCopyConstructor(info, *deleted.declaration)) {
			continue;
		}
		declared_copy = true;
		if (referentIncludesConst(sameTypeConstructorReferentCv(*deleted.declaration))) {
			deleted_const_copy = true;
		}
	}
	// A deleted const copy wins the const-referent copy that the enclosing
	// class derives from this subobject; a mutable overload cannot rescue it.
	if (deleted_const_copy) {
		return SubobjectCopyDecision::BlocksCopy;
	}
	if (usable_copy) {
		return SubobjectCopyDecision::UsableCopy;
	}
	if (defaulted_copy) {
		return SubobjectCopyDecision::InspectSubobjects;
	}
	if (defaulted_cv_incompatible) {
		return SubobjectCopyDecision::BlocksCopy;  // no defaulted copy can bind this source
	}
	if (declared_copy) {
		return SubobjectCopyDecision::BlocksCopy;  // only deleted or inaccessible copies
	}
	// With no declared copy, a user-declared move constructor or move
	// assignment operator deletes the implicit copy ([class.copy.ctor]/7).
	if (info.findMoveConstructor(false) != nullptr || info.isMoveConstructorDeleted() ||
		info.findMoveAssignmentOperator(false) != nullptr || info.isMoveAssignmentDeleted()) {
		return SubobjectCopyDecision::BlocksCopy;
	}
	for (const StructTypeInfo::DeletedConstructor& deleted : info.deleted_constructors) {
		if (deleted.declaration == nullptr) {
			continue;
		}
		const auto& parameters = deleted.declaration->parameter_nodes();
		if (parameters.empty() || !parameters[0].is<DeclarationNode>() || computeMinRequiredArgs(parameters) > 1) {
			continue;
		}
		const auto& parameter = parameters[0].as<DeclarationNode>().type_specifier_node();
		if (parameter.is_rvalue_reference() && info.isOwnTypeIndex(parameter.type_index())) {
			return SubobjectCopyDecision::BlocksCopy;
		}
	}
	return SubobjectCopyDecision::InspectSubobjects;
}
}

bool implicitCopyConstructorIsDeleted(const StructTypeInfo& struct_info, CVQualifier source_cv) {
	bool is_deleted = false;
	bool at_root = true;
	// The shared walker owns the worklist, visited set and child edges. The
	// root is not classified: its own declarations decide whether a copy exists
	// at all, and classifying it here would duplicate an explicit deleted copy
	// as a second implicit candidate. Unresolved subobject infos and deferred
	// bases are skipped by SkipInvalidChildren and by the walker's default
	// (no FollowDeferredBases); they are not assumed copyable, and the
	// resulting incomplete answer is recorded as a residual limitation in
	// docs/KNOWN_ISSUES.md. Inherited members are reached as the base's own
	// members; a deferred base's members cannot be reached and are skipped.
	const StructWalkOptions options{StructWalkFlags::FollowMembers | StructWalkFlags::SkipInvalidChildren, StructWalkOrder::MembersFirst};
	walkStructSubobjects(&struct_info, options, [&](const StructTypeInfo& current, StructWalkQueue& queue) {
		if (at_root) {
			at_root = false;
			return StructWalkAction::Continue;
		}
		const SubobjectCopyDecision decision = classifySubobjectCopy(current, queue.current_via_base(), source_cv);
		if (decision == SubobjectCopyDecision::BlocksCopy) {
			is_deleted = true;
		}
		if (decision != SubobjectCopyDecision::InspectSubobjects) {
			return StructWalkAction::SkipSubtree;
		}
		return StructWalkAction::Continue;
	});
	return is_deleted;
}

bool implicitCopyConstructorIsDeleted(const StructTypeInfo& struct_info) {
	return implicitCopyConstructorIsDeleted(struct_info, CVQualifier::None);
}

void markDefaultedCopyConstructorsDeleted(StructTypeInfo& struct_info) {
	// A defaulted copy is defined as deleted under the same [class.copy.ctor]/6
	// conditions as the synthesized copy. Reuse the bounded walk instead of a
	// second classifier so aliases, arrays, bases and template instantiations
	// cannot disagree about the answer. Each declaration is judged against its
	// own referent cv, so `D(const D&) = default` needs a const-binding subobject
	// copy while `D(D&) = default` keeps the mutable rule. Only the deleted bit
	// changes: the class-level user-deleted flag stays reserved for explicit
	// `= delete`, so implicit-twin suppression keeps its shape-based rule.
	for (StructMemberFunction& function : struct_info.member_functions) {
		if (!function.is_constructor || !function.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		ConstructorDeclarationNode& constructor = function.function_decl.as<ConstructorDeclarationNode>();
		if (!constructor.is_explicitly_defaulted() || !isDeclaredCopyConstructor(struct_info, constructor)) {
			continue;
		}
		const CVQualifier referent_cv = sameTypeConstructorReferentCv(constructor);
		if (implicitCopyConstructorIsDeleted(struct_info, referent_cv)) {
			constructor.set_is_deleted(true);
		}
	}
}

namespace {
ConstructorDeclarationNode* createImplicitSameTypeConstructor(
	StructTypeInfo& struct_info,
	TypeIndex self_type_index,
	const TypeInfo& self_type_info,
	StringHandle instantiated_name,
	CVQualifier cv_qualifier,
	ReferenceQualifier reference_qualifier,
	bool register_with_struct) {
	int parameter_size_bits = struct_info.sizeInBits().value;
	if (parameter_size_bits == 0 && self_type_info.hasStoredSize()) {
		parameter_size_bits = self_type_info.sizeInBits().value;
	}
	if (parameter_size_bits == 0) {
		parameter_size_bits = get_type_size_bits(TypeCategory::FunctionPointer);
	}

	Token ctor_name_token(Token::Type::Identifier, StringTable::getStringView(instantiated_name), 0, 0, 0);
	ASTNode ctor_node = ASTNode::emplace_node<ConstructorDeclarationNode>(instantiated_name, instantiated_name);
	ConstructorDeclarationNode& ctor = ctor_node.as<ConstructorDeclarationNode>();
	ASTNode param_type = ASTNode::emplace_node<TypeSpecifierNode>(
		self_type_index.withCategory(TypeCategory::Struct),
		parameter_size_bits,
		ctor_name_token,
		cv_qualifier,
		reference_qualifier);
	Token param_token(Token::Type::Identifier, "other"sv, 0, 0, 0);
	ASTNode param_decl_node = ASTNode::emplace_node<DeclarationNode>(param_type, param_token);
	ctor.add_parameter_node(param_decl_node);
	ASTNode block_node = ASTNode::emplace_node<BlockNode>();
	ctor.set_definition(block_node);
	ctor.set_is_implicit(true);
	ctor.set_owning_type_index(self_type_index);
	if (reference_qualifier == ReferenceQualifier::LValueReference && implicitCopyConstructorIsDeleted(struct_info)) {
		ctor.set_is_deleted(true);
	}
	if (register_with_struct) {
		struct_info.addConstructor(ctor_node, AccessSpecifier::Public);
	}
	return &ctor;
}
}

ConstructorDeclarationNode* synthesizeImplicitCopyConstructor(
	StructTypeInfo& struct_info,
	TypeIndex self_type_index,
	const TypeInfo& self_type_info,
	StringHandle instantiated_name) {
	if (struct_info.findCopyConstructor(true) ||
		struct_info.findMoveConstructor(true) ||
		struct_info.isCopyConstructorDeleted() ||
		struct_info.isMoveConstructorDeleted()) {
		return nullptr;
	}
	return createImplicitSameTypeConstructor(struct_info, self_type_index, self_type_info, instantiated_name,
		implicitCopyConstructorReferentCv(struct_info), ReferenceQualifier::LValueReference, true);
}

ImplicitSameTypeConstructors createUnregisteredImplicitSameTypeConstructors(
	StructTypeInfo& struct_info,
	TypeIndex self_type_index,
	const TypeInfo& self_type_info,
	StringHandle instantiated_name) {
	ImplicitSameTypeConstructors constructors;
	if (struct_info.findCopyConstructor(true) ||
		struct_info.findMoveConstructor(true) ||
		struct_info.isCopyConstructorDeleted() ||
		struct_info.isMoveConstructorDeleted()) {
		return constructors;
	}
	constructors.copy_constructor = ASTNode(createImplicitSameTypeConstructor(
		struct_info, self_type_index, self_type_info, instantiated_name,
		implicitCopyConstructorReferentCv(struct_info), ReferenceQualifier::LValueReference, false));
	const bool declare_move = !struct_info.hasUserDefinedDestructor() &&
		!struct_info.hasCopyAssignmentOperator() && !struct_info.hasMoveAssignmentOperator();
	if (declare_move) {
		constructors.move_constructor = ASTNode(createImplicitSameTypeConstructor(
			struct_info, self_type_index, self_type_info, instantiated_name,
			CVQualifier::None, ReferenceQualifier::RValueReference, false));
	}
	return constructors;
}

namespace {
ASTNode createImplicitAssignmentOperator(
	TypeIndex self_type_index,
	int self_size_bits,
	StringHandle instantiated_name,
	CVQualifier cv_qualifier,
	ReferenceQualifier reference_qualifier) {
	const Token name_token(Token::Type::Identifier, StringTable::getStringView(instantiated_name), 0, 0, 0);
	ASTNode return_type = ASTNode::emplace_node<TypeSpecifierNode>(
		self_type_index.withCategory(TypeCategory::Struct),
		self_size_bits,
		name_token,
		CVQualifier::None,
		ReferenceQualifier::LValueReference);
	Token operator_token(Token::Type::Identifier, "operator="sv, 0, 0, 0);
	ASTNode operator_decl = ASTNode::emplace_node<DeclarationNode>(return_type, operator_token);
	ASTNode function_node = ASTNode::emplace_node<FunctionDeclarationNode>(operator_decl.as<DeclarationNode>(), instantiated_name);
	FunctionDeclarationNode& function = function_node.as<FunctionDeclarationNode>();
	ASTNode param_type = ASTNode::emplace_node<TypeSpecifierNode>(
		self_type_index.withCategory(TypeCategory::Struct),
		self_size_bits,
		name_token,
		cv_qualifier,
		reference_qualifier);
	Token param_token(Token::Type::Identifier, "other"sv, 0, 0, 0);
	function.add_parameter_node(ASTNode::emplace_node<DeclarationNode>(param_type, param_token));
	function.set_definition(ASTNode::emplace_node<BlockNode>());
	function.set_is_implicit(true);
	return function_node;
}
}

ImplicitSameTypeAssignments createUnregisteredImplicitSameTypeAssignments(
	StructTypeInfo& struct_info,
	TypeIndex self_type_index,
	const TypeInfo& self_type_info,
	StringHandle instantiated_name) {
	ImplicitSameTypeAssignments assignments;
	if (struct_info.findCopyAssignmentOperator(true) ||
		struct_info.findMoveAssignmentOperator(true) ||
		struct_info.isCopyAssignmentDeleted() ||
		struct_info.isMoveAssignmentDeleted()) {
		return assignments;
	}
	int self_size_bits = struct_info.sizeInBits().value;
	if (self_size_bits == 0 && self_type_info.hasStoredSize()) {
		self_size_bits = self_type_info.sizeInBits().value;
	}
	assignments.copy_assignment = createImplicitAssignmentOperator(
		self_type_index, self_size_bits, instantiated_name, CVQualifier::Const, ReferenceQualifier::LValueReference);
	const bool declare_move = !struct_info.hasUserDefinedDestructor();
	if (declare_move) {
		assignments.move_assignment = createImplicitAssignmentOperator(
			self_type_index, self_size_bits, instantiated_name, CVQualifier::None, ReferenceQualifier::RValueReference);
	}
	return assignments;
}

namespace {
bool isMatchingSameTypeAssignmentOperator(const StructTypeInfo& struct_info,
										  const StructMemberFunction& func,
										  bool want_move,
										  bool include_implicit) {
	if (!isAssignOperator(func.operator_kind)) {
		return false;
	}

	const auto* func_node = get_function_decl_node(func.function_decl);
	if (!func_node) {
		return false;
	}
	if (!include_implicit && func_node->is_implicit()) {
		return false;
	}

	const OverloadableOperator expected_kind =
		want_move ? OverloadableOperator::MoveAssign : OverloadableOperator::CopyAssign;
	if (func.operator_kind == expected_kind) {
		return true;
	}
	if (func.operator_kind != OverloadableOperator::Assign) {
		return false;
	}

	const auto& params = func_node->parameter_nodes();
	if (params.empty() || !params[0].is<DeclarationNode>()) {
		return false;
	}

	if (computeMinRequiredArgs(params) > 1) {
		return false;
	}

	const auto& param_decl = params[0].as<DeclarationNode>();
	const auto& param_type = param_decl.type_specifier_node();
	const bool matches_reference = want_move
									   ? param_type.is_rvalue_reference()
									   : param_type.is_lvalue_reference();
	return matches_reference && param_type.category() == TypeCategory::Struct && struct_info.isOwnTypeIndex(param_type.type_index());
}

const StructTypeInfo* getBaseStructInfo(const BaseClassSpecifier& base) {
	if (const TypeInfo* base_type = tryGetTypeInfo(base.type_index)) {
		return base_type->getStructInfo();
	}
	return nullptr;
}

bool computeIsEmptyLayoutLike(const StructTypeInfo* struct_info) {
	bool empty = true;
	const StructWalkOptions options{StructWalkFlags::FollowDeferredBases, StructWalkOrder::DeclarationPreOrder};
	const StructWalkOutcome outcome = walkStructSubobjects(struct_info, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		if (current.is_union || current.has_vtable || !current.members.empty()) {
			empty = false;
			return StructWalkAction::Stop;
		}
		for (const BaseClassSpecifier& base : current.base_classes) {
			if (base.is_virtual) {
				empty = false;
				return StructWalkAction::Stop;
			}
		}
		return StructWalkAction::Continue;
	});
	return empty && outcome == StructWalkOutcome::Completed;
}

std::unordered_set<TypeIndex> collectLeadingEmptySubobjectTypes(const StructTypeInfo* struct_info) {
	std::unordered_set<TypeIndex> result;
	const StructWalkOptions options{StructWalkFlags::ManualChildEdges, StructWalkOrder::DeclarationPreOrder};
	walkStructSubobjects(struct_info, options, [&](const StructTypeInfo& current, StructWalkQueue& queue) {
		if (!current.isEmptyLayoutLike()) {
			return StructWalkAction::SkipSubtree;
		}
		if (current.own_type_index_.has_value()) {
			result.insert(*current.own_type_index_);
		}
		for (const BaseClassSpecifier& base : current.base_classes) {
			if (base.is_virtual || base.offset != 0) {
				continue;
			}
			if (const StructTypeInfo* base_info = getBaseStructInfo(base)) {
				queue.enqueue(base_info, StructWalkEdge::Base);
			}
		}
		for (const StructMember& member : current.members) {
			if (member.offset != 0 || member.memberType() != TypeCategory::Struct) {
				continue;
			}
			if (const StructTypeInfo* member_info = tryGetStructTypeInfo(member.type_index);
				member_info && member_info->isEmptyLayoutLike()) {
				queue.enqueue(member_info, StructWalkEdge::Member);
			}
		}
		return StructWalkAction::Continue;
	});
	return result;
}

bool haveCommonLeadingEmptyType(const StructTypeInfo* lhs, const StructTypeInfo* rhs) {
	if (!lhs || !rhs) {
		return false;
	}
	const auto lhs_types = collectLeadingEmptySubobjectTypes(lhs);
	const auto rhs_types = collectLeadingEmptySubobjectTypes(rhs);
	for (TypeIndex type_index : lhs_types) {
		if (rhs_types.contains(type_index)) {
			return true;
		}
	}
	return false;
}

struct BasePlacementDecision {
	size_t offset = 0;
	size_t size_contribution = 0;
};

BasePlacementDecision decideBasePlacement(const BaseClassSpecifier& base,
										  const StructTypeInfo& base_info,
										  size_t current_offset,
										  std::span<const BaseClassSpecifier* const> placed_bases) {
	size_t base_alignment = base_info.alignment;
	size_t candidate_offset = StructTypeInfo::alignLayoutSize(current_offset, base_alignment);
	bool may_use_ebo = base_info.isEmptyLayoutLike() && !base.is_virtual;
	auto has_overlap_conflict_at = [&](size_t offset) {
		for (const BaseClassSpecifier* placed_base : placed_bases) {
			if (!placed_base || placed_base->offset != offset) {
				continue;
			}
			if (haveCommonLeadingEmptyType(&base_info, getBaseStructInfo(*placed_base))) {
				return true;
			}
		}
		return false;
	};

	if (may_use_ebo && has_overlap_conflict_at(candidate_offset)) {
		may_use_ebo = false;
		do {
			candidate_offset += std::max<size_t>(base_alignment, 1);
		} while (has_overlap_conflict_at(candidate_offset));
	}

	size_t base_size = toSizeT(base_info.baseSubobjectSizeInBytes());
	return BasePlacementDecision{
		.offset = candidate_offset,
		.size_contribution = may_use_ebo ? 0 : std::max<size_t>(base_size, 1),
	};
}

struct LayoutBaseCollections {
	std::vector<BaseClassSpecifier*> non_virtual_bases;
	std::vector<BaseClassSpecifier> virtual_bases;
	bool primary_non_virtual_base_has_runtime_pointer = false;
};

bool hasReachableVirtualBase(const StructTypeInfo& struct_info) {
	bool reachable = false;
	const StructWalkOptions options{StructWalkFlags::SkipInvalidChildren | StructWalkFlags::FollowDeferredBases,
		StructWalkOrder::DeclarationPreOrder};
	walkStructSubobjects(&struct_info, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		for (const BaseClassSpecifier& base : current.base_classes) {
			if (base.is_virtual) {
				reachable = true;
				return StructWalkAction::Stop;
			}
		}
		return StructWalkAction::Continue;
	});
	return reachable;
}

bool structIntroducesVirtualMembers(const StructTypeInfo& struct_info) {
	if (struct_info.has_vtable || hasReachableVirtualBase(struct_info)) {
		return true;
	}

	for (const auto& member_function : struct_info.member_functions) {
		if (member_function.is_virtual || member_function.is_override) {
			return true;
		}
	}

	return false;
}

LayoutBaseCollections collectLayoutBaseCollections(StructTypeInfo& struct_info) {
	LayoutBaseCollections collections;
	collections.non_virtual_bases.reserve(struct_info.base_classes.size());

	std::unordered_map<TypeIndex, BaseClassSpecifier*> direct_virtual_bases;
	for (auto& base : struct_info.base_classes) {
		if (base.is_virtual) {
			direct_virtual_bases.emplace(base.type_index, &base);
			continue;
		}

		const bool is_primary_non_virtual_base = collections.non_virtual_bases.empty();
		collections.non_virtual_bases.push_back(&base);
		if (is_primary_non_virtual_base) {
			if (const StructTypeInfo* base_info = getBaseStructInfo(base)) {
				// A polymorphic derived object can reuse only a primary
				// polymorphic base's vptr.  A hidden virtual-base table is a
				// different runtime pointer when the derived object introduces
				// virtual functions.
				collections.primary_non_virtual_base_has_runtime_pointer =
					base_info->has_vtable ||
					(!struct_info.has_vtable && !base_info->virtual_bases.empty());
			}
		}
	}

	std::set<TypeIndex> seen_virtual_bases;
	auto collectVirtualBases = [&](auto&& self, const StructTypeInfo* current_struct_info) -> void {
		if (!current_struct_info) {
			return;
		}

		for (const auto& base : current_struct_info->base_classes) {
			if (base.is_virtual) {
				if (seen_virtual_bases.insert(base.type_index).second) {
					auto direct_base_it = direct_virtual_bases.find(base.type_index);
					if (direct_base_it != direct_virtual_bases.end()) {
						collections.virtual_bases.push_back(*direct_base_it->second);
					} else {
						collections.virtual_bases.emplace_back(
							base.name,
							base.type_index,
							base.access,
							/*is_virtual=*/true,
							/*offset=*/0,
							base.is_deferred);
					}
				}
				self(self, getBaseStructInfo(base));
				continue;
			}

			self(self, getBaseStructInfo(base));
		}
	};

	collectVirtualBases(collectVirtualBases, &struct_info);
	return collections;
}

void initializeBaseAwareLayout(bool has_runtime_pointer,
							   bool primary_non_virtual_base_has_runtime_pointer,
							   size_t& current_offset,
							   size_t& max_alignment) {
	current_offset = 0;
	max_alignment = 1;
	if (has_runtime_pointer && !primary_non_virtual_base_has_runtime_pointer) {
		current_offset = sizeof(void*);
		max_alignment = sizeof(void*);
	}
}

void placeBaseSubobjects(std::span<BaseClassSpecifier* const> bases,
						 size_t& current_offset,
						 size_t& max_alignment) {
	std::vector<const BaseClassSpecifier*> placed_bases;
	for (BaseClassSpecifier* base : bases) {
		if (!base) {
			continue;
		}

		const StructTypeInfo* base_info = getBaseStructInfo(*base);
		if (!base_info) {
			continue;
		}

		BasePlacementDecision placement = decideBasePlacement(*base, *base_info, current_offset, placed_bases);
		base->offset = placement.offset;
		current_offset = placement.offset + placement.size_contribution;
		max_alignment = std::max(max_alignment, base_info->alignment);
		placed_bases.push_back(base);
	}
}

void placeBaseSubobjects(std::vector<BaseClassSpecifier>& bases,
						 size_t& current_offset,
						 size_t& max_alignment) {
	std::vector<const BaseClassSpecifier*> placed_bases;
	for (BaseClassSpecifier& base : bases) {
		const StructTypeInfo* base_info = getBaseStructInfo(base);
		if (!base_info) {
			continue;
		}

		BasePlacementDecision placement = decideBasePlacement(base, *base_info, current_offset, placed_bases);
		base.offset = placement.offset;
		current_offset = placement.offset + placement.size_contribution;
		max_alignment = std::max(max_alignment, base_info->alignment);
		placed_bases.push_back(&base);
	}
}

void syncDirectVirtualBaseOffsets(std::span<const BaseClassSpecifier> virtual_bases,
								  std::vector<BaseClassSpecifier>& base_classes) {
	std::unordered_map<TypeIndex, size_t> virtual_base_offsets;
	virtual_base_offsets.reserve(virtual_bases.size());
	for (const auto& virtual_base : virtual_bases) {
		virtual_base_offsets.emplace(virtual_base.type_index, virtual_base.offset);
	}

	for (auto& direct_base : base_classes) {
		if (!direct_base.is_virtual) {
			continue;
		}
		if (auto it = virtual_base_offsets.find(direct_base.type_index); it != virtual_base_offsets.end()) {
			direct_base.offset = it->second;
		}
	}
}
} // namespace

const StructMemberFunction* StructTypeInfo::findCopyAssignmentOperator(bool include_implicit) const {
	for (const auto& func : member_functions) {
		if (isMatchingSameTypeAssignmentOperator(*this, func, false, include_implicit)) {
			return &func;
		}
	}
	return nullptr;
}

const StructMemberFunction* StructTypeInfo::findMoveAssignmentOperator(bool include_implicit) const {
	for (const auto& func : member_functions) {
		if (isMatchingSameTypeAssignmentOperator(*this, func, true, include_implicit)) {
			return &func;
		}
	}
	return nullptr;
}

void StructTypeInfo::addMembersWithAnonymousUnionGroups(std::vector<StructMember>& old_members) {
	for (size_t member_index = 0; member_index < old_members.size();) {
		StructMember& member = old_members[member_index];
		const std::optional<size_t> group = member.anonymous_union_group_index;
		if (!group.has_value()) {
			addMember(member.name, member.type_index, member.canonical_type_id, member.size, member.alignment, member.access,
				std::move(member.default_initializer), member.reference_qualifier, member.referenced_size_bits, member.is_array,
				std::move(member.array_dimensions), member.pointee_array_declarator, member.pointer_depth, member.bitfield_width,
				std::move(member.function_signature), member.is_no_unique_address, member.member_cv_qualifier);
			++member_index;
			continue;
		}
		size_t group_end = member_index;
		size_t group_alignment = 1;
		size_t group_size = 0;
		while (group_end + 1 < old_members.size() && old_members[group_end + 1].anonymous_union_group_index == group) ++group_end;
		for (size_t index = member_index; index <= group_end; ++index) {
			group_alignment = std::max(group_alignment, old_members[index].alignment);
			group_size = std::max(group_size, old_members[index].size);
		}
		alignment = std::max(alignment, group_alignment);
		const size_t group_offset = alignLayoutSize(toSizeT(layout_data_size), group_alignment);
		for (size_t index = member_index; index <= group_end; ++index) {
			// addMember() computes a fresh sequential offset, which is exactly what a
			// union group must not do. Reuse the member computed by the initial layout
			// and override only the shared group offset/identity.
			members.push_back(std::move(old_members[index]));
			members.back().offset = group_offset;
			if (members.back().bitfield_width.has_value()) members.back().bitfield_bit_offset = 0;
			members.back().anonymous_union_group_index = group;
		}
		layout_data_size = toSizeInBytes(std::max(toSizeT(layout_data_size), group_offset + group_size));
		total_size = toSizeInBytes(std::max(toSizeT(total_size), toSizeT(layout_data_size)));
		active_bitfield_unit_size = 0;
		active_bitfield_bits_used = 0;
		active_bitfield_unit_alignment = 0;
		active_bitfield_type = TypeCategory::Invalid;
		member_index = group_end + 1;
	}
}

void StructTypeInfo::recalculateLayout() {
	std::vector<StructMember> old_members = std::move(members);
	members.reserve(old_members.size());

	total_size = SizeInBytes{};
	layout_data_size = SizeInBytes{};
	non_virtual_size = SizeInBytes{};
	layout_is_complete = false;
	alignment = 1;
	active_bitfield_unit_offset = 0;
	active_bitfield_unit_size = 0;
	active_bitfield_unit_alignment = 0;
	active_bitfield_bits_used = 0;
	active_bitfield_type = TypeCategory::Invalid;

	LayoutBaseCollections base_collections = collectLayoutBaseCollections(*this);
	const bool has_virtual_members = structIntroducesVirtualMembers(*this);

	size_t current_offset = 0;
	size_t max_alignment = 1;
	initializeBaseAwareLayout(has_virtual_members,
		base_collections.primary_non_virtual_base_has_runtime_pointer,
		current_offset,
		max_alignment);
	placeBaseSubobjects(base_collections.non_virtual_bases, current_offset, max_alignment);

	total_size = toSizeInBytes(current_offset);
	layout_data_size = toSizeInBytes(current_offset);
	alignment = max_alignment;

	addMembersWithAnonymousUnionGroups(old_members);

	current_offset = currentLayoutOffset();
	max_alignment = alignment;
	non_virtual_size = toSizeInBytes(alignLayoutSize(current_offset, max_alignment));

	placeBaseSubobjects(base_collections.virtual_bases, current_offset, max_alignment);
	virtual_bases = base_collections.virtual_bases;
	syncDirectVirtualBaseOffsets(virtual_bases, base_classes);

	if (custom_alignment > 0) {
		max_alignment = std::max(max_alignment, custom_alignment);
	}

	finalizeLayoutSize(toSizeT(layout_data_size), current_offset, max_alignment);
	if (own_type_index_.has_value()) {
		FlashCpp::gLazyMemberResolver.invalidateEntriesOwnedBy(*own_type_index_);
	}
}

// Finalize struct layout with base classes
// Returns false if semantic errors were detected
bool StructTypeInfo::finalizeWithBases() {
	std::unordered_set<TypeIndex> seen_direct_bases;
	for (const auto& base : base_classes) {
		if (!seen_direct_bases.insert(base.type_index).second) {
			finalization_error_ = "duplicate direct base class '" + std::string(base.name) +
								  "' in class '" + std::string(StringTable::getStringView(getName())) + "'";
			finalization_error_kind_ = StructFinalizationErrorKind::DuplicateDirectBase;
			finalization_error_location_ = base.source_location;
			return false;
		}
	}

	// Step 0: Build vtable first (before layout)
	if (!buildVTable()) {
		return false; // Semantic error during vtable building
	}

	// Step 0.1: Build RTTI information (after vtable, before layout)
	buildRTTI();

	LayoutBaseCollections base_collections = collectLayoutBaseCollections(*this);
	size_t current_offset = 0;
	size_t max_alignment = 1;
	initializeBaseAwareLayout(
		has_vtable || hasReachableVirtualBase(*this),
		base_collections.primary_non_virtual_base_has_runtime_pointer,
		current_offset,
		max_alignment);

	// Step 1: Layout non-virtual base class subobjects
	placeBaseSubobjects(base_collections.non_virtual_bases, current_offset, max_alignment);

	// Step 2: Layout derived class members
	std::vector<StructMember> old_members = std::move(members);
	members.reserve(old_members.size());
	total_size = toSizeInBytes(current_offset);
	layout_data_size = toSizeInBytes(current_offset);
	alignment = max_alignment;
	active_bitfield_unit_offset = 0;
	active_bitfield_unit_size = 0;
	active_bitfield_unit_alignment = 0;
	active_bitfield_bits_used = 0;
	active_bitfield_type = TypeCategory::Invalid;
	addMembersWithAnonymousUnionGroups(old_members);

	current_offset = currentLayoutOffset();
	max_alignment = alignment;
	non_virtual_size = toSizeInBytes(alignLayoutSize(current_offset, max_alignment));

	// Step 3: Layout virtual base class subobjects (at the end, shared across inheritance paths)
	placeBaseSubobjects(base_collections.virtual_bases, current_offset, max_alignment);
	virtual_bases = base_collections.virtual_bases;
	syncDirectVirtualBaseOffsets(virtual_bases, base_classes);

	// Step 4: Apply custom alignment if specified
	if (custom_alignment > 0) {
		max_alignment = std::max(max_alignment, custom_alignment);
	}

	// Step 5: Pad to alignment
	finalizeLayoutSize(toSizeT(layout_data_size), current_offset, max_alignment);
	if (own_type_index_.has_value()) {
		FlashCpp::gLazyMemberResolver.invalidateEntriesOwnedBy(*own_type_index_);
	}

	return true;
}

bool StructTypeInfo::isEmptyLayoutLike() const {
	return computeIsEmptyLayoutLike(this);
}

bool StructTypeInfo::hasCommonLeadingEmptyTypeAtOffset(const StructTypeInfo& candidate_info, size_t offset) const {
	for (const auto& base : base_classes) {
		if (base.offset != offset) {
			continue;
		}
		if (const StructTypeInfo* base_info = getBaseStructInfo(base);
			base_info && haveCommonLeadingEmptyType(&candidate_info, base_info)) {
			return true;
		}
	}

	for (const auto& member : members) {
		if (member.offset != offset || member.memberType() != TypeCategory::Struct) {
			continue;
		}
		if (const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
			member_struct_info && haveCommonLeadingEmptyType(&candidate_info, member_struct_info)) {
			return true;
		}
	}

	return false;
}

// Build vtable for virtual functions
// Returns false if semantic errors were detected
bool StructTypeInfo::buildVTable() {
	journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
	bool success = true;

	// Step 1: Copy base class vtable entries (if any)
	bool any_base_potentially_incomplete = has_deferred_base_classes;
	bool copied_primary_base_vtable = false;
	for (const auto& base : base_classes) {
		if (base.type_index.index() >= gTypeInfo.size()) {
			continue;
		}

		const TypeInfo& base_type = gTypeInfo[base.type_index.index()];
		const StructTypeInfo* base_info = base_type.getStructInfo();

		if (base_info && base_info->has_vtable) {
			if (!copied_primary_base_vtable && !base.is_virtual && base.offset == 0) {
				for (const auto* base_func : base_info->vtable) {
					if (base_func != nullptr) {
						vtable.push_back(base_func);
					}
				}
				copied_primary_base_vtable = true;
			}
			has_vtable = true;
		} else if (base_info == nullptr) {
			// Base class type info not yet available. Override checks must be deferred.
			any_base_potentially_incomplete = true;
		} else if (!base_info->has_vtable) {
			// Base class exists but vtable not built. Check if it has virtual functions
			// that suggest its vtable hasn't been built yet (e.g., template instantiation
			// whose finalization is deferred).
			for (const auto& func : base_info->member_functions) {
				if (func.is_virtual || func.is_override) {
					any_base_potentially_incomplete = true;
					break;
				}
			}
		}
	}

	// Step 2: Process this class's virtual functions. Keep going with an empty
	// member list so inherited pure virtuals still determine abstractness and
	// inherited vtables receive their symbol metadata.
	auto memberFunctionSourceLocation = [](const StructMemberFunction& function) -> SourceLocation {
		if (function.function_decl.is<FunctionDeclarationNode>()) {
			return SourceLocation::fromToken(function.function_decl.as<FunctionDeclarationNode>().decl_node().identifier_token());
		}
		return SourceLocation{};
	};
	auto reportFinalOverrideError = [this, &success](StringHandle function_name, const SourceLocation& location) {
		std::string error_msg = "cannot override final function '" +
								std::string(StringTable::getStringView(function_name)) + "' in class '" +
								std::string(StringTable::getStringView(getName())) + "'";
		FLASH_LOG(Parser, Error, error_msg);
		finalization_error_ = error_msg;
		finalization_error_kind_ = StructFinalizationErrorKind::OverrideFinalFunction;
		finalization_error_location_ = location;
		success = false;
	};
	// A derived destructor overrides every base destructor even though its
	// spelling differs (~Derived vs ~Base), so virtual slots match on identity
	// as well as on name.
	auto virtualSlotsMatch = [](const StructMemberFunction& lhs, const StructMemberFunction& rhs) {
		return lhs.getName() == rhs.getName() || (lhs.is_destructor && rhs.is_destructor);
	};
	auto findIndirectBaseVirtualFunction = [this, &virtualSlotsMatch](const StructMemberFunction& function) -> const StructMemberFunction* {
		const StructMemberFunction* found = nullptr;
		const StructWalkOptions options{StructWalkFlags::SkipInvalidChildren, StructWalkOrder::MembersFirst};
		walkStructSubobjects(this, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
			if (&current == this) {
				return StructWalkAction::Continue;
			}
			for (const StructMemberFunction* base_func : current.vtable) {
				if (base_func != nullptr && virtualSlotsMatch(*base_func, function)) {
					found = base_func;
					return StructWalkAction::Stop;
				}
			}
			return StructWalkAction::Continue;
		});
		return found;
	};
	for (auto& func : member_functions) {
		// Skip constructors (they can't be virtual in the vtable sense)
		if (func.is_constructor) {
			continue;
		}

		// Skip non-virtual functions
		// Note: A function with 'override' is implicitly virtual even without 'virtual' keyword
		if (!func.is_virtual && !func.is_override) {
			continue; // Not a virtual function
		}

		// Mark struct as having a vtable
		has_vtable = true;

		// Get function name for matching
		StringHandle func_name = func.getName();

		// Check if this function overrides a base class virtual function
		int override_index = -1;
		bool overrides_secondary_base = false;
		int32_t secondary_vtable_index = -1;
		TypeIndex secondary_vtable_owner{};
		const StructMemberFunction* base_func_ptr = nullptr;
		for (size_t i = 0; i < vtable.size(); ++i) {
			const StructMemberFunction* base_func = vtable[i];
			if (base_func != nullptr && virtualSlotsMatch(*base_func, func)) {
				override_index = static_cast<int>(i);
				base_func_ptr = base_func;
				break;
			}
		}

		if (override_index < 0) {
			for (const auto& base : base_classes) {
				if (base.type_index.index() >= gTypeInfo.size()) {
					continue;
				}

				const TypeInfo& base_type = gTypeInfo[base.type_index.index()];
				const StructTypeInfo* base_info = base_type.getStructInfo();
				if (base_info == nullptr) {
					continue;
				}

				for (size_t base_slot = 0; base_slot < base_info->vtable.size(); ++base_slot) {
					const StructMemberFunction* base_func = base_info->vtable[base_slot];
					if (base_func != nullptr && virtualSlotsMatch(*base_func, func)) {
						overrides_secondary_base = true;
						base_func_ptr = base_func;
						secondary_vtable_index = static_cast<int32_t>(base_slot);
						secondary_vtable_owner = base.type_index;
						break;
					}
				}

				if (overrides_secondary_base) {
					break;
				}
			}
		}

		if (override_index >= 0) {
			// Check if base function is final
			if (base_func_ptr && base_func_ptr->is_final) {
				// Error: attempting to override a final function
				reportFinalOverrideError(func_name, memberFunctionSourceLocation(func));
			}

			// Override existing vtable entry
			vtable[override_index] = &func;
			func.vtable_index = override_index;
			func.secondary_vtable_index = -1;
			func.secondary_vtable_owner = TypeIndex{};
		} else if (overrides_secondary_base) {
			if (base_func_ptr && base_func_ptr->is_final) {
				reportFinalOverrideError(func_name, memberFunctionSourceLocation(func));
			}

			// Secondary-base overrides are emitted into the secondary vtable, not the
			// primary vtable layout tracked by this vector.
			func.vtable_index = -1;
			func.secondary_vtable_index = secondary_vtable_index;
			func.secondary_vtable_owner = secondary_vtable_owner;
		} else {
			// Add new vtable entry
			func.vtable_index = static_cast<int>(vtable.size());
			func.secondary_vtable_index = -1;
			func.secondary_vtable_owner = TypeIndex{};
			vtable.push_back(&func);
		}

		// Validate override keyword usage
		if (func.is_override && override_index < 0 && !overrides_secondary_base) {
			if (any_base_potentially_incomplete) {
				// Base class vtable may be incomplete (template base classes are deferred
				// during parsing). Defer the check to instantiation time.
			} else if (const StructMemberFunction* indirect_base_func = findIndirectBaseVirtualFunction(func)) {
				if (indirect_base_func->is_final) {
					reportFinalOverrideError(func_name, memberFunctionSourceLocation(func));
				}
			} else {
				// Error: 'override' specified but no base function to override
				// Enforces [class.virtual]/4: ill-formed if override doesn't match
				std::string error_msg = "function '" +
										std::string(StringTable::getStringView(func_name)) +
										"' marked 'override' but does not override any base class function in class '" +
										std::string(StringTable::getStringView(getName())) + "'";
				FLASH_LOG(Parser, Error, error_msg);
				finalization_error_ = error_msg;
				finalization_error_kind_ = StructFinalizationErrorKind::OverrideSpecifierNoBase;
				finalization_error_location_ = memberFunctionSourceLocation(func);
				success = false;
			}
		}
	}

	// Update abstract flag after building vtable
	updateAbstractFlag();

	// Generate vtable symbol name if this struct has a vtable
	if (has_vtable) {
		StringBuilder vtable_sb;
		bool local_vtable_name = false;

		// Use platform-appropriate vtable mangling
		if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::Itanium) {
			const TypeInfo* owner = own_type_index_.has_value() ? tryGetTypeInfo(*own_type_index_) : nullptr;
			if (owner != nullptr && NameMangling::isTranslationUnitLocalClassOwner(*owner)) {
				NameMangling::ItaniumManglingCtx context(vtable_sb);
				if (owner->isTemplateInstantiation()) {
					CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
					const std::optional<TypeId> type = NameMangling::tryImportCanonicalItaniumMemberOwner(table, *owner);
					if (type.has_value()) {
						vtable_sb.append("_ZTV");
						local_vtable_name = NameMangling::tryAppendCanonicalItaniumSpecialMemberOwner(context, table, *type, {});
						if (!local_vtable_name) {
							vtable_sb.reset();
						}
					}
				} else {
					vtable_sb.append("_ZTV");
					NameMangling::appendItaniumTypeNameWithSubstitution(context, NameMangling::getItaniumQualifiedTypeInfoName(*owner));
					local_vtable_name = true;
				}
			}
			if (!local_vtable_name) {
				vtable_sb.append(NameMangling::generateItaniumSpecialName("_ZTV", StringTable::getStringView(getName())));
			}
		} else {
			// MSVC: ??_7 + name + @@6B@
			// e.g., class "Base" -> "??_7Base@@6B@"
			vtable_sb.append("??_7");
			vtable_sb.append(StringTable::getStringView(getName()));
			vtable_sb.append("@@6B@");
		}

		vtable_symbol = vtable_sb.commit();
		if (local_vtable_name) {
			NameMangling::registerTranslationUnitLocalMangledName(vtable_symbol);
		}
	}

	return success;
}

bool StructTypeInfo::rebuildVTable() {
	journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
	vtable.clear();
	has_vtable = false;
	is_abstract = false;
	vtable_symbol = {};
	finalization_error_.clear();
	finalization_error_kind_ = StructFinalizationErrorKind::None;
	finalization_error_location_ = SourceLocation{};
	for (StructMemberFunction& function : member_functions) {
		function.vtable_index = -1;
	}
	return buildVTable();
}

// Update abstract flag based on pure virtual functions in vtable
void StructTypeInfo::updateAbstractFlag() {
	is_abstract = false;

	// Check if any function in the vtable is pure virtual
	for (const auto* func : vtable) {
		if (func && func->is_pure_virtual) {
			if (func->is_destructor && NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC && !hasDestructor()) {
				continue;
			}
			is_abstract = true;
			break;
		}
	}
}

namespace {

const StructTypeInfo* resolveBaseStructInfo(const BaseClassSpecifier& base) {
	if (!base.type_index.is_valid() || base.type_index.index() >= gTypeInfo.size()) {
		return nullptr;
	}

	const TypeInfo* base_type = &gTypeInfo[base.type_index.index()];
	if (const StructTypeInfo* base_info = base_type->getStructInfo()) {
		return base_info;
	}

	ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(base.type_index);
	if (!resolved_alias.type_index.is_valid() || resolved_alias.type_index.index() >= gTypeInfo.size()) {
		return nullptr;
	}

	const TypeInfo* resolved_type = &gTypeInfo[resolved_alias.type_index.index()];
	return resolved_type->getStructInfo();
}

template <typename Visitor>
bool visitUsingDeclarationTargets(const StructTypeInfo& info, StringHandle member_name, Visitor&& visitor) {
	const StructDeclarationNode* declaration = info.declaration_node;
	if (declaration == nullptr) {
		return false;
	}
	bool found_using_declaration = false;
	for (const ClassUsingDeclaration& using_declaration : declaration->class_using_declarations()) {
		if (using_declaration.member_name != member_name) {
			continue;
		}
		found_using_declaration = true;
		visitClassUsingDeclarationTargets(info, using_declaration, visitor);
	}
	return found_using_declaration;
}

}

TypeSpecifierNode typeSpecifierFromStructMemberProjection(const StructMember& member) {
	TypeSpecifierNode type_spec(
		member.type_index,
		TypeQualifier::None,
		SizeInBits{static_cast<int>(member.reference_qualifier != ReferenceQualifier::None ? member.referenced_size_bits : member.size * 8)},
		Token{},
		CVQualifier::None);
	if (member.canonical_type_id) {
		const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(requireFrontendContext().canonicalTypes(), member.canonical_type_id);
		if (exported.status != CanonicalTypeImportStatus::Supported) {
			throw InternalError("published member TypeId cannot be materialized");
		}
		applyCanonicalDeclaratorBase(type_spec, requireFrontendContext().canonicalTypes(), exported.base);
		type_spec.set_ordered_declarator(exported.components);
		if (type_spec.ordered_declarator_has_legacy_projection()) {
			type_spec.clear_ordered_declarator();
		}
		if (member.function_signature.has_value()) {
			type_spec.set_function_signature(*member.function_signature);
		}
		return type_spec;
	}
	for (int pointer_index = 0; pointer_index < member.pointer_depth; ++pointer_index) {
		type_spec.add_pointer_level(pointer_index + 1 == member.pointer_depth ? member.member_cv_qualifier : CVQualifier::None);
	}
	if (member.pointer_depth == 0) {
		type_spec.set_cv_qualifier(member.member_cv_qualifier);
	}
	type_spec.set_reference_qualifier(member.reference_qualifier);
	if (member.pointee_array_declarator) {
		type_spec.set_pointee_array_declarator(true);
		type_spec.set_pointee_array_dimensions(member.array_dimensions);
	} else if (member.is_array) {
		type_spec.set_array_dimensions(member.array_dimensions);
	}
	if (member.function_signature.has_value()) {
		type_spec.set_function_signature(*member.function_signature);
	}
	return type_spec;
}

// Find member recursively through base classes
std::optional<StructMember> StructTypeInfo::findMemberRecursive(StringHandle member_name) const {
	// Use RecursionGuard to prevent infinite recursion in variadic template patterns
	RecursionGuard guard(this);
	if (!guard.isActive()) {
		return std::nullopt; // Cycle or depth limit detected
	}

	// First, check own members
	for (const auto& member : members) {
		if (member.getName() == member_name) {
			return member;
		}
	}

	std::optional<StructMember> using_member;
	const bool has_using_declaration = visitUsingDeclarationTargets(*this, member_name,
		[&](const StructTypeInfo& base_info, size_t base_offset) {
			if (using_member.has_value()) {
				return;
			}
			if (auto base_member = base_info.findMemberRecursive(member_name)) {
				base_member->offset += base_offset;
				using_member = base_member;
			}
		});
	if (using_member.has_value()) {
		return using_member;
	}
	if (has_using_declaration) {
		return std::nullopt;
	}

	for (const auto& virtual_base : virtual_bases) {
		if (virtual_base.type_index.index() >= gTypeInfo.size()) {
			continue;
		}

		const TypeInfo& base_type = gTypeInfo[virtual_base.type_index.index()];
		const StructTypeInfo* base_info = base_type.getStructInfo();
		if (!base_info) {
			continue;
		}

		auto base_member = base_info->findMemberRecursive(member_name);
		if (base_member) {
			base_member->offset += virtual_base.offset;
			return base_member;
		}
	}

	// Then, check base class members
	for (const auto& base : base_classes) {
		const StructTypeInfo* base_info = resolveBaseStructInfo(base);
		if (!base_info) {
			continue;
		}

		auto base_member = base_info->findMemberRecursive(member_name);
		if (base_member) {
			// Found in base class - adjust offset by base class offset
			base_member->offset += base.offset;
			return base_member;
		}
	}

	return std::nullopt; // Not found
}

std::pair<const StructStaticMember*, const StructTypeInfo*> StructTypeInfo::findStaticMemberRecursive(StringHandle member_name) const {
	// Use RecursionGuard to prevent infinite recursion in variadic template patterns
	RecursionGuard guard(this);
	if (!guard.isActive()) {
		return {nullptr, nullptr}; // Cycle or depth limit detected
	}

	// First, check own static members
	for (const auto& static_member : static_members) {
		if (static_member.getName() == member_name) {
			return {&static_member, this};
		}
	}

	std::pair<const StructStaticMember*, const StructTypeInfo*> using_static_member{nullptr, nullptr};
	const bool has_using_declaration = visitUsingDeclarationTargets(*this, member_name,
		[&](const StructTypeInfo& base_info, size_t) {
			if (using_static_member.first != nullptr) {
				return;
			}
			using_static_member = base_info.findStaticMemberRecursive(member_name);
		});
	if (using_static_member.first != nullptr) {
		return using_static_member;
	}
	if (has_using_declaration) {
		return {nullptr, nullptr};
	}

	// Then, check base class static members
	for (const auto& base : base_classes) {
		const StructTypeInfo* base_info = resolveBaseStructInfo(base);
		if (!base_info) {
			continue;
		}

		auto [base_static_member, owner_struct] = base_info->findStaticMemberRecursive(member_name);
		if (base_static_member) {
			// Found in base class - return it with its owner
			return {base_static_member, owner_struct};
		}
	}

	return {nullptr, nullptr}; // Not found
}

std::pair<const StructMemberFunction*, const StructTypeInfo*> StructTypeInfo::findMemberFunctionRecursive(StringHandle func_name) const {
	// Use RecursionGuard to prevent infinite recursion in variadic template patterns
	RecursionGuard guard(this);
	if (!guard.isActive()) {
		return {nullptr, nullptr}; // Cycle or depth limit detected
	}

	// Name lookup should respect hiding: if this class declares any matching
	// overloads, do not continue into bases for the same name.
	if (const StructMemberFunction* member_function = findMemberFunction(func_name)) {
		return {member_function, this};
	}

	std::pair<const StructMemberFunction*, const StructTypeInfo*> using_member_function{nullptr, nullptr};
	const bool has_using_declaration = visitUsingDeclarationTargets(*this, func_name,
		[&](const StructTypeInfo& base_info, size_t) {
			if (using_member_function.first != nullptr) {
				return;
			}
			using_member_function = base_info.findMemberFunctionRecursive(func_name);
		});
	if (using_member_function.first != nullptr) {
		return using_member_function;
	}
	if (has_using_declaration) {
		return {nullptr, nullptr};
	}

	// Then, check base class member functions.
	for (const auto& base : base_classes) {
		const StructTypeInfo* base_info = resolveBaseStructInfo(base);
		if (!base_info) {
			continue;
		}

		auto [base_member_function, owner_struct] = base_info->findMemberFunctionRecursive(func_name);
		if (base_member_function) {
			return {base_member_function, owner_struct};
		}
	}

	return {nullptr, nullptr}; // Not found
}

// Build RTTI information for polymorphic classes
void StructTypeInfo::buildRTTI() {
	// Only build RTTI for polymorphic classes (those with vtables)
	if (!has_vtable) {
		return;
	}

	// Create RTTI info with MSVC multi-structure format
	// Use std::deque instead of std::vector to avoid pointer invalidation on resize
	static std::deque<RTTITypeInfo> rtti_storage;
	static std::vector<MSVCTypeDescriptor*> type_descriptor_storage;
	static std::deque<MSVCCompleteObjectLocator> col_storage;
	static std::deque<MSVCClassHierarchyDescriptor> chd_storage;
	static std::vector<MSVCBaseClassArray*> bca_storage;
	static std::deque<MSVCBaseClassDescriptor> bcd_storage;

	// Create mangled and demangled names
	std::string name_str(StringTable::getStringView(getName()));
	std::string mangled_name = ".?AV" + name_str + "@@"; // MSVC-style mangling for classes

	// Allocate RTTI info
	rtti_storage.emplace_back(mangled_name.c_str(), name_str.c_str(), base_classes.size());
	rtti_info = &rtti_storage.back();

	// Build ??_R0 - Type Descriptor
	// Note: Memory is allocated in static storage and persists for program lifetime (RTTI data)
	size_t name_len = mangled_name.length() + 1;
	MSVCTypeDescriptor* type_desc = (MSVCTypeDescriptor*)malloc(sizeof(MSVCTypeDescriptor) + name_len);
	if (!type_desc) {
		// Allocation failed - skip RTTI generation for this class
		return;
	}
	type_desc->vtable = nullptr; // No vtable pointer needed for our purposes
	type_desc->spare = nullptr;
	// Copy the full buffer including the null terminator
	std::memcpy(type_desc->name, mangled_name.c_str(), name_len);
	type_desc->name[name_len - 1] = '\0'; // Ensure null termination
	type_descriptor_storage.push_back(type_desc);
	rtti_info->type_descriptor = type_desc;

	// Build legacy base class array for compatibility
	if (!base_classes.empty()) {
		static std::vector<const RTTITypeInfo*> base_array_storage;
		size_t base_array_start = base_array_storage.size();

		for (const auto& base : base_classes) {
			if (base.type_index.index() >= gTypeInfo.size()) {
				base_array_storage.push_back(nullptr);
				continue;
			}

			const TypeInfo& base_type = gTypeInfo[base.type_index.index()];
			const StructTypeInfo* base_info = base_type.getStructInfo();

			if (base_info && base_info->rtti_info) {
				base_array_storage.push_back(base_info->rtti_info);
			} else {
				base_array_storage.push_back(nullptr);
			}
		}

		rtti_info->base_types = &base_array_storage[base_array_start];
	}

	// Build ??_R1 - Base Class Descriptors (one for each base, plus one for self)
	[[maybe_unused]] size_t total_bases = base_classes.size() + 1; // +1 for self

	// Self descriptor (always first)
	MSVCBaseClassDescriptor self_bcd;
	self_bcd.type_descriptor = type_desc;
	self_bcd.num_contained_bases = static_cast<uint32_t>(base_classes.size());
	self_bcd.mdisp = 0; // No displacement for self
	self_bcd.pdisp = -1; // Not a virtual base
	self_bcd.vdisp = 0;
	self_bcd.attributes = 0; // No special attributes for self
	bcd_storage.push_back(self_bcd);
	rtti_info->base_descriptors.push_back(&bcd_storage.back());

	// Base class descriptors
	for (size_t i = 0; i < base_classes.size(); ++i) {
		const auto& base = base_classes[i];

		if (base.type_index.index() >= gTypeInfo.size()) {
			continue;
		}

		const TypeInfo& base_type = gTypeInfo[base.type_index.index()];
		const StructTypeInfo* base_info = base_type.getStructInfo();

		if (base_info && base_info->rtti_info && base_info->rtti_info->type_descriptor) {
			MSVCBaseClassDescriptor base_bcd;
			base_bcd.type_descriptor = base_info->rtti_info->type_descriptor;
			base_bcd.num_contained_bases = static_cast<uint32_t>(base_info->base_classes.size());
			base_bcd.mdisp = static_cast<int32_t>(base.offset); // Offset of base in derived class
			base_bcd.pdisp = base.is_virtual ? 0 : -1; // Virtual base handling
			base_bcd.vdisp = 0;
			base_bcd.attributes = base.is_virtual ? 1 : 0; // Mark virtual bases
			bcd_storage.push_back(base_bcd);
			rtti_info->base_descriptors.push_back(&bcd_storage.back());
		}
	}

	// Build ??_R2 - Base Class Array
	// Note: Memory is allocated in static storage and persists for program lifetime (RTTI data)
	MSVCBaseClassArray* bca = (MSVCBaseClassArray*)malloc(
		sizeof(MSVCBaseClassArray) + (rtti_info->base_descriptors.size() - 1) * sizeof(void*));
	if (!bca) {
		// Allocation failed - skip Base Class Array for this class
		rtti_info->bca = nullptr;
		return;
	}
	for (size_t i = 0; i < rtti_info->base_descriptors.size(); ++i) {
		bca->base_class_descriptors[i] = rtti_info->base_descriptors[i];
	}
	bca_storage.push_back(bca);
	rtti_info->bca = bca;

	// Build ??_R3 - Class Hierarchy Descriptor
	MSVCClassHierarchyDescriptor chd;
	chd.signature = 0;
	chd.attributes = 0; // Can be extended for multiple/virtual inheritance flags
	chd.num_base_classes = static_cast<uint32_t>(rtti_info->base_descriptors.size());
	chd.base_class_array = bca;
	chd_storage.push_back(chd);
	rtti_info->chd = &chd_storage.back();

	// Build ??_R4 - Complete Object Locator
	MSVCCompleteObjectLocator col;
	col.signature = 1; // 1 for 64-bit
	col.offset = 0; // Offset of vtable in complete class (0 for primary base)
	col.cd_offset = 0; // Constructor displacement offset
	col.type_descriptor = type_desc;
	col.hierarchy = rtti_info->chd;
	col_storage.push_back(col);
	rtti_info->col = &col_storage.back();

	// ========== Build Itanium C++ ABI RTTI structures ==========
	// These are used for Linux/Unix targets (ELF format)

	// Storage for Itanium structures (static lifetime - RTTI data persists for program lifetime)
	// Note: Memory allocated here is intentionally never freed as RTTI must remain valid
	// throughout the program execution. This is the same pattern as MSVC RTTI above.
	// Use std::deque instead of std::vector to avoid pointer invalidation on resize
	static std::deque<ItaniumClassTypeInfo> itanium_class_storage;
	static std::deque<ItaniumSIClassTypeInfo> itanium_si_storage;
	static std::vector<char*> itanium_vmi_storage; // Variable-sized, use malloc
	static std::vector<char*> itanium_name_storage;

	// Create Itanium-style mangled name
	// Itanium uses length-prefixed names: "3Foo" for class Foo
	std::string_view name_sv = StringTable::getStringView(getName());

	// Calculate required size for "LENGTH" + name + null terminator
	size_t length_digits = std::to_string(name_sv.length()).length();
	size_t itanium_total_size = length_digits + name_sv.length() + 1;

	// Allocate permanent storage for the name string (persists for program lifetime)
	char* itanium_name = (char*)malloc(itanium_total_size);
	if (!itanium_name) {
		// Allocation failed - Itanium RTTI won't be available
		return;
	}

	// Write length prefix and name directly to buffer
	int written = snprintf(itanium_name, itanium_total_size, "%zu%.*s",
						   name_sv.length(),
						   static_cast<int>(name_sv.length()),
						   name_sv.data());
	if (written < 0 || static_cast<size_t>(written) >= itanium_total_size) {
		free(itanium_name);
		return;
	}
	itanium_name_storage.push_back(itanium_name);

	if (base_classes.empty()) {
		// __class_type_info - No base classes
		ItaniumClassTypeInfo class_ti;
		class_ti.vtable = nullptr; // Will be set to vtable for __class_type_info at link time
		class_ti.name = itanium_name;
		itanium_class_storage.push_back(class_ti);
		rtti_info->itanium_type_info = &itanium_class_storage.back();
		rtti_info->itanium_kind = RTTITypeInfo::ItaniumTypeInfoKind::ClassTypeInfo;
	} else if (base_classes.size() == 1 && !base_classes[0].is_virtual && !hasReachableVirtualBase(*this)) {
		// __si_class_type_info - Single, non-virtual base class
		ItaniumSIClassTypeInfo si_ti;
		si_ti.vtable = nullptr; // Will be set to vtable for __si_class_type_info at link time
		si_ti.name = itanium_name;

		// Get base class type info
		if (base_classes[0].type_index.index() < gTypeInfo.size()) {
			const TypeInfo& base_type = gTypeInfo[base_classes[0].type_index.index()];
			const StructTypeInfo* base_info = base_type.getStructInfo();
			if (base_info && base_info->rtti_info && base_info->rtti_info->itanium_type_info) {
				si_ti.base_type = base_info->rtti_info->itanium_type_info;
			} else {
				si_ti.base_type = nullptr;
			}
		} else {
			si_ti.base_type = nullptr;
		}

		itanium_si_storage.push_back(si_ti);
		rtti_info->itanium_type_info = &itanium_si_storage.back();
		rtti_info->itanium_kind = RTTITypeInfo::ItaniumTypeInfoKind::SIClassTypeInfo;
	} else {
		// __vmi_class_type_info - Multiple or virtual base classes
		size_t vmi_size = sizeof(ItaniumVMIClassTypeInfo) +
						  (base_classes.size() - 1) * sizeof(ItaniumBaseClassTypeInfo);
		// Allocate permanent storage (persists for program lifetime - RTTI data)
		ItaniumVMIClassTypeInfo* vmi_ti = (ItaniumVMIClassTypeInfo*)malloc(vmi_size);
		if (!vmi_ti) {
			// Allocation failed
			return;
		}

		vmi_ti->vtable = nullptr; // Will be set to vtable for __vmi_class_type_info at link time
		vmi_ti->name = itanium_name;
		vmi_ti->base_count = static_cast<uint32_t>(base_classes.size());

		// Calculate flags
		vmi_ti->flags = 0;
		[[maybe_unused]] bool has_virtual_bases = false;
		for (const auto& base : base_classes) {
			if (base.is_virtual) {
				has_virtual_bases = true;
				break;
			}
		}
		// Set diamond flag if multiple inheritance (conservative approach)
		if (base_classes.size() > 1) {
			vmi_ti->flags |= 0x2; // __diamond_shaped_mask
		}

		// Fill base class info
		for (size_t i = 0; i < base_classes.size(); ++i) {
			const auto& base = base_classes[i];

			// Get base class type info
			void* base_type_info = nullptr;
			if (base.type_index.index() < gTypeInfo.size()) {
				const TypeInfo& base_type = gTypeInfo[base.type_index.index()];
				const StructTypeInfo* base_info = base_type.getStructInfo();
				if (base_info && base_info->rtti_info) {
					base_type_info = base_info->rtti_info->itanium_type_info;
				}
			}

			vmi_ti->base_info[i].base_type = base_type_info;

			// Encode offset and flags
			int64_t offset_flags = static_cast<int64_t>(base.offset) << 8;
			if (base.is_virtual) {
				offset_flags |= 0x1; // __virtual_mask
			}
			// Assume public inheritance (set bit 1)
			offset_flags |= 0x2; // __public_mask

			vmi_ti->base_info[i].offset_flags = offset_flags;
		}

		itanium_vmi_storage.push_back((char*)vmi_ti);
		rtti_info->itanium_type_info = vmi_ti;
		rtti_info->itanium_kind = RTTITypeInfo::ItaniumTypeInfoKind::VMIClassTypeInfo;
	}
}
