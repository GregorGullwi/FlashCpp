// A union variant with a deleted copy deletes the union's explicitly
// defaulted copy constructor, and an enclosing class's defaulted copy as
// well. Only the trait is queried; no union copy is emitted.
struct NoCopyVariant {
	unsigned long long wide;
	NoCopyVariant() : wide(0) {}
	NoCopyVariant(const NoCopyVariant&) = delete;
};

union DefaultedVariantUnion {
	unsigned long long padding;
	unsigned short tag;
	NoCopyVariant value;
	DefaultedVariantUnion() : padding(0) {}
	DefaultedVariantUnion(const DefaultedVariantUnion&) = default;
};

struct HoldsDefaultedUnion {
	unsigned int head;
	DefaultedVariantUnion member;
	HoldsDefaultedUnion() : head(0), member() {}
	HoldsDefaultedUnion(const HoldsDefaultedUnion&) = default;
};

int main() {
	const bool union_deleted = !__is_constructible(DefaultedVariantUnion, const DefaultedVariantUnion&);
	const bool enclosing_deleted = !__is_constructible(HoldsDefaultedUnion, const HoldsDefaultedUnion&);
	return union_deleted && enclosing_deleted ? 42 : 0;
}
