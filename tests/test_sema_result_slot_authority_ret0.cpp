// A conversion annotation that follows normalization must refresh the ExprId
// result arena record in place. The slot only carries the handle; if a fresh
// slot replaced it without carrying the handle over, the published record would
// become unreachable and later type queries would see a stale operator result.
// decltype intentionally keeps the selected declaration's spelling, so it is
// checked separately from the published converted type.

struct Metrics {
	long long total;
	int count;
};

template <class T>
struct Box {
	T value;
	Metrics metrics;

	constexpr Box operator+(const Box& other) const {
		return {static_cast<T>(value + other.value), {metrics.total + other.metrics.total, metrics.count + other.metrics.count}};
	}

	constexpr operator int() const {
		return static_cast<int>(value) * 2 + metrics.count;
	}
};

using NarrowBox = Box<signed char>;

static long long takeWide(long long value) {
	return value;
}

template <class T>
constexpr int normalizedThenConverted(const Box<T>& lhs, const Box<T>& rhs) {
	// Normalization publishes the operator result first; the return conversion
	// then annotates the same slot with the selected conversion operator.
	int combined = lhs + rhs;
	static_assert(__is_same(decltype(lhs + rhs), Box<T>));
	static_assert(__is_same(decltype(combined), int));
	return combined + 3;
}

int main() {
	const NarrowBox a{3, {10LL, 1}};
	const NarrowBox b{4, {20LL, 2}};
	static_assert(__is_same(decltype(a + b), NarrowBox));
	static_assert(sizeof(NarrowBox) > sizeof(int));
	static_assert(sizeof(Metrics) >= sizeof(long long) + sizeof(int));

	// The operator result is normalized before the by-value call annotates it.
	if (takeWide(a + b) != 17LL) {
		return 1;
	}
	if (normalizedThenConverted(a, b) != 20) {
		return 2;
	}

	// A nested instantiation exercises the same lifecycle with a different width.
	const Box<long long> wide{7LL, {3LL, 0}};
	const Box<long long> addend{5LL, {4LL, 1}};
	if (normalizedThenConverted(wide, addend) != 28) {
		return 3;
	}
	return 0;
}
