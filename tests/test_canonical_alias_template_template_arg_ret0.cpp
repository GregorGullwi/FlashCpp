// Alias template-template arguments publish alias declaration identity for
// variable-template data symbols. Same-named alias templates in different
// scopes and reversed declaration groups expand their distinct class-template
// targets, and alias specializations stay distinct from their targets.

namespace forward_scope {
struct Payload {
	long long wide;
	short narrow;
};
template <class T>
struct ForwardWrap {
	T value;
};
template <class T>
using WrapAlias = ForwardWrap<T>;
namespace inner {
template <class T>
struct InnerWrap {
	T value;
	long long extra;
};
template <class T>
using WrapAlias = InnerWrap<T>;
}
template <class T>
using FixedAlias = ForwardWrap<long long>;
struct AliasOwner {
	template <class T>
	using MemberAlias = ForwardWrap<T>;
};

template <template <class> class TT>
constexpr long long wide_holder = sizeof(TT<long long>) + 1;
template <template <class> class TT>
constexpr int narrow_holder = static_cast<int>(sizeof(TT<char>)) + 3;
template <template <class> class TT, class U>
constexpr long long binder = sizeof(TT<U>) + sizeof(U) + 9;
template <template <class> class TT>
Payload payload_holder = {19, 20};
struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<long long>) + 11;
};

const long long *wide_alias_address() { return &wide_holder<WrapAlias>; }
const long long *wide_target_address() { return &wide_holder<ForwardWrap>; }
const long long *wide_inner_alias_address() { return &wide_holder<inner::WrapAlias>; }
const long long *wide_fixed_alias_address() { return &wide_holder<FixedAlias>; }
const long long *wide_member_alias_address() { return &wide_holder<AliasOwner::MemberAlias>; }
const long long *member_alias_address() { return &MemberOwner::member<WrapAlias>; }
const long long *member_inner_alias_address() { return &MemberOwner::member<inner::WrapAlias>; }
const Payload *payload_alias_address() { return &payload_holder<WrapAlias>; }
const Payload *payload_target_address() { return &payload_holder<ForwardWrap>; }
const Payload *payload_inner_alias_address() { return &payload_holder<inner::WrapAlias>; }
constexpr int narrow_first() { return narrow_holder<WrapAlias>; }
constexpr int narrow_second() { return narrow_holder<inner::WrapAlias>; }
constexpr long long binder_first() { return binder<WrapAlias, Payload>; }
constexpr long long binder_second() { return binder<inner::WrapAlias, Payload>; }
}

namespace reverse_scope {
// Declaration groups are ordered in reverse where C++ dependencies allow, so
// both parse-order directions must yield one canonical alias specialization.
struct Payload {
	long long wide;
	short narrow;
};
template <template <class> class TT>
constexpr long long wide_holder = sizeof(TT<long long>) + 2;
template <template <class> class TT>
constexpr int narrow_holder = static_cast<int>(sizeof(TT<char>)) + 4;
template <template <class> class TT, class U>
constexpr long long binder = sizeof(TT<U>) + sizeof(U) + 10;
template <template <class> class TT>
Payload payload_holder = {21, 22};
struct ReverseMemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<long long>) + 12;
};

namespace inner {
template <class T>
struct InnerWrap {
	T value;
	long long extra;
};
template <class T>
using WrapAlias = InnerWrap<T>;
}
template <class T>
struct ReverseWrap {
	T value;
};
template <class T>
using WrapAlias = ReverseWrap<T>;
template <class T>
using FixedAlias = ReverseWrap<long long>;
struct AliasOwner {
	template <class T>
	using MemberAlias = ReverseWrap<T>;
};

const long long *wide_holder_target_address() { return &wide_holder<ReverseWrap>; }
const long long *wide_holder_inner_alias_address() { return &wide_holder<inner::WrapAlias>; }
const long long *wide_holder_alias_address() { return &wide_holder<WrapAlias>; }
const long long *wide_holder_fixed_alias_address() { return &wide_holder<FixedAlias>; }
const long long *wide_holder_member_alias_address() { return &wide_holder<AliasOwner::MemberAlias>; }
const long long *member_inner_alias_address() { return &ReverseMemberOwner::member<inner::WrapAlias>; }
const long long *member_alias_address() { return &ReverseMemberOwner::member<WrapAlias>; }
const Payload *payload_inner_alias_address() { return &payload_holder<inner::WrapAlias>; }
const Payload *payload_alias_address() { return &payload_holder<WrapAlias>; }
const Payload *payload_target_address() { return &payload_holder<ReverseWrap>; }
constexpr int narrow_second() { return narrow_holder<inner::WrapAlias>; }
constexpr int narrow_first() { return narrow_holder<WrapAlias>; }
constexpr long long binder_second() { return binder<inner::WrapAlias, Payload>; }
constexpr long long binder_first() { return binder<WrapAlias, Payload>; }
}

int main() {
	if (forward_scope::wide_holder<forward_scope::WrapAlias> != 9 ||
		forward_scope::wide_holder<forward_scope::ForwardWrap> != 9 ||
		forward_scope::wide_holder<forward_scope::inner::WrapAlias> != 17 ||
		forward_scope::wide_holder<forward_scope::FixedAlias> != 9 ||
		forward_scope::wide_holder<forward_scope::AliasOwner::MemberAlias> != 9) {
		return 1;
	}
	if (forward_scope::narrow_first() != 4 || forward_scope::narrow_second() != 19) {
		return 2;
	}
	if (forward_scope::binder_first() != 41 || forward_scope::binder_second() != 49) {
		return 3;
	}
	if (forward_scope::MemberOwner::member<forward_scope::WrapAlias> != 19 ||
		forward_scope::MemberOwner::member<forward_scope::inner::WrapAlias> != 27) {
		return 4;
	}
	if (forward_scope::wide_alias_address() == forward_scope::wide_target_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_inner_alias_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_fixed_alias_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_member_alias_address() ||
		forward_scope::member_alias_address() == forward_scope::member_inner_alias_address() ||
		forward_scope::payload_alias_address() == forward_scope::payload_target_address() ||
		forward_scope::payload_alias_address() == forward_scope::payload_inner_alias_address()) {
		return 5;
	}
	if (reverse_scope::wide_holder<reverse_scope::WrapAlias> != 10 ||
		reverse_scope::wide_holder<reverse_scope::ReverseWrap> != 10 ||
		reverse_scope::wide_holder<reverse_scope::inner::WrapAlias> != 18 ||
		reverse_scope::wide_holder<reverse_scope::FixedAlias> != 10 ||
		reverse_scope::wide_holder<reverse_scope::AliasOwner::MemberAlias> != 10) {
		return 6;
	}
	if (reverse_scope::narrow_first() != 5 || reverse_scope::narrow_second() != 20) {
		return 7;
	}
	if (reverse_scope::binder_first() != 42 || reverse_scope::binder_second() != 50) {
		return 8;
	}
	if (reverse_scope::ReverseMemberOwner::member<reverse_scope::WrapAlias> != 20 ||
		reverse_scope::ReverseMemberOwner::member<reverse_scope::inner::WrapAlias> != 28) {
		return 9;
	}
	if (reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_target_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_inner_alias_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_fixed_alias_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_member_alias_address() ||
		reverse_scope::member_alias_address() == reverse_scope::member_inner_alias_address() ||
		reverse_scope::payload_alias_address() == reverse_scope::payload_target_address() ||
		reverse_scope::payload_alias_address() == reverse_scope::payload_inner_alias_address()) {
		return 10;
	}
	if (forward_scope::wide_alias_address() == reverse_scope::wide_holder_alias_address() ||
		forward_scope::narrow_first() == reverse_scope::narrow_first()) {
		return 11;
	}
	return 0;
}
