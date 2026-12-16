// [class.copy.ctor]/6: an explicitly defaulted copy constructor is deleted
// when a data member's copy is deleted. Mixed native widths keep this from
// collapsing into a trivial byte copy; the alias exercises lookup by real
// signature rather than spelling.
struct WideNoCopy {
	unsigned long long wide;
	unsigned short narrow;
	WideNoCopy() : wide(0), narrow(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

using WideNoCopyAlias = WideNoCopy;

struct DefaultedMember {
	unsigned int head;
	WideNoCopy value;
	DefaultedMember() : head(0), value() {}
	DefaultedMember(const DefaultedMember&) = default;
};

struct DefaultedAliasMember {
	unsigned short head;
	WideNoCopyAlias value;
	DefaultedAliasMember() : head(0), value() {}
	DefaultedAliasMember(const DefaultedAliasMember&) = default;
};

// The defaulted declaration may appear before the subobject it depends on.
struct DefaultedBeforeMember {
	DefaultedBeforeMember(const DefaultedBeforeMember&) = default;
	unsigned int head;
	WideNoCopy value;
	DefaultedBeforeMember() : head(0), value() {}
};

int main() {
	const bool member_deleted = !__is_constructible(DefaultedMember, const DefaultedMember&);
	const bool alias_deleted = !__is_constructible(DefaultedAliasMember, const DefaultedAliasMember&);
	const bool reordered_deleted = !__is_constructible(DefaultedBeforeMember, const DefaultedBeforeMember&);
	return member_deleted && alias_deleted && reordered_deleted ? 42 : 0;
}
