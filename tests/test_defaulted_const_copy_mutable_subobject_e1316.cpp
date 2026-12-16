// Selecting a const defaulted copy whose subobject only offers a mutable copy
// must diagnose DeletedCopyConstructor (#1316) at the copy expression, not
// silently accept a copy that cannot bind its const source.
struct MutableOnlyCopy {
	unsigned long long wide;
	unsigned short narrow;
	MutableOnlyCopy() : wide(0), narrow(0) {}
	MutableOnlyCopy(MutableOnlyCopy& other) : wide(other.wide), narrow(other.narrow) {}
};

struct ConstDefaulted {
	unsigned int head;
	MutableOnlyCopy value;
	ConstDefaulted() : head(0), value() {}
	ConstDefaulted(const ConstDefaulted&) = default;
};

int main() {
	const ConstDefaulted source;
	ConstDefaulted copy(source);
	return static_cast<int>(copy.head);
}
