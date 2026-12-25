// A multi-segment template-id owner chain such as
// Outer<int>::Inner<char>::Alias must fail closed when the nested owner cannot
// publish the terminal member, rather than mis-anchoring to Outer<int>::Alias.

namespace nested_scope {
template <class T>
struct Box {
	T first;
	T second;
};
template <class T>
struct Triple {
	T first;
	T second;
	T third;
};
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<long long>) + 1;
template <class T>
struct Outer {
	template <class U>
	using Alias = Box<U>;
	template <class U>
	struct Inner {
		T outer_first;
		T outer_second;
		U value;
		template <class V>
		using Alias = Triple<V>;
	};
};
const long long *bad_address() { return &alias_holder<Outer<int>::Inner<char>::Alias>; }
}

int main() {
	return 0;
}
