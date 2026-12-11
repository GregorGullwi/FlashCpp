// Control case, not a regression for the move-subobject bug: const M& and
// const volatile M& subobjects have always made the implicit copy constructor
// take const Outer&, so this file already passed before the fix. It pins that
// the fix does not disturb the const path. Arrays, aliases, a base, and a
// class-template instantiation are covered.
struct ConstWide {
	long long value;
	ConstWide(long long v) : value(v) {}
	ConstWide(const volatile ConstWide& other) : value(other.value) {}
};
struct ConstNarrow {
	short value;
	ConstNarrow() : value(0) {}
	ConstNarrow(short v) : value(v) {}
	ConstNarrow(const ConstNarrow& other) : value(other.value) {}
};
using ConstAlias = ConstNarrow;
template <typename T>
struct ConstBox {
	T value;
	ConstBox(T v) : value(v) {}
	ConstBox(const ConstBox& other) : value(other.value) {}
};
struct ConstBase {
	int tag;
	ConstBase(int v) : tag(v) {}
	ConstBase(const ConstBase& other) : tag(other.tag) {}
};
struct Outer : ConstBase {
	ConstWide wide;
	ConstNarrow narrow[2];
	ConstAlias aliased;
	ConstBox<char> boxed;
	Outer(long long w, short n, short a, char b) : ConstBase(23), wide(w), aliased(a), boxed(b) {
		narrow[0].value = n;
		narrow[1].value = static_cast<short>(n + 1);
	}
};

static_assert(__is_constructible(Outer, const Outer&), "const subobjects accept a const source");
static_assert(!__is_constructible(Outer, volatile Outer&), "const Outer& cannot bind a volatile source");

int main() {
	const Outer source(4294967301LL, static_cast<short>(13), static_cast<short>(17), 'q');
	Outer copy = source;
	if (copy.tag != 23 || copy.wide.value != 4294967301LL || copy.narrow[0].value != 13 ||
		copy.aliased.value != 17 || copy.boxed.value != 'q') {
		return 1;
	}
	return __is_constructible(Outer, const Outer&) ? 0 : 2;
}
