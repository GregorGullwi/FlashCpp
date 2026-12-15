// A self-recursive class specialization is first requested through an
// unqualified spelling (a namespace using-declaration) and re-entered from its
// own statically initialized member through the qualified spelling of the SAME
// primary. The two spellings produce different flat InstantiationKeys, but the
// canonical specialization TypeId is identical, so only the context-owned
// in-flight set can reject the re-entry. The base's spelling/TypeIndex queue
// cannot: its first re-entry sees a different flat key and proceeds.
//
// Coverage limit: on base d8d3dee7 this source still returns 0 because a flat
// compatibility mirror reuses the same generated type-map slot before the
// re-entry reaches cycle detection, so this file alone does not turn the guard
// into the deciding authority. The guard is made load-bearing by the native
// `context_cycle_guard_accepts_reentry` mutation in
// tests/architecture/run_canonical_types.py, which fails when beginInstantiation
// stops rejecting a second entry for the same canonical TypeId.
namespace ns {
template <class T>
struct Chain {
	static constexpr int tag = ns::Chain<T>::inner;
	static constexpr int inner = 0;
};

template <>
struct Chain<int> {
	static constexpr int inner = 11;
	static constexpr int tag = ns::Chain<int>::inner;
};

template <>
struct Chain<long long> {
	static constexpr int inner = 12;
	static constexpr int tag = ns::Chain<long long>::inner;
};
}

using ns::Chain;

// Unqualified first requests; each statically initialized member re-enters
// through the qualified spelling while the outer request is still in flight.
constexpr int narrow = Chain<int>::tag;
constexpr int wide = Chain<long long>::tag;

// Qualified repeats must reuse the completed canonical specializations.
constexpr int narrow_repeat = ns::Chain<int>::tag;
constexpr int wide_repeat = ns::Chain<long long>::tag;

// Pin the selected specializations' values at compile time as well as at run
// time: an identity-less generated-name row must be upgraded in place, not
// replaced by a primary instantiation that loses the exact spec's initializer.
static_assert(narrow == 11 && narrow_repeat == 11);
static_assert(wide == 12 && wide_repeat == 12);

int main() {
	if (narrow != 11 || narrow_repeat != 11) {
		return 1;
	}
	if (wide != 12 || wide_repeat != 12) {
		return 2;
	}
	return 0;
}
