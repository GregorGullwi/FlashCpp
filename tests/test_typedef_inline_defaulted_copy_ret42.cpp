// A typedef inline aggregate may declare an explicitly defaulted copy
// constructor. [class.copy.ctor]/6 deletes it when a subobject copy is deleted,
// inaccessible, or cannot bind a const source. Mixed native widths and aliases
// keep the classifier on its general subobject walk.
struct WideNoCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideNoCopy() : wide(0), narrow(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

using WideNoCopyAlias = WideNoCopy;

typedef struct DeletedMemberAgg {
	unsigned int head;
	WideNoCopy value;
	DeletedMemberAgg() : head(0), value() {}
	DeletedMemberAgg(const DeletedMemberAgg&) = default;
} DeletedMemberAgg;

typedef struct DeletedAliasAgg {
	unsigned char head;
	WideNoCopyAlias value;
	DeletedAliasAgg() : head(0), value() {}
	DeletedAliasAgg(const DeletedAliasAgg&) = default;
} DeletedAliasAgg;

// The defaulted declaration may appear before the subobject it depends on.
typedef struct DefaultedBeforeMember {
	DefaultedBeforeMember(const DefaultedBeforeMember&) = default;
	unsigned int head;
	WideNoCopy value;
	DefaultedBeforeMember() : head(0), value() {}
} DefaultedBeforeMember;

class PrivateCopyMember {
	unsigned long long wide;
public:
	PrivateCopyMember() : wide(0) {}
private:
	PrivateCopyMember(const PrivateCopyMember&);
};

typedef struct PrivateMemberAgg {
	unsigned short head;
	PrivateCopyMember value;
	PrivateMemberAgg() : head(0), value() {}
	PrivateMemberAgg(const PrivateMemberAgg&) = default;
} PrivateMemberAgg;

struct MutableOnlyCopy {
	unsigned long long wide;
	MutableOnlyCopy() : wide(0) {}
	MutableOnlyCopy(MutableOnlyCopy&) {}
};

typedef struct ConstSourceAgg {
	unsigned int head;
	MutableOnlyCopy value;
	ConstSourceAgg() : head(0), value() {}
	ConstSourceAgg(const ConstSourceAgg&) = default;
} ConstSourceAgg;

typedef struct MutableSourceAgg {
	unsigned short head;
	MutableOnlyCopy value;
	MutableSourceAgg() : head(0), value() {}
	MutableSourceAgg(MutableSourceAgg&) = default;
} MutableSourceAgg;

template <typename T>
struct BoxedNoCopy {
	unsigned int head;
	T value;
	BoxedNoCopy() : head(0), value() {}
	BoxedNoCopy(const BoxedNoCopy&) = delete;
};

typedef struct TemplatedAgg {
	unsigned char head;
	BoxedNoCopy<unsigned long long> value;
	TemplatedAgg() : head(0), value() {}
	TemplatedAgg(const TemplatedAgg&) = default;
} TemplatedAgg;

union DefaultedVariantUnion {
	unsigned long long padding;
	unsigned short tag;
	WideNoCopy value;
	DefaultedVariantUnion() : padding(0) {}
	DefaultedVariantUnion(const DefaultedVariantUnion&) = default;
};

// The typedef inline aggregate reaches the deleted copy through a union
// subobject; only the trait is queried, no union copy is emitted.
typedef struct AggHoldsUnion {
	unsigned char head;
	DefaultedVariantUnion value;
	AggHoldsUnion() : head(0), value() {}
	AggHoldsUnion(const AggHoldsUnion&) = default;
} AggHoldsUnion;

int main() {
	const bool member_deleted = !__is_constructible(DeletedMemberAgg, const DeletedMemberAgg&);
	const bool alias_deleted = !__is_constructible(DeletedAliasAgg, const DeletedAliasAgg&);
	const bool reordered_deleted = !__is_constructible(DefaultedBeforeMember, const DefaultedBeforeMember&);
	const bool inaccessible_deleted = !__is_constructible(PrivateMemberAgg, const PrivateMemberAgg&);
	const bool const_source_deleted = !__is_constructible(ConstSourceAgg, const ConstSourceAgg&);
	const bool mutable_source_usable = __is_constructible(MutableSourceAgg, MutableSourceAgg&);
	const bool template_deleted = !__is_constructible(TemplatedAgg, const TemplatedAgg&);
	const bool union_subobject_deleted = !__is_constructible(AggHoldsUnion, const AggHoldsUnion&);
	return member_deleted && alias_deleted && reordered_deleted && inaccessible_deleted &&
		const_source_deleted && mutable_source_usable && template_deleted && union_subobject_deleted ? 42 : 0;
}
