// A dependent call site must also see the class-owned member template operator+.
// The constexpr check makes the selected body observable at compile time.
template<class T>
struct TBox {
	template<class V>
	constexpr V operator+(V rhs) const {
		return static_cast<V>(rhs + sizeof(T));
	}
};

template<class T>
constexpr int use_plus(T box, int value) {
	return box + value;
}

static_assert(use_plus(TBox<char>{}, 2) == 3);

int main() {
	TBox<int> box;
	return use_plus(box, 5) - 9;
}
