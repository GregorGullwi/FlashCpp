// Implicit copy constructors have no initializer expression, so the class-level
// view must rank the same candidates as the published initializer fact. The
// referent cv of the enclosing implicit copy constructor now comes from its
// subobjects: const (or const volatile) member copy constructors keep it const,
// while a mutable-reference copy constructor makes it non-const. Both shapes
// are covered here, together with a forwarding template that competes with the
// declared copy constructor inside the implicit copy constructor body.
int narrow_calls = 0;
int wide_calls = 0;
int mutable_calls = 0;

struct NarrowBox {
	short value;
	int route;
	NarrowBox(short v) : value(v), route(0) {}
	NarrowBox(const NarrowBox& other) : value(other.value), route(1) { narrow_calls += 1; }
	template <typename U> NarrowBox(const U& other) noexcept : value(other.value), route(3) { narrow_calls += 10; }
};

struct WideBox {
	long long value;
	int route;
	WideBox(long long v) : value(v), route(0) {}
	WideBox(const volatile WideBox& other) : value(other.value), route(1) { wide_calls += 1; }
	template <typename U> WideBox(const U& other) noexcept : value(other.value), route(3) { wide_calls += 10; }
};

struct CharBox {
	char value;
	int route;
	CharBox(char v) : value(v), route(0) {}
	CharBox(const CharBox& other) : value(other.value), route(1) { narrow_calls += 1; }
	template <typename U> CharBox(const U& other) noexcept : value(other.value), route(3) { narrow_calls += 10; }
};

struct MutableBox {
	short value;
	int route;
	MutableBox(short v) : value(v), route(0) {}
	MutableBox(MutableBox& other) : value(other.value), route(1) { mutable_calls += 1; }
	template <typename U> MutableBox(const U& other) noexcept : value(other.value), route(3) { mutable_calls += 10; }
};

struct MixedWidth {
	NarrowBox narrow;
	WideBox wide;
	int marker;
	MixedWidth(short n, long long w) : narrow(n), wide(w), marker(0) {}
};

struct SmallShape {
	CharBox tiny;
	SmallShape(char c) : tiny(c) {}
};

struct MutableHolder {
	MutableBox value;
	MutableHolder(short v) : value(v) {}
};

static_assert(!__is_constructible(MutableHolder, const MutableHolder&), "mutable member copy ctor makes the implicit copy ctor non-const");

int main() {
	MixedWidth source(static_cast<short>(7), 100000000007LL);
	MixedWidth copy = source;
	if (copy.narrow.route != 1 || copy.narrow.value != 7 || copy.wide.route != 3 || copy.wide.value != 100000000007LL ||
		copy.marker != 0 || narrow_calls != 1 || wide_calls != 10) {
		return 1;
	}

	SmallShape small(static_cast<char>(11));
	const SmallShape const_small(static_cast<char>(13));
	SmallShape small_copy = const_small;
	if (small_copy.tiny.route != 1 || small_copy.tiny.value != 13 || narrow_calls != 2) {
		return 2;
	}

	MutableHolder mutable_source(static_cast<short>(21));
	MutableHolder mutable_copy = mutable_source;
	if (mutable_copy.value.route != 1 || mutable_copy.value.value != 21 || mutable_calls != 1) {
		return 3;
	}
	return __is_constructible(MutableHolder, const MutableHolder&) || small.tiny.value != 11 ? 4 : 0;
}
