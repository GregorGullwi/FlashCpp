// Implicit copy constructors have no initializer expression, so the class-level
// view must rank the same candidates as the published initializer fact. Each
// member declares a const-volatile copy constructor before a forwarding template;
// from a const member lvalue the template is the better conversion and wins.
// A mutable-reference copy constructor would make the enclosing implicit copy
// constructor take a non-const reference, which cannot copy a const source.
int narrow_calls = 0;
int wide_calls = 0;

struct NarrowBox {
	short value;
	int route;
	NarrowBox(short v) : value(v), route(0) {}
	NarrowBox(const volatile NarrowBox& other) : value(other.value), route(1) { narrow_calls += 1; }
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
	CharBox(const volatile CharBox& other) : value(other.value), route(1) { narrow_calls += 1; }
	template <typename U> CharBox(const U& other) noexcept : value(other.value), route(3) { narrow_calls += 10; }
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

int main() {
	MixedWidth source(static_cast<short>(7), 100000000007LL);
	MixedWidth copy = source;
	if (copy.narrow.route != 3 || copy.narrow.value != 7 || copy.wide.route != 3 || copy.wide.value != 100000000007LL ||
		copy.marker != 0 || narrow_calls != 10 || wide_calls != 10) {
		return 1;
	}

	SmallShape small(static_cast<char>(11));
	const SmallShape const_small(static_cast<char>(13));
	SmallShape small_copy = const_small;
	if (small_copy.tiny.route != 3 || small_copy.tiny.value != 13 || narrow_calls != 20) {
		return 2;
	}
	return small.tiny.value == 11 ? 0 : 3;
}
