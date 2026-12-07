// Published expression results must survive re-normalization of expressions
// that never receive a semantic slot. The publish path used to dereference a
// disengaged optional in that case and could invalidate a result published for
// a different expression, letting a stale published type reach a type query.

struct Box {
	int value;

	constexpr auto operator+(const Box& other) const {
		return value + other.value;
	}
};

template <typename T>
constexpr int replayOperatorResult(const T& lhs, const T& rhs) {
	auto combined = lhs + rhs;
	static_assert(__is_same(decltype(lhs + rhs), int));
	static_assert(__is_same(decltype(combined), int));
	return combined + 7;
}

int main() {
	const Box a{2};
	const Box b{5};
	static_assert(__is_same(decltype(a + b), int));
	return replayOperatorResult(a, b) == 14 ? 0 : 1;
}
