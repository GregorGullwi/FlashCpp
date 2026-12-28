// Three-segment template-id owner chains must resolve iteratively through
// published owner specialization identities, with bounded parser stack use.
// Every intermediate owner also publishes `Alias`, so the terminal member must
// come from the deepest enclosing specialization.

volatile long long runtime_value;

namespace deep_scope {
template <class T>
struct Unit {
	T value;
};
template <class T>
struct Quad {
	T first;
	T second;
	T third;
	T fourth;
};
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 2;
template <template <class> class TT>
constexpr long long holder_b = sizeof(TT<short>) + 4;
template <class T>
struct Outer {
	template <class U>
	using Alias = Unit<U>;
	template <class U>
	struct Middle {
		template <class V>
		using Alias = Unit<V>;
		template <class V>
		struct Inner {
			template <class W>
			using Alias = Quad<W>;
		};
	};
};
const long long *deep_int_char_short() { return &holder<Outer<int>::Middle<char>::Inner<short>::Alias>; }
const long long *deep_short_char_short() { return &holder<Outer<short>::Middle<char>::Inner<short>::Alias>; }
const long long *deep_int_long_short() { return &holder<Outer<int>::Middle<long long>::Inner<short>::Alias>; }
const long long *middle_alias() { return &holder<Outer<int>::Middle<char>::Alias>; }
const long long *outer_alias() { return &holder<Outer<int>::Alias>; }
const long long *deep_b() { return &holder_b<deep_scope::Outer<int>::Middle<char>::Inner<short>::Alias>; }
}

int main() {
	runtime_value = *deep_scope::deep_int_char_short();
	if (runtime_value != 34) {
		return 1;
	}
	runtime_value = *deep_scope::middle_alias();
	if (runtime_value != 10) {
		return 2;
	}
	runtime_value = *deep_scope::outer_alias();
	if (runtime_value != 10) {
		return 3;
	}
	runtime_value = *deep_scope::deep_b();
	if (runtime_value != 12) {
		return 4;
	}
	if (deep_scope::deep_int_char_short() == deep_scope::deep_short_char_short()) {
		return 5;
	}
	if (deep_scope::deep_int_char_short() == deep_scope::deep_int_long_short()) {
		return 6;
	}
	if (deep_scope::deep_int_char_short() == deep_scope::middle_alias()) {
		return 7;
	}
	if (deep_scope::deep_int_char_short() == deep_scope::outer_alias()) {
		return 8;
	}
	if (deep_scope::deep_int_char_short() == deep_scope::deep_b()) {
		return 9;
	}
	if (deep_scope::middle_alias() == deep_scope::outer_alias()) {
		return 10;
	}
	return 0;
}
