// Unkeyable class-template requests (an omitted default argument here) still
// need cycle state. That state used to live in the process-global
// InstantiationQueue keyed by spelling plus flat argument projections. A
// class-template request whose primary and arguments cannot publish a canonical
// specialization identity now keeps its in-flight set in the owning
// FrontendContext, journaled like the canonical set, so a speculative entry or
// exit rolls back and two contexts never share a marker. This test keeps the
// source-level behavior green through that migration: same-named primaries in
// distinct namespaces, mixed native widths, a struct, a partial, a pack, a
// reversed declaration/use order and a recursive instantiation that repeatedly
// enters and leaves the flat cycle state.
//
// NON-VACUITY: the two namespaces use the same `Box` spelling and the same
// argument shapes. Collapsing the flat cycle key to an unqualified stem (or to
// process-global storage shared across contexts) makes the repeated reads fall
// through to a single namespace and the assertions below fail.
struct FlatWide {
	long long big;
	unsigned short small;
};

namespace left_flat {
template <class T, class U = int>
struct Box {
	static constexpr int tag = 0;
};

template <class T>
struct Box<T, int> {
	static constexpr int tag = 11;
};

template <>
struct Box<FlatWide, long long> {
	static constexpr int tag = 13;
};

template <class... Ts>
struct Pack {
	static constexpr int tag = 40;
};

template <>
struct Pack<> {
	static constexpr int tag = 41;
};

template <class T>
struct Pack<T> {
	static constexpr int tag = 42;
};

template <int N, class U = int>
struct Chain {
	static constexpr int tag = Chain<N - 1>::tag + 1;
};

template <class U>
struct Chain<0, U> {
	static constexpr int tag = 0;
};
}

// First use happens before the second primary exists.
constexpr int left_first = left_flat::Box<char>::tag;

namespace right_flat {
template <class T, class U = int>
struct Box {
	static constexpr int tag = 0;
};

template <class T>
struct Box<T, int> {
	static constexpr int tag = 21;
};

template <>
struct Box<FlatWide, long long> {
	static constexpr int tag = 23;
};

template <class... Ts>
struct Pack {
	static constexpr int tag = 50;
};

template <>
struct Pack<> {
	static constexpr int tag = 51;
};

template <class T>
struct Pack<T> {
	static constexpr int tag = 52;
};
}

// Reversed order: the second namespace is requested first, then the first is
// repeated after both primaries are visible.
constexpr int right_first = right_flat::Box<char>::tag;
constexpr int left_repeat = left_flat::Box<char>::tag;
constexpr int right_repeat = right_flat::Box<char>::tag;
constexpr int left_wide = left_flat::Box<FlatWide, long long>::tag;
constexpr int right_wide = right_flat::Box<FlatWide, long long>::tag;
constexpr int left_wide_ptr = left_flat::Box<FlatWide*, long long>::tag;
constexpr int right_wide_ptr = right_flat::Box<FlatWide*, long long>::tag;
constexpr int left_long = left_flat::Box<long long>::tag;
constexpr int right_long = right_flat::Box<long long>::tag;
constexpr int left_empty_pack = left_flat::Pack<>::tag;
constexpr int right_empty_pack = right_flat::Pack<>::tag;
constexpr int left_one_pack = left_flat::Pack<FlatWide>::tag;
constexpr int right_one_pack = right_flat::Pack<FlatWide>::tag;
constexpr int chain_value = left_flat::Chain<5>::tag;

static_assert(left_first == 11 && left_repeat == 11);
static_assert(right_first == 21 && right_repeat == 21);
static_assert(left_wide == 13 && right_wide == 23);
static_assert(left_wide_ptr == 0 && right_wide_ptr == 0);
static_assert(left_long == 11 && right_long == 21);
static_assert(left_empty_pack == 41 && right_empty_pack == 51);
static_assert(left_one_pack == 42 && right_one_pack == 52);
static_assert(chain_value == 5);

int main() {
	if (left_first != 11 || left_repeat != 11) {
		return 1;
	}
	if (right_first != 21 || right_repeat != 21) {
		return 2;
	}
	if (left_wide != 13 || right_wide != 23) {
		return 3;
	}
	if (left_wide_ptr != 0 || right_wide_ptr != 0) {
		return 4;
	}
	if (left_long != 11 || right_long != 21) {
		return 5;
	}
	if (left_empty_pack != 41 || right_empty_pack != 51) {
		return 6;
	}
	if (left_one_pack != 42 || right_one_pack != 52) {
		return 7;
	}
	if (chain_value != 5) {
		return 8;
	}
	return 0;
}
