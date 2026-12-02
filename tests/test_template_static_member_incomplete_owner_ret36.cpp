// A class-template static data member names a member variable template of a
// derived class-template specialization that is still mid-instantiation. The
// member declaration is published on the primary base, so the qualified result
// must bind structurally instead of falling back to lexer replay. Mixed native
// widths and a struct case make the selected specialization observable.
template <typename T, typename U>
struct Measure {
	static constexpr int value = sizeof(T) + sizeof(U) + 1;
};

template <typename T>
struct Base {
	template <typename U>
	static constexpr int count = Measure<T, U>::value;
};

template <typename T>
struct Derived : Base<T> {};

template <typename T>
struct Holder {
	static constexpr int value = Derived<T>::template count<T>;
};

struct Wide {
	unsigned long long high;
	unsigned char low;
};

int main() {
	return Holder<unsigned char>::value + Holder<Wide>::value;
}
