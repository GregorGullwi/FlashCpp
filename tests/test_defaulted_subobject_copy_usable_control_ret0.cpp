// Control for subobject-deletion propagation: a defaulted copy stays usable
// when every subobject copy is usable. User-provided, defaulted, and implicit
// subobject copies must not be mistaken for deleted ones.
struct UserProvidedCopy {
	unsigned long long wide;
	unsigned short narrow;
	UserProvidedCopy() : wide(7), narrow(3) {}
	UserProvidedCopy(const UserProvidedCopy& other) : wide(other.wide), narrow(other.narrow) {}
};

struct DefaultedInner {
	unsigned int tag;
	UserProvidedCopy value;
	DefaultedInner() : tag(11), value() {}
	DefaultedInner(const DefaultedInner&) = default;
};

struct DefaultedOuter {
	unsigned char head;
	DefaultedInner inner;
	DefaultedOuter() : head(5), inner() {}
	DefaultedOuter(const DefaultedOuter&) = default;
};

template <typename T>
struct DefaultedBox {
	unsigned short tag;
	T value;
	DefaultedBox() : tag(9), value() {}
	DefaultedBox(const DefaultedBox&) = default;
};

int main() {
	const bool inner_constructible = __is_constructible(DefaultedInner, const DefaultedInner&);
	const bool outer_constructible = __is_constructible(DefaultedOuter, const DefaultedOuter&);
	const bool box_constructible = __is_constructible(DefaultedBox<UserProvidedCopy>, const DefaultedBox<UserProvidedCopy>&);
	DefaultedOuter source;
	DefaultedOuter copy(source);
	DefaultedBox<UserProvidedCopy> box_source;
	DefaultedBox<UserProvidedCopy> box_copy(box_source);
	return inner_constructible && outer_constructible && box_constructible &&
		copy.head == 5 && copy.inner.tag == 11 && copy.inner.value.wide == 7 && copy.inner.value.narrow == 3 &&
		box_copy.value.wide == 7 && box_copy.value.narrow == 3 ? 0 : 1;
}
