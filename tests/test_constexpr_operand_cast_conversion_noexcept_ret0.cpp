// A class operand of static_cast is typed from sema's published expression
// result in noexcept queries, so the selected conversion operator's exception
// specification decides the answer. The throwing conversion is declared after
// the query that observes the safe one, and widths are mixed across the pair.
template <class T>
struct ConstexprNoThrowConversion {
	constexpr operator T() const noexcept {
		return static_cast<T>(5);
	}
};

constexpr int queryNoThrowConversion() {
	ConstexprNoThrowConversion<int> value{};

	return noexcept(static_cast<int>(value)) ? 2 : 0;
}

template <class T>
struct ConstexprThrowingConversion {
	operator T() const {
		return static_cast<T>(6);
	}
};

constexpr int queryThrowingConversion() {
	ConstexprThrowingConversion<long> value{};

	return noexcept(static_cast<long>(value)) ? 0 : 8;
}

int main() {
	return queryNoThrowConversion() + queryThrowingConversion() == 10 ? 0 : 1;
}
