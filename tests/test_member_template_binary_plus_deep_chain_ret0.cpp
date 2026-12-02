// Deep-targeted regression: chained member-template operator+ bodies must
// instantiate and bind at every level without relying on a raised stack limit.
// Each level forwards to the next, so the return value depends on all 24 bodies
// being selected rather than on one cached declaration.
template<int N>
struct AddChain {
	template<class V>
	V operator+(V rhs) const {
		AddChain<N - 1> inner;
		return static_cast<V>((inner + rhs) + 1);
	}
};

template<>
struct AddChain<0> {
	template<class V>
	V operator+(V rhs) const {
		return static_cast<V>(rhs + 2);
	}
};

int main() {
	AddChain<24> chain;
	int value = 0;
	int result = chain + value;
	return result - 26;
}
