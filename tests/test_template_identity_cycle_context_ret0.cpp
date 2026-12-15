// Class-template requests that publish a canonical specialization identity use
// context-owned in-flight and completion state keyed by that TypeId instead of
// the process-global spelling/TypeIndex queue. Same-named primaries in distinct
// namespaces, mixed native widths, a struct argument and a value argument must
// keep separate declarations in either use order. The second primary is
// declared after the first use so neither the flat instance-key stem nor the
// process-global queue can rely on both being visible when the first request
// is made. The two namespaces deliberately use different struct arguments:
// same spelling with identical arguments still collides in the generated
// $hash type-map name before identity can be consulted (KNOWN_ISSUES).
struct IdentityPair {
	int small_value;
	long long wide_value;
};

struct OtherIdentityPair {
	unsigned short small_value;
	unsigned long long wide_value;
};

namespace north {
template <class T>
struct Pick {
	static constexpr int tag = 0;
};

template <>
struct Pick<int> {
	static constexpr int tag = 11;
};

template <>
struct Pick<long long> {
	static constexpr int tag = 12;
};

template <>
struct Pick<IdentityPair> {
	static constexpr int tag = 13;
};
}

constexpr int first_north_int = north::Pick<int>::tag;

namespace south {
template <class T>
struct Pick {
	static constexpr int tag = 0;
};

template <>
struct Pick<short> {
	static constexpr int tag = 21;
};

template <>
struct Pick<unsigned long long> {
	static constexpr int tag = 22;
};

template <>
struct Pick<OtherIdentityPair> {
	static constexpr int tag = 23;
};
}

template <class T, T Value>
struct Marked {
	static constexpr int tag = 0;
};

template <>
struct Marked<int, 7> {
	static constexpr int tag = 31;
};

template <>
struct Marked<long long, 7> {
	static constexpr int tag = 32;
};

template <class T>
struct Partial {
	static constexpr int tag = 0;
};

template <class T>
struct Partial<T*> {
	static constexpr int tag = 41;
};

constexpr int first_south_short = south::Pick<short>::tag;
constexpr int repeat_north_int = north::Pick<int>::tag;
constexpr int repeat_south_short = south::Pick<short>::tag;
constexpr int north_struct = north::Pick<IdentityPair>::tag;
constexpr int south_struct = south::Pick<OtherIdentityPair>::tag;
constexpr int north_wide = north::Pick<long long>::tag;
constexpr int south_wide = south::Pick<unsigned long long>::tag;
constexpr int marked_int = Marked<int, 7>::tag;
constexpr int marked_long = Marked<long long, 7>::tag;
constexpr int partial_pointer = Partial<IdentityPair*>::tag;

int main() {
	if (first_north_int != 11 || repeat_north_int != 11) {
		return 1;
	}
	if (first_south_short != 21 || repeat_south_short != 21) {
		return 2;
	}
	if (north_struct != 13 || south_struct != 23) {
		return 3;
	}
	if (north_wide != 12 || south_wide != 22) {
		return 4;
	}
	if (marked_int != 31 || marked_long != 32) {
		return 5;
	}
	if (partial_pointer != 41) {
		return 6;
	}
	if (north::Pick<short>::tag != 0 || south::Pick<int>::tag != 0) {
		return 7;
	}
	return 0;
}
