// Keyable exact specializations are published only in the context-owned
// identity registry; the flat spelling/argument map stays authoritative for
// unkeyable shapes. Same-named primaries in distinct namespaces, mixed native
// widths, struct and pointer arguments, a converted value argument, and a use
// that precedes the second primary all have to keep their own declaration in
// either use order. The namespaces use different argument shapes so the test
// exercises identity rather than the generated $hash stem (KNOWN_ISSUES).
struct WidePair {
	long long wide;
	unsigned char tag;
};

struct NarrowPair {
	short narrow;
};

namespace first {
template <class T>
struct Tag {
	static constexpr int value = 0;
};

template <>
struct Tag<int> {
	static constexpr int value = 11;
};

template <>
struct Tag<WidePair> {
	static constexpr int value = 12;
};
}

// Use both specializations before the second primary is declared.
constexpr int first_int = first::Tag<int>::value;
constexpr int first_struct = first::Tag<WidePair>::value;

namespace second {
template <class T>
struct Tag {
	static constexpr int value = 0;
};

template <>
struct Tag<long long> {
	static constexpr int value = 21;
};

template <>
struct Tag<NarrowPair> {
	static constexpr int value = 22;
};
}

template <class T, T Value>
struct Marked {
	static constexpr int value = 0;
};

template <>
struct Marked<int, 7> {
	static constexpr int value = 31;
};

template <>
struct Marked<unsigned long long, 7> {
	static constexpr int value = 32;
};

template <class T>
struct PtrTag {
	static constexpr int value = 0;
};

template <>
struct PtrTag<WidePair*> {
	static constexpr int value = 41;
};

template <>
struct PtrTag<NarrowPair*> {
	static constexpr int value = 42;
};

constexpr int second_wide = second::Tag<long long>::value;
constexpr int second_struct = second::Tag<NarrowPair>::value;

int main() {
	if (first_int != 11 || first_struct != 12) {
		return 1;
	}
	if (second_wide != 21 || second_struct != 22) {
		return 2;
	}
	// A shape with no exact specialization still selects the primary, even
	// when the other namespace specializes that same argument shape.
	if (first::Tag<long long>::value != 0 || second::Tag<int>::value != 0) {
		return 3;
	}
	if (Marked<int, 7>::value != 31 || Marked<unsigned long long, 7>::value != 32) {
		return 4;
	}
	if (PtrTag<WidePair*>::value != 41 || PtrTag<NarrowPair*>::value != 42) {
		return 5;
	}
	// Repeated use after both primaries are visible must reuse the same
	// declaration rather than creating a second one from a flat mirror.
	if (first::Tag<int>::value != 11 || second::Tag<NarrowPair>::value != 22) {
		return 6;
	}
	if (PtrTag<WidePair*>::value != 41 || first::Tag<WidePair>::value != 12) {
		return 7;
	}
	return 0;
}
