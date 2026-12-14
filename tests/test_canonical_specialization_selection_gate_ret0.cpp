// A flat specialization key strips top-level cv as a compatibility fallback,
// so Pick<const int> could reuse the Pick<int> declaration. Canonical identity
// keeps the cv-qualified argument distinct: a request may select a declaration
// only when both publish the same interned specialization id. Converted and
// forwarded spellings of one value must still share a declaration, and partial
// selection must keep choosing the same primary's pattern.
template <class T>
struct Pick {
	static constexpr int tag = 0;
};

template <>
struct Pick<int> {
	static constexpr int tag = 1;
};

template <>
struct Pick<long long> {
	static constexpr int tag = 2;
};

struct Widget {
	int member;
};

template <>
struct Pick<const Widget> {
	static constexpr int tag = 3;
};

template <>
struct Pick<Widget*> {
	static constexpr int tag = 4;
};

// An equivalent converted value must not be rejected by the gate.
template <unsigned N>
struct Converted {
	static constexpr int tag = 0;
};

template <>
struct Converted<4294967295u> {
	static constexpr int tag = 7;
};

template <unsigned N>
struct Forwarded {
	using type = Converted<N>;
};

// Partial patterns are gated on the primary they were declared under.
template <class T>
struct Shape {
	static constexpr int tag = 0;
};

template <class T>
struct Shape<T*> {
	static constexpr int tag = 5;
};

template <class T, int N>
struct Grid {
	static constexpr int tag = 0;
};

template <int N>
struct Grid<long long, N> {
	static constexpr int tag = N;
};

int main() {
	if (Pick<int>::tag != 1) {
		return 1;
	}
	if (Pick<const int>::tag != 0) {
		return 2;
	}
	if (Pick<long long>::tag != 2) {
		return 3;
	}
	if (Pick<const long long>::tag != 0) {
		return 4;
	}
	if (Pick<Widget*>::tag != 4) {
		return 5;
	}
	if (Pick<const Widget*>::tag != 0) {
		return 6;
	}
	if (Pick<const Widget>::tag != 3) {
		return 7;
	}
	if (Pick<Widget>::tag != 0) {
		return 8;
	}
	if (Forwarded<4294967295u>::type::tag != 7) {
		return 9;
	}
	if (Converted<4294967295u>::tag != 7) {
		return 10;
	}
	if (Shape<const Widget*>::tag != 5) {
		return 11;
	}
	if (Shape<unsigned long long>::tag != 0) {
		return 12;
	}
	if (Grid<long long, 9>::tag != 9) {
		return 13;
	}
	if (Grid<const int, 3>::tag != 0) {
		return 14;
	}
	return 0;
}
