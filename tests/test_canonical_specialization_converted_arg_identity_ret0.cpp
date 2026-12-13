// Equivalent converted arguments must select one specialization. A key built
// from the raw integral projection splits A<-1> from A<4294967295u> when the
// destination parameter is unsigned; the canonical key must not.
template <unsigned N>
struct Converted {
	static constexpr int tag = 0;
};

template <>
struct Converted<4294967295u> {
	static constexpr int tag = 7;
};

template <int N>
struct Forwarded {
	using type = Converted<N>;
};

// Instantiate the forwarded spelling first, then the direct one, so a
// request-order cache cannot hide the identity mismatch.
constexpr int from_forwarded = Forwarded<-1>::type::tag;
constexpr int from_direct = Converted<4294967295u>::tag;

int main() {
	if (from_forwarded != 7) {
		return 1;
	}
	if (from_direct != 7) {
		return 2;
	}
	if (Converted<-1>::tag != 7) {
		return 3;
	}
	if (Converted<1u>::tag != 0) {
		return 4;
	}
	return 0;
}
