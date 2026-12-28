// A multi-segment template-id owner chain whose terminal member does not exist
// must fail closed instead of binding to `Outer<int>::Alias` or any other
// same-spelled member of an enclosing specialization.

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
const long long *bad_address() { return &alias_holder<Outer<int>::Inner<char>::Missing>; }
}

int main() {
	return 0;
}
