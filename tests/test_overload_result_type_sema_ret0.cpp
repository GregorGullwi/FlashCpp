// Boundary 4: a resolved binary operator's result type comes from semantic
// analysis, including a member operator whose return type names its own class
// and a free operator with a self-referencing parameter.
struct Box {
	int value;

	Box operator+(const Box& other) const {
		return {static_cast<int>(value + other.value)};
	}
};

Box operator-(Box lhs, int rhs) {
	return {static_cast<int>(lhs.value - rhs)};
}

template <class T>
struct Wrapper {
	T value;

	Wrapper<T> operator*(const Wrapper& other) const {
		return {static_cast<T>(value * other.value)};
	}
};

using Wrapped = Wrapper<long>;

struct AutoBox {
	int value;

	auto operator+(const AutoBox& other) const {
		return value + other.value;
	}
};

int takeBox(Box value) {
	return value.value;
}

int main() {
	Box left{5};
	Box right{3};
	static_assert(__is_same(decltype(left + right), Box));
	static_assert(__is_same(decltype(left - 2), Box));
	if ((left + right).value != 8) {
		return 1;
	}
	if ((left - 2).value != 3) {
		return 2;
	}

	Wrapped first{3};
	Wrapped second{4};
	static_assert(__is_same(decltype(first * second), Wrapped));
	if ((first * second).value != 12) {
		return 3;
	}
	// A by-value call annotates the operator result after normalization; the
	// published result must survive that slot mutation.
	if (takeBox(left + right) != 8) {
		return 4;
	}

	AutoBox deduced_a{3};
	AutoBox deduced_b{4};
	static_assert(__is_same(decltype(deduced_a + deduced_b), int));
	if ((deduced_a + deduced_b) != 7) {
		return 5;
	}
	return 0;
}
