// Behavioral guard for lazily materialized class-template member bodies:
// specifier queries and later calls across mixed native widths, a struct
// parameter, nested template owners, and alternate declaration order still
// reach the concrete bodies and produce their results. This test also passes
// on the base compiler; rolled-back speculative materialization restores the
// lazy registry, outer bindings, and member state as pinned by the
// FrontendContextTests doctests.

template <class T>
struct LazyProbeBox {
	T value;
	long long compute(T input) const {
		return static_cast<long long>(value) + static_cast<long long>(input) * 2 + static_cast<long long>(sizeof(T));
	}
};

struct PairBox {
	int value;
};

template <class T>
struct LazyProbePair {
	long long combine(PairBox input, T scale) const {
		return static_cast<long long>(input.value) + static_cast<long long>(scale) * 3;
	}
};

template <class T>
struct ReorderedLazyProbeBox {
	long long compute(T input) const {
		return static_cast<long long>(value) + static_cast<long long>(sizeof(input));
	}
	T value;
};

using LazyProbeMember = decltype(&LazyProbeBox<short>::compute);
using LazyProbePairMember = decltype(&LazyProbePair<long long>::combine);
using ReorderedLazyProbeMember = decltype(&ReorderedLazyProbeBox<int>::compute);

int main() {
	LazyProbeBox<short> narrow{4};
	LazyProbeBox<long long> wide{5};
	LazyProbePair<int> pair_box{};
	ReorderedLazyProbeBox<int> reordered{6};
	const long long narrow_value = narrow.compute(static_cast<short>(3));
	const long long wide_value = wide.compute(static_cast<long long>(6));
	const long long pair_value = pair_box.combine(PairBox{7}, 2);
	const long long reordered_value = reordered.compute(8);
	const long long expected = 4LL + 6LL + static_cast<long long>(sizeof(short)) + 5LL + 12LL + static_cast<long long>(sizeof(long long)) +
		7LL + 6LL + 6LL + static_cast<long long>(sizeof(int));
	if (sizeof(LazyProbeMember) == 0 || sizeof(LazyProbePairMember) == 0 || sizeof(ReorderedLazyProbeMember) == 0) return 1;
	if (narrow_value + wide_value + pair_value + reordered_value != expected) return 2;
	return 42;
}
