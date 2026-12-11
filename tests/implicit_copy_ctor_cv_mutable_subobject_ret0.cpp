// [class.copy.ctor]/8: a subobject with M(M&) forces the enclosing implicit
// copy constructor to take Outer&, so a const source must not be accepted.
// Mixed native widths, an alias, an array, a base, and a class template all
// participate in the derivation.
struct WideMut {
	long long value;
	WideMut(long long v) : value(v) {}
	WideMut(WideMut& other) : value(other.value) {}
};
struct NarrowMut {
	short value;
	NarrowMut() : value(0) {}
	NarrowMut(short v) : value(v) {}
	NarrowMut(NarrowMut& other) : value(other.value) {}
};
using NarrowAlias = NarrowMut;
template <typename T>
struct MutBox {
	T value;
	MutBox(T v) : value(v) {}
	MutBox(MutBox& other) : value(other.value) {}
};
struct MutBase {
	int tag;
	MutBase(int v) : tag(v) {}
	MutBase(MutBase& other) : tag(other.tag) {}
};
struct Outer : MutBase {
	WideMut wide;
	NarrowMut narrow[2];
	NarrowAlias aliased;
	MutBox<char> boxed;
	Outer(long long w, short n, short a, char b) : MutBase(11), wide(w), aliased(a), boxed(b) {
		narrow[0].value = n;
		narrow[1].value = static_cast<short>(n + 1);
	}
};

static_assert(!__is_constructible(Outer, const Outer&), "mutable subobjects reject a const source");
static_assert(__is_constructible(Outer, Outer&), "mutable subobjects accept a non-const source");
static_assert(!__is_constructible(Outer, volatile Outer&), "Outer& cannot bind a volatile source");

int main() {
	Outer source(100000000007LL, static_cast<short>(7), static_cast<short>(9), 'k');
	Outer copy = source;
	if (copy.tag != 11 || copy.wide.value != 100000000007LL || copy.narrow[0].value != 7 ||
		copy.aliased.value != 9 || copy.boxed.value != 'k') {
		return 1;
	}
	return __is_constructible(Outer, const Outer&) ? 2 : 0;
}
