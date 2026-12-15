// A union variant with a deleted copy constructor deletes the implicit copy
// constructor of both the union and the class that contains it. The trait is
// only queried here; no union copy is emitted.
struct NoCopyVariant {
	unsigned long long wide;
	NoCopyVariant() : wide(0) {}
	NoCopyVariant(const NoCopyVariant&) = delete;
};

union VariantUnion {
	unsigned long long padding;
	unsigned short tag;
	NoCopyVariant value;
	VariantUnion() : padding(0) {}
};

struct HoldsUnion {
	unsigned int head;
	VariantUnion member;
};

int main() {
	const bool union_deleted = !__is_constructible(VariantUnion, const VariantUnion&);
	const bool enclosing_deleted = !__is_constructible(HoldsUnion, const HoldsUnion&);
	return union_deleted && enclosing_deleted ? 42 : 0;
}
