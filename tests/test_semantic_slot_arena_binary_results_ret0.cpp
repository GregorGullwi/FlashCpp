// Expression-result authority guard for the pinned ExprId arena. Binary result
// types and sizes must come from the semantic result record, not from the
// operand conversion type kept for a cast. Nested expressions, integral
// promotion, compound narrowing, mixed native widths, records, and templates
// exercise the same result through several publication paths. The two calls in
// opposite order check that results do not depend on which shape is seen first.

template <class T>
struct ArenaWide {
	T value;

	long long operator+(const ArenaWide& other) const {
		return static_cast<long long>(value) + static_cast<long long>(other.value);
	}
};

struct ArenaMixed {
	short narrow;
	long long wide;
};

template <class T>
T arena_add(T lhs, T rhs) {
	return lhs + rhs;
}

int main() {
	unsigned char small = 200;
	short narrower = 100;
	long long wide = 3;

	if (sizeof(small + narrower) != sizeof(int)) {
		return 1;
	}
	if (sizeof(small + wide) != sizeof(long long)) {
		return 2;
	}

	int promoted = small + narrower;
	int nested = promoted + static_cast<int>(wide - 2);
	if (promoted != 300 || nested != 301) {
		return 3;
	}

	short compound = 1;
	auto compound_result = (compound += wide);
	if (sizeof(compound_result) != sizeof(short) || compound != 4 || compound_result != 4) {
		return 4;
	}

	ArenaWide<short> a{3};
	ArenaWide<short> b{4};
	auto struct_sum = a + b;
	if (sizeof(struct_sum) != sizeof(long long) || struct_sum != 7) {
		return 5;
	}

	ArenaMixed record{1, 2};
	auto mixed_sum = record.narrow + record.wide;
	if (sizeof(mixed_sum) != sizeof(long long) || mixed_sum != 3) {
		return 6;
	}

	int first = arena_add<short>(1, 2) + arena_add<int>(3, 4);
	int second = arena_add<int>(3, 4) + arena_add<short>(1, 2);
	if (first != 10 || second != 10) {
		return 7;
	}
	return 0;
}
