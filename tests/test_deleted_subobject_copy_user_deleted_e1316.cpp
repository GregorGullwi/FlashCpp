// Selecting the user-declared deleted copy of an enclosing class must report
// DeletedCopyConstructor (#1316), not AmbiguousConstructorCall (#1504). The
// synthesized implicit copy is the twin of that deleted declaration and must be
// suppressed even when a subobject also deletes it. Mixed native widths, an
// ordinary struct and a class-template instantiation cover the paths that feed
// the deleted-state walk.
template <typename T>
struct TaggedNoCopy {
	T payload;
	TaggedNoCopy() : payload(0) {}
	TaggedNoCopy(const TaggedNoCopy&) = delete;
};

struct WideNoCopy {
	unsigned long long wide;
	unsigned char tag;
	WideNoCopy() : wide(0), tag(0) {}
	WideNoCopy(const WideNoCopy&) = delete;
};

struct MixedDeleted {
	unsigned short front;
	unsigned int middle;
	WideNoCopy wide_member;
	TaggedNoCopy<char> tiny_member;
	MixedDeleted() : front(0), middle(0) {}
	MixedDeleted(const MixedDeleted&) = delete;
};

int main() {
	MixedDeleted source;
	MixedDeleted copy(source);
	return copy.front;
}
