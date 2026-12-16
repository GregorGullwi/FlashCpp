// [class.copy.ctor]/6: a defaulted copy taking `const D&` cannot copy a
// subobject whose only accessible copy takes `M&`. The implicit copy of the
// enclosing class would take `D&`, so the const defaulted declaration is
// deleted even though the subobject copy itself is usable for mutable sources.
// Mixed native widths keep the decision on the general subobject path.
struct MutableOnlyCopy {
	unsigned long long wide;
	unsigned short narrow;
	MutableOnlyCopy() : wide(0), narrow(0) {}
	MutableOnlyCopy(MutableOnlyCopy& other) : wide(other.wide), narrow(other.narrow) {}
};

using MutableOnlyAlias = MutableOnlyCopy;

struct ConstDefaultedMember {
	unsigned int head;
	MutableOnlyCopy value;
	ConstDefaultedMember() : head(0), value() {}
	ConstDefaultedMember(const ConstDefaultedMember&) = default;
};

struct ConstDefaultedAliasMember {
	unsigned short head;
	MutableOnlyAlias value;
	ConstDefaultedAliasMember() : head(0), value() {}
	ConstDefaultedAliasMember(const ConstDefaultedAliasMember&) = default;
};

int main() {
	const bool member_deleted = !__is_constructible(ConstDefaultedMember, const ConstDefaultedMember&);
	const bool alias_deleted = !__is_constructible(ConstDefaultedAliasMember, const ConstDefaultedAliasMember&);
	return member_deleted && alias_deleted ? 42 : 0;
}
