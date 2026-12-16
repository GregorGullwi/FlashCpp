// Nested constexpr calls consume the same published operand types as static
// data members. The static member is initialized after the call sites that
// read it, and both native widths produce an observable result.
template <class T>
struct ConstexprCallOperand {
	static constexpr T value = static_cast<T>(9);
};

constexpr int leaf(int value) noexcept {
	return value + 1;
}

constexpr int middle(int value) noexcept {
	return leaf(value) + leaf(value);
}

static_assert(middle(static_cast<int>(ConstexprCallOperand<int>::value)) == 20);
static_assert(middle(static_cast<int>(ConstexprCallOperand<long>::value)) == 20);

int main() {
	const int narrow = middle(static_cast<int>(ConstexprCallOperand<int>::value));
	const int wide = middle(static_cast<int>(ConstexprCallOperand<long>::value));

	return narrow == 20 && wide == 20 ? 0 : 1;
}
