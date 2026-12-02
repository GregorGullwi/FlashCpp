// Deep-targeted regression: chained member-template operator[] bodies must
// instantiate and bind at every level without relying on a raised stack limit.
// Each level forwards to the next, so the return value depends on all 24 bodies
// being selected rather than on one cached declaration.
template<int N>
struct SubscriptChain {
	template<class V>
	V operator[](V index) const {
		SubscriptChain<N - 1> inner;
		return static_cast<V>(inner[index] + 1);
	}
};

template<>
struct SubscriptChain<0> {
	template<class V>
	V operator[](V index) const {
		return static_cast<V>(index + 2);
	}
};

int main() {
	SubscriptChain<24> chain;
	int index = 0;
	int value = chain[index];
	return value - 26;
}
