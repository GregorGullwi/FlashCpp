// Multi-segment template-id owner chains in template-template arguments encode
// canonically from the nested owner specialization identity. `Outer<int>` also
// publishes `Alias`, so `Outer<int>::Inner<char>::Alias` must bind to the
// terminal member of `Outer<int>::Inner<char>`, not `Outer<int>::Alias`.

volatile long long runtime_value;

namespace forward_scope {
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
struct Payload {
	int x;
	double y;
};
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<long long>) + 1;
template <template <class> class TT>
constexpr long long alias_holder_b = sizeof(TT<short>) + 3;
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
const long long *nested_int_char() { return &alias_holder<Outer<int>::Inner<char>::Alias>; }
const long long *nested_short_char() { return &alias_holder<Outer<short>::Inner<char>::Alias>; }
const long long *nested_int_long() { return &alias_holder<Outer<int>::Inner<long long>::Alias>; }
const long long *nested_long_char() { return &alias_holder<Outer<long long>::Inner<char>::Alias>; }
const long long *nested_payload_char() { return &alias_holder<Outer<Payload>::Inner<char>::Alias>; }
const long long *nested_int_payload() { return &alias_holder<Outer<int>::Inner<Payload>::Alias>; }
const long long *outer_int_alias() { return &alias_holder<Outer<int>::Alias>; }
const long long *outer_short_alias() { return &alias_holder<Outer<short>::Alias>; }
const long long *qualified_nested() { return &alias_holder_b<forward_scope::Outer<int>::Inner<char>::Alias>; }
}

namespace reverse_scope {
template <class T>
struct Box {
	T first;
	T second;
	T third;
};
template <class T>
struct Triple {
	T first;
	T second;
	T third;
	T fourth;
};
struct Payload {
	short a;
	long long b;
};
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
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<char>) + 5;
template <template <class> class TT>
constexpr long long alias_holder_b = sizeof(TT<short>) + 7;
const long long *nested_short_char() { return &alias_holder<Outer<short>::Inner<char>::Alias>; }
const long long *nested_int_long() { return &alias_holder<Outer<int>::Inner<long long>::Alias>; }
const long long *nested_payload_char() { return &alias_holder<Outer<Payload>::Inner<char>::Alias>; }
const long long *outer_short_alias() { return &alias_holder<Outer<short>::Alias>; }
const long long *qualified_nested() { return &alias_holder_b<reverse_scope::Outer<short>::Inner<char>::Alias>; }
}

namespace same_name_scope {
template <class T>
struct Triple {
	T first;
	T second;
	T third;
	T fourth;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Triple<U>;
};
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<int>) + 11;
const long long *nested_int_char() { return &alias_holder<forward_scope::Outer<int>::Inner<char>::Alias>; }
const long long *nested_local() { return &alias_holder<::forward_scope::Outer<short>::Inner<char>::Alias>; }
const long long *nested_global_qualified() { return &alias_holder<::forward_scope::Outer<int>::Inner<char>::Alias>; }
}

int main() {
	runtime_value = *forward_scope::nested_int_char();
	if (runtime_value != 25) {
		return 1;
	}
	runtime_value = *forward_scope::nested_short_char();
	if (runtime_value != 25) {
		return 2;
	}
	runtime_value = *forward_scope::nested_int_long();
	if (runtime_value != 25) {
		return 3;
	}
	runtime_value = *forward_scope::outer_int_alias();
	if (runtime_value != 17) {
		return 4;
	}
	runtime_value = *forward_scope::qualified_nested();
	if (runtime_value != 9) {
		return 5;
	}
	runtime_value = *reverse_scope::nested_short_char();
	if (runtime_value != 9) {
		return 6;
	}
	runtime_value = *reverse_scope::nested_int_long();
	if (runtime_value != 9) {
		return 7;
	}
	runtime_value = *reverse_scope::outer_short_alias();
	if (runtime_value != 8) {
		return 8;
	}
	runtime_value = *reverse_scope::qualified_nested();
	if (runtime_value != 15) {
		return 9;
	}
	runtime_value = *same_name_scope::nested_int_char();
	if (runtime_value != 23) {
		return 10;
	}
	if (forward_scope::nested_int_char() == forward_scope::outer_int_alias()) {
		return 11;
	}
	if (forward_scope::nested_int_char() == forward_scope::nested_short_char()) {
		return 12;
	}
	if (forward_scope::nested_int_char() == forward_scope::nested_int_long()) {
		return 13;
	}
	if (forward_scope::nested_int_char() == forward_scope::nested_long_char()) {
		return 14;
	}
	if (forward_scope::nested_int_char() == forward_scope::nested_payload_char()) {
		return 15;
	}
	if (forward_scope::nested_int_char() == forward_scope::nested_int_payload()) {
		return 16;
	}
	if (forward_scope::nested_int_char() == forward_scope::qualified_nested()) {
		return 17;
	}
	if (forward_scope::outer_int_alias() == forward_scope::outer_short_alias()) {
		return 18;
	}
	if (forward_scope::nested_int_char() == reverse_scope::nested_short_char()) {
		return 19;
	}
	if (forward_scope::nested_int_long() == reverse_scope::nested_int_long()) {
		return 20;
	}
	if (same_name_scope::nested_int_char() == same_name_scope::nested_local()) {
		return 21;
	}
	if (same_name_scope::nested_int_char() != same_name_scope::nested_global_qualified()) {
		return 22;
	}
	if (same_name_scope::nested_int_char() == forward_scope::nested_int_char()) {
		return 23;
	}
	return 0;
}
