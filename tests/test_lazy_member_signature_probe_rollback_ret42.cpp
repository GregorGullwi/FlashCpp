// Behavioral guard for repeated specifier queries over lazy class-template
// members: the first successful signature probe commits its required type state
// and later queries reuse that committed signature rather than allocating new
// shells. Mixed integer widths and alternate declaration orders keep the later
// committed member bodies usable. This test runs on the base compiler too; the
// count/state assertions that distinguish probe journaling live in
// FrontendContextTests doctests.

template <class T>
struct NarrowStore {
	T value;
	long long total(T input) const { return static_cast<long long>(value) + static_cast<long long>(sizeof(input)); }
};

using NarrowMember = decltype(&NarrowStore<short>::total);

template <class T>
struct WideStore {
	long long total(T input) const { return static_cast<long long>(value) * 2 + static_cast<long long>(sizeof(input)); }
	T value;
};

using WideMember = decltype(&WideStore<long long>::total);

template <class Store, class T>
long long read_store(const Store& store, T input) {
	return store.total(input);
}

template <class T>
struct ByteStore {
	T value;
	long long total(T input) const { return static_cast<long long>(value) + static_cast<long long>(sizeof(input)); }
};

using ByteMember = decltype(&ByteStore<char>::total);

int main() {
	NarrowStore<short> narrow{3};
	WideStore<long long> wide{10};
	ByteStore<char> bytes{5};
	const long long sum = read_store(narrow, static_cast<short>(7)) +
		read_store(wide, static_cast<long long>(8)) + read_store(bytes, static_cast<char>(9));
	const long long expected = (3LL + static_cast<long long>(sizeof(short))) +
		(20LL + static_cast<long long>(sizeof(long long))) + (5LL + static_cast<long long>(sizeof(char)));
	if (sizeof(NarrowMember) == 0 || sizeof(WideMember) == 0 || sizeof(ByteMember) == 0) {
		return 1;
	}
	return sum == expected ? 42 : 1;
}
