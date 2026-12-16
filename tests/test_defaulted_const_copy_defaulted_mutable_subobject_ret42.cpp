// A shallow explicitly defaulted subobject copy is not a transparent edge for
// a const source: `M(M&) = default` cannot bind `const M`, so an enclosing
// `D(const D&) = default` is deleted. A cv-compatible defaulted subobject copy
// still descends into its own subobjects and keeps the enclosing copy viable.
// Mixed native widths, a struct member and a template cover the classifier
// paths; the final query is the const-compatible control.
struct DefaultedMutableOnly {
	unsigned long long wide;
	unsigned short narrow;
	DefaultedMutableOnly() : wide(0), narrow(0) {}
	DefaultedMutableOnly(DefaultedMutableOnly&) = default;
};

struct DefaultedConstCopy {
	unsigned int tag;
	DefaultedConstCopy() : tag(0) {}
	DefaultedConstCopy(const DefaultedConstCopy&) = default;
};

struct ConstDefaultedHolder {
	unsigned short head;
	DefaultedMutableOnly value;
	ConstDefaultedHolder() : head(0), value() {}
	ConstDefaultedHolder(const ConstDefaultedHolder&) = default;
};

template <typename T>
struct ConstDefaultedBox {
	unsigned long long head;
	T value;
	ConstDefaultedBox() : head(0), value() {}
	ConstDefaultedBox(const ConstDefaultedBox&) = default;
};

int main() {
	const bool plain_deleted = !__is_constructible(ConstDefaultedHolder, const ConstDefaultedHolder&);
	const bool boxed_deleted = !__is_constructible(ConstDefaultedBox<DefaultedMutableOnly>, const ConstDefaultedBox<DefaultedMutableOnly>&);
	const bool const_defaulted_usable = __is_constructible(ConstDefaultedBox<DefaultedConstCopy>, const ConstDefaultedBox<DefaultedConstCopy>&);
	return plain_deleted && boxed_deleted && const_defaulted_usable ? 42 : 0;
}
