// Unqualified member calls on a nested dependent receiver must rebind through
// the published type of the substituted object and instantiate the class
// template member lazily. Declarations are deliberately in reverse order.
template <class T>
struct PublishedBox {
	long measure(long value) const {
		return static_cast<long>(sizeof(T)) + value;
	}

	int measure(int value) const {
		return static_cast<int>(sizeof(T)) + value;
	}
};

template <class T>
struct PublishedOuter {
	int run(T value) const {
		return static_cast<int>(inner.measure(value));
	}

	PublishedBox<T> inner{};
};

int main() {
	const int narrow = PublishedOuter<int>{}.run(3);
	const int wide = PublishedOuter<long>{}.run(5L);
	const int expected_wide = static_cast<int>(sizeof(long)) + 5;

	return narrow == 7 && wide == expected_wide ? 0 : 1;
}
