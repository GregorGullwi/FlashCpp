// Expression-type queries must read published semantic results: identifiers,
// literals, nested member/cast/subscript calls, ternary arguments, and returns
// have to keep one value category across mixed native widths, structs, and
// templates.
int copies = 0;
int moves = 0;

struct Wide {
	long long big;
	short small;
};

template<typename T>
struct Box {
	T item;
	Box(T v) : item(v) {}
	Box(const Box& other) : item(other.item) { ++copies; }
	Box(Box&& other) : item(static_cast<T&&>(other.item)) { ++moves; }
	T get() const { return item; }
};

struct Inner {
	Box<short> box;
	Inner(short v) : box(v) {}
};

struct Outer {
	Inner inner;
	Wide wide;
	Outer(short v, long long w) : inner(v), wide{w, v} {}
};

Outer make_outer(short v, long long w) {
	return Outer(v, w);
}

long long pick(long long a, long long b, bool choose_first) {
	return choose_first ? a : b;
}

int consume(long long value, short small) {
	return static_cast<int>(value + small);
}

int main() {
	Outer object(static_cast<short>(5), 9LL);
	Box<short> local(static_cast<short>(7));
	Box<short> from_lvalue = local;
	if (copies != 1 || from_lvalue.item != 7) {
		return 1;
	}
	Box<short> from_xvalue = static_cast<Box<short>&&>(local);
	if (moves != 1 || from_xvalue.item != 7) {
		return 2;
	}

	short indexed[2] = {static_cast<short>(3), static_cast<short>(4)};
	long long selected = pick(object.wide.big, static_cast<long long>(object.inner.box.get()), true);
	if (selected != 9LL) {
		return 3;
	}
	int ternary_argument = consume(selected, true ? indexed[1] : indexed[0]);
	if (ternary_argument != 13) {
		return 4;
	}

	Outer returned = object;
	if (copies != 2 || returned.wide.big != 9LL || returned.wide.small != 5) {
		return 5;
	}
	Outer made = make_outer(static_cast<short>(11), 13LL);
	if (made.inner.box.get() != 11 || made.wide.big != 13LL) {
		return 6;
	}

	const char* text = "literal";
	if (text[0] != 'l' || text[7] != '\0') {
		return 7;
	}
	long long widened = static_cast<long long>(indexed[0]) + 3LL;
	if (widened != 6LL) {
		return 8;
	}
	return 0;
}
