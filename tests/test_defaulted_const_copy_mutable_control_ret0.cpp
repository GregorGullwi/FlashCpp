// Control for the const-binding rule: a mutable defaulted copy may use a
// mutable-only subobject copy, and a const defaulted copy may use a const
// subobject copy. Both must remain viable and copy every member value.
struct MutableOnlyCopy {
	unsigned long long wide;
	unsigned short narrow;
	MutableOnlyCopy() : wide(0), narrow(0) {}
	MutableOnlyCopy(MutableOnlyCopy& other) : wide(other.wide), narrow(other.narrow) {}
};

struct ConstCopy {
	unsigned int tag;
	ConstCopy() : tag(0) {}
	ConstCopy(const ConstCopy& other) : tag(other.tag) {}
};

struct MutableDefaulted {
	unsigned short head;
	MutableOnlyCopy value;
	MutableDefaulted() : head(5), value() {}
	MutableDefaulted(MutableDefaulted&) = default;
};

struct ConstDefaulted {
	unsigned int head;
	ConstCopy value;
	ConstDefaulted() : head(7), value() {}
	ConstDefaulted(const ConstDefaulted&) = default;
};

int main() {
	const bool mutable_usable = __is_constructible(MutableDefaulted, MutableDefaulted&);
	const bool const_usable = __is_constructible(ConstDefaulted, const ConstDefaulted&);
	MutableDefaulted mutable_source;
	MutableDefaulted mutable_copy(mutable_source);
	const ConstDefaulted const_source;
	ConstDefaulted const_copy(const_source);
	return mutable_usable && const_usable && mutable_copy.head == 5 && const_copy.head == 7 ? 0 : 1;
}
