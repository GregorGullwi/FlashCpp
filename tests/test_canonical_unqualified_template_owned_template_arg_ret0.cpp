// Unqualified template-owned template-template arguments spelled inside the
// declaring namespace encode the concrete enclosing specialization. Member
// aliases and member class templates of same-named owners in different scopes,
// mixed outer widths, structs and reversed declaration orders must select
// distinct variable-template data symbols instead of a comparison-chain or
// compatibility spelling.

namespace forward_scope {
struct Payload {
	long long wide;
	short narrow;
};
template <class T>
struct Box {
	T first;
	T second;
};
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<long long>) + 1;
template <template <class> class TT, class U>
constexpr long long inner_holder = sizeof(TT<U>) + 3;
template <template <class> class TT>
Payload payload_holder = {17, 18};
template <template <class> class TT, bool B>
constexpr int cmp_holder = B ? static_cast<int>(sizeof(TT<short>)) : -1;
struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<short>) + 5;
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
	};
};

const long long *alias_int_address() { return &alias_holder<Outer<int>::Alias>; }
const long long *alias_short_address() { return &alias_holder<Outer<short>::Alias>; }
const long long *inner_int_address() { return &inner_holder<Outer<int>::Inner, short>; }
const long long *inner_long_address() { return &inner_holder<Outer<long long>::Inner, short>; }
const Payload *payload_int_address() { return &payload_holder<Outer<int>::Alias>; }
const Payload *payload_short_address() { return &payload_holder<Outer<short>::Alias>; }
const long long *member_int_address() { return &MemberOwner::member<Outer<int>::Alias>; }
const long long *member_inner_long_address() { return &MemberOwner::member<Outer<long long>::Inner>; }
const int *cmp_address() { return &cmp_holder<Outer<int>::Alias, sizeof(short) < sizeof(long long)>; }
}

namespace reverse_scope {
// Holders and accessors precede the owners they name, reversing the
// declaration/use direction from forward_scope.
struct Payload {
	long long wide;
	short narrow;
};
template <template <class> class TT>
constexpr long long alias_holder = sizeof(TT<int>) + 2;
template <template <class> class TT, class U>
constexpr long long inner_holder = sizeof(TT<U>) + 7;
template <template <class> class TT>
Payload payload_holder = {27, 28};
template <template <class> class TT, bool B>
constexpr int cmp_holder = B ? static_cast<int>(sizeof(TT<char>)) : -1;
struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<int>) + 11;
};
template <class T>
struct Box {
	T first;
	T second;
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
	};
};

const long long *alias_long_address() { return &alias_holder<Outer<long long>::Alias>; }
const long long *alias_short_address() { return &alias_holder<Outer<short>::Alias>; }
const long long *inner_short_address() { return &inner_holder<Outer<short>::Inner, long long>; }
const long long *inner_long_address() { return &inner_holder<Outer<long long>::Inner, long long>; }
const Payload *payload_long_address() { return &payload_holder<Outer<long long>::Alias>; }
const Payload *payload_short_address() { return &payload_holder<Outer<short>::Alias>; }
const long long *member_short_address() { return &MemberOwner::member<Outer<short>::Alias>; }
const long long *member_inner_long_address() { return &MemberOwner::member<Outer<long long>::Inner>; }
const int *cmp_address() { return &cmp_holder<Outer<short>::Alias, sizeof(char) < sizeof(short)>; }
}

volatile long long runtime_value;
volatile int runtime_int;

int main() {
	runtime_value = forward_scope::alias_holder<forward_scope::Outer<int>::Alias>;
	if (runtime_value != 17) {
		return 1;
	}
	runtime_value = forward_scope::alias_holder<forward_scope::Outer<short>::Alias>;
	if (runtime_value != 17) {
		return 2;
	}
	runtime_value = forward_scope::inner_holder<forward_scope::Outer<int>::Inner, short>;
	if (runtime_value != 15) {
		return 3;
	}
	runtime_value = forward_scope::inner_holder<forward_scope::Outer<long long>::Inner, short>;
	if (runtime_value != 27) {
		return 4;
	}
	runtime_value = forward_scope::MemberOwner::member<forward_scope::Outer<int>::Alias>;
	if (runtime_value != 9) {
		return 5;
	}
	runtime_value = forward_scope::MemberOwner::member<forward_scope::Outer<long long>::Inner>;
	if (runtime_value != 29) {
		return 6;
	}
	runtime_int = forward_scope::cmp_holder<forward_scope::Outer<int>::Alias, sizeof(short) < sizeof(long long)>;
	if (runtime_int != 4) {
		return 7;
	}
	runtime_value = reverse_scope::alias_holder<reverse_scope::Outer<long long>::Alias>;
	if (runtime_value != 10) {
		return 8;
	}
	runtime_value = reverse_scope::inner_holder<reverse_scope::Outer<short>::Inner, long long>;
	if (runtime_value != 23) {
		return 9;
	}
	runtime_value = reverse_scope::inner_holder<reverse_scope::Outer<long long>::Inner, long long>;
	if (runtime_value != 31) {
		return 10;
	}
	runtime_value = reverse_scope::MemberOwner::member<reverse_scope::Outer<short>::Alias>;
	if (runtime_value != 19) {
		return 11;
	}
	runtime_value = reverse_scope::MemberOwner::member<reverse_scope::Outer<long long>::Inner>;
	if (runtime_value != 35) {
		return 12;
	}
	runtime_int = reverse_scope::cmp_holder<reverse_scope::Outer<short>::Alias, sizeof(char) < sizeof(short)>;
	if (runtime_int != 2) {
		return 13;
	}
	if (forward_scope::alias_int_address() == forward_scope::alias_short_address()) {
		return 14;
	}
	if (forward_scope::inner_int_address() == forward_scope::inner_long_address()) {
		return 15;
	}
	if (forward_scope::payload_int_address() == forward_scope::payload_short_address()) {
		return 16;
	}
	if (forward_scope::member_int_address() == forward_scope::member_inner_long_address()) {
		return 17;
	}
	if (reverse_scope::alias_long_address() == reverse_scope::alias_short_address()) {
		return 18;
	}
	if (reverse_scope::inner_short_address() == reverse_scope::inner_long_address()) {
		return 19;
	}
	if (reverse_scope::payload_long_address() == reverse_scope::payload_short_address()) {
		return 20;
	}
	if (reverse_scope::member_short_address() == reverse_scope::member_inner_long_address()) {
		return 21;
	}
	if (forward_scope::alias_int_address() == reverse_scope::alias_long_address()) {
		return 22;
	}
	if (forward_scope::inner_long_address() == reverse_scope::inner_short_address()) {
		return 23;
	}
	if (forward_scope::payload_int_address() == reverse_scope::payload_long_address()) {
		return 24;
	}
	if (forward_scope::member_int_address() == reverse_scope::member_short_address()) {
		return 25;
	}
	if (forward_scope::cmp_address() == reverse_scope::cmp_address()) {
		return 26;
	}
	return 0;
}
