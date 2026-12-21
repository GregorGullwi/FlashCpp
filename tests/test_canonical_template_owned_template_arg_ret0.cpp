// Template-owned template-template arguments carry their concrete enclosing
// specialization identity through the canonical link. Member aliases and
// member class templates of class-template specializations therefore name
// distinct variable-template data symbols, including same-named templates in
// different scopes and reversed declaration orders.

namespace forward_scope {
struct Payload {
	long long wide;
	short narrow;
};
template <class T>
struct Wrap {
	T value;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Wrap<U>;
	template <class U>
	struct Inner {
		U value;
	};
};
template <class T>
struct Outer2 {
	template <class U>
	using Alias = Wrap<U>;
	template <class U, class V>
	struct Pair {
		U first;
		V second;
	};
};
template <template <class> class TT>
constexpr long long wide_holder = sizeof(TT<long long>) + 1;
template <template <class> class TT, class U>
constexpr int binder = static_cast<int>(sizeof(TT<U>)) + 3;
template <template <class, class> class TT, class A, class B>
constexpr long long pair_holder = sizeof(TT<A, B>) + 4;
template <template <class> class TT>
Payload payload_holder = {21, 22};
struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<short>) + 5;
};
}

namespace reverse_scope {
// The dependent holders are declared before the templates they instantiate,
// so use and declaration order is reversed from forward_scope.
template <template <class> class TT>
constexpr long long wide_holder = sizeof(TT<long long>) + 2;
template <template <class> class TT, class U>
constexpr long long binder = sizeof(TT<U>) + sizeof(U) + 6;
template <template <class> class TT>
Payload payload_holder = {31, 32};
struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<long long>) + 7;
};
struct Payload {
	long long wide;
	short narrow;
};
template <class T>
struct Wrap {
	T value;
	long long extra;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Wrap<U>;
	template <class U>
	struct Inner {
		U value;
	};
};
}

const long long *forward_wide_alias_address() { return &forward_scope::wide_holder<forward_scope::Outer<int>::Alias>; }
const long long *forward_wide_alias_wide_owner_address() { return &forward_scope::wide_holder<forward_scope::Outer<long long>::Alias>; }
const long long *forward_wide_inner_address() { return &forward_scope::wide_holder<forward_scope::Outer<long long>::Inner>; }
const int *forward_binder_address() { return &forward_scope::binder<forward_scope::Outer<int>::Alias, long long>; }
const forward_scope::Payload *forward_payload_address() { return &forward_scope::payload_holder<forward_scope::Outer<int>::Alias>; }
const long long *forward_member_address() { return &forward_scope::MemberOwner::member<forward_scope::Outer<int>::Alias>; }
const long long *forward_pair_address() { return &forward_scope::pair_holder<forward_scope::Outer2<int>::Pair, short, long long>; }
const long long *reverse_wide_alias_address() { return &reverse_scope::wide_holder<reverse_scope::Outer<int>::Alias>; }
const long long *reverse_binder_address() { return &reverse_scope::binder<reverse_scope::Outer<int>::Alias, char>; }
const reverse_scope::Payload *reverse_payload_address() { return &reverse_scope::payload_holder<reverse_scope::Outer<int>::Alias>; }
const long long *reverse_member_address() { return &reverse_scope::MemberOwner::member<reverse_scope::Outer<int>::Alias>; }

volatile long long runtime_value;

int main() {
	runtime_value = forward_scope::wide_holder<forward_scope::Outer<int>::Alias>;
	if (runtime_value != 9) {
		return 1;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::Outer<long long>::Inner>;
	if (runtime_value != 9) {
		return 2;
	}
	if (forward_binder_address() == forward_wide_alias_address()) {
		return 3;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::Outer<int>::Alias>;
	if (runtime_value != 18) {
		return 4;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::Outer<short>::Inner>;
	if (runtime_value != 10) {
		return 5;
	}
	if (reverse_binder_address() == reverse_wide_alias_address()) {
		return 6;
	}
	runtime_value = forward_scope::MemberOwner::member<forward_scope::Outer<int>::Alias>;
	if (runtime_value != 7) {
		return 7;
	}
	runtime_value = reverse_scope::MemberOwner::member<reverse_scope::Outer<int>::Alias>;
	if (runtime_value != 23) {
		return 8;
	}
	if (forward_wide_alias_address() == reverse_wide_alias_address()) {
		return 9;
	}
	if (forward_wide_alias_address() == forward_wide_inner_address()) {
		return 10;
	}
	if (forward_payload_address() == reverse_payload_address()) {
		return 11;
	}
	if (forward_member_address() == reverse_member_address()) {
		return 12;
	}
	if (forward_pair_address() == forward_wide_alias_address()) {
		return 13;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::Outer<long long>::Alias>;
	if (runtime_value != 9) {
		return 14;
	}
	if (forward_wide_alias_address() == forward_wide_alias_wide_owner_address()) {
		return 15;
	}
	return 0;
}
