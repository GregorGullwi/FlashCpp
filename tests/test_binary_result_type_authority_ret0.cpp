// Boundary 4 result-type authority: the type and size of a binary expression
// come from semantic analysis, not from the common operand type. sizeof()
// observes the difference: a comparison is bool, a logical operator is bool, a
// comma yields its RHS, an assignment yields its LHS, a shift yields the
// promoted LHS, and a spaceship yields the comparison category. The Box<T>
// instantiation and the nested record mix widths so the result cannot be
// inferred from one operand's category.
namespace std {
struct strong_ordering {
	long long value;
};
} // namespace std

template <class T>
struct Box {
	T value;
	long long operator+(const Box& other) const {
		return static_cast<long long>(value) + static_cast<long long>(other.value);
	}
};

struct Inner {
	short narrow;
	char byte;
};

struct Outer {
	Inner inner;
	long long wide;
};

int main() {
	char narrow = 1;
	short medium = 2;
	long long wide = 3;

	if (sizeof(narrow == medium) != sizeof(bool))
		return 1;
	if (sizeof(narrow && medium) != sizeof(bool))
		return 2;
	auto comma_result = (narrow, medium);
	if (sizeof(comma_result) != sizeof(short) || comma_result != medium)
		return 3;
	if (sizeof(narrow = medium) != sizeof(char))
		return 4;
	short compound = 1;
	auto compound_result = (compound += wide);
	if (sizeof(compound_result) != sizeof(short) || compound != 4 || compound_result != 4)
		return 5;
	if (sizeof(medium << wide) != sizeof(int))
		return 6;
	if (sizeof(narrow + wide) != sizeof(long long))
		return 7;
	auto ordering_result = narrow <=> medium;
	if (sizeof(ordering_result) != sizeof(std::strong_ordering))
		return 8;

	Box<short> box_a{3};
	Box<short> box_b{4};
	auto box_sum = box_a + box_b;
	if (sizeof(box_sum) != sizeof(long long))
		return 9;
	if (box_sum != 7)
		return 10;

	Outer outer_a{{1, 2}, 3};
	Outer outer_b{{1, 2}, 4};
	auto outer_sum = outer_a.inner.narrow + outer_b.wide;
	if (sizeof(outer_sum) != sizeof(long long))
		return 11;
	if (outer_sum != 5)
		return 12;
	return 0;
}
