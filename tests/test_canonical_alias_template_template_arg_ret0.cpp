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
struct ClassMemberOwner {
	template <class T>
	struct Inner {
		T value;
		long long extra;
	};
};
template <template <class> class TT>
constexpr long long class_holder = 31;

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
	template <template <class> class TT, class U>
	static constexpr long long binder_member = sizeof(TT<U>) + sizeof(U) + 13;
};

const long long *wide_alias_address() { return &wide_holder<WrapAlias>; }
const long long *wide_target_address() { return &wide_holder<ForwardWrap>; }
const long long *wide_inner_alias_address() { return &wide_holder<inner::WrapAlias>; }
const long long *wide_fixed_alias_address() { return &wide_holder<FixedAlias>; }
const long long *wide_member_alias_address() { return &wide_holder<AliasOwner::MemberAlias>; }
const long long *class_holder_address() { return &class_holder<ClassMemberOwner::Inner>; }
const long long *member_alias_address() { return &MemberOwner::member<WrapAlias>; }
const long long *member_inner_alias_address() { return &MemberOwner::member<inner::WrapAlias>; }
const Payload *payload_alias_address() { return &payload_holder<WrapAlias>; }
const Payload *payload_target_address() { return &payload_holder<ForwardWrap>; }
const Payload *payload_inner_alias_address() { return &payload_holder<inner::WrapAlias>; }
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
	template <template <class> class TT, class U>
	static constexpr long long binder_member = sizeof(TT<U>) + sizeof(U) + 14;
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
struct ReverseClassMemberOwner {
	template <class T>
	struct Inner {
		T value;
		long long extra;
	};
};
template <template <class> class TT>
constexpr long long class_holder = 32;

const long long *wide_holder_target_address() { return &wide_holder<ReverseWrap>; }
const long long *wide_holder_inner_alias_address() { return &wide_holder<inner::WrapAlias>; }
const long long *wide_holder_alias_address() { return &wide_holder<WrapAlias>; }
const long long *wide_holder_fixed_alias_address() { return &wide_holder<FixedAlias>; }
const long long *wide_holder_member_alias_address() { return &wide_holder<AliasOwner::MemberAlias>; }
const long long *class_holder_address() { return &class_holder<ReverseClassMemberOwner::Inner>; }
const long long *member_inner_alias_address() { return &ReverseMemberOwner::member<inner::WrapAlias>; }
const long long *member_alias_address() { return &ReverseMemberOwner::member<WrapAlias>; }
const Payload *payload_inner_alias_address() { return &payload_holder<inner::WrapAlias>; }
const Payload *payload_alias_address() { return &payload_holder<WrapAlias>; }
const Payload *payload_target_address() { return &payload_holder<ReverseWrap>; }
}

volatile long long runtime_value;

int main() {
	runtime_value = forward_scope::wide_holder<forward_scope::WrapAlias>;
	if (runtime_value != 9) {
		return 1;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::ForwardWrap>;
	if (runtime_value != 9) {
		return 2;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::inner::WrapAlias>;
	if (runtime_value != 17) {
		return 3;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::FixedAlias>;
	if (runtime_value != 9) {
		return 4;
	}
	runtime_value = forward_scope::wide_holder<forward_scope::AliasOwner::MemberAlias>;
	if (runtime_value != 9) {
		return 5;
	}
	runtime_value = forward_scope::class_holder<forward_scope::ClassMemberOwner::Inner>;
	if (runtime_value != 31) {
		return 6;
	}
	runtime_value = forward_scope::narrow_holder<forward_scope::WrapAlias>;
	if (runtime_value != 4) {
		return 7;
	}
	runtime_value = forward_scope::narrow_holder<forward_scope::inner::WrapAlias>;
	if (runtime_value != 19) {
		return 8;
	}
	runtime_value = forward_scope::binder<forward_scope::WrapAlias, forward_scope::Payload>;
	if (runtime_value != 41) {
		return 9;
	}
	runtime_value = forward_scope::binder<forward_scope::inner::WrapAlias, forward_scope::Payload>;
	if (runtime_value != 49) {
		return 10;
	}
	runtime_value = forward_scope::MemberOwner::member<forward_scope::WrapAlias>;
	if (runtime_value != 19) {
		return 11;
	}
	runtime_value = forward_scope::MemberOwner::member<forward_scope::inner::WrapAlias>;
	if (runtime_value != 27) {
		return 12;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::WrapAlias>;
	if (runtime_value != 10) {
		return 13;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::ReverseWrap>;
	if (runtime_value != 10) {
		return 14;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::inner::WrapAlias>;
	if (runtime_value != 18) {
		return 15;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::FixedAlias>;
	if (runtime_value != 10) {
		return 16;
	}
	runtime_value = reverse_scope::wide_holder<reverse_scope::AliasOwner::MemberAlias>;
	if (runtime_value != 10) {
		return 17;
	}
	runtime_value = reverse_scope::class_holder<reverse_scope::ReverseClassMemberOwner::Inner>;
	if (runtime_value != 32) {
		return 18;
	}
	runtime_value = reverse_scope::narrow_holder<reverse_scope::WrapAlias>;
	if (runtime_value != 5) {
		return 19;
	}
	runtime_value = reverse_scope::narrow_holder<reverse_scope::inner::WrapAlias>;
	if (runtime_value != 20) {
		return 20;
	}
	runtime_value = reverse_scope::binder<reverse_scope::WrapAlias, reverse_scope::Payload>;
	if (runtime_value != 42) {
		return 21;
	}
	runtime_value = reverse_scope::binder<reverse_scope::inner::WrapAlias, reverse_scope::Payload>;
	if (runtime_value != 50) {
		return 22;
	}
	runtime_value = reverse_scope::ReverseMemberOwner::member<reverse_scope::WrapAlias>;
	if (runtime_value != 20) {
		return 23;
	}
	runtime_value = reverse_scope::ReverseMemberOwner::member<reverse_scope::inner::WrapAlias>;
	if (runtime_value != 28) {
		return 24;
	}
	if (forward_scope::wide_alias_address() == forward_scope::wide_target_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_inner_alias_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_fixed_alias_address() ||
		forward_scope::wide_alias_address() == forward_scope::wide_member_alias_address() ||
		forward_scope::wide_alias_address() == forward_scope::class_holder_address() ||
		forward_scope::member_alias_address() == forward_scope::member_inner_alias_address() ||
		forward_scope::payload_alias_address() == forward_scope::payload_target_address() ||
		forward_scope::payload_alias_address() == forward_scope::payload_inner_alias_address()) {
		return 25;
	}
	if (reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_target_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_inner_alias_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_fixed_alias_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::wide_holder_member_alias_address() ||
		reverse_scope::wide_holder_alias_address() == reverse_scope::class_holder_address() ||
		reverse_scope::member_alias_address() == reverse_scope::member_inner_alias_address() ||
		reverse_scope::payload_alias_address() == reverse_scope::payload_target_address() ||
		reverse_scope::payload_alias_address() == reverse_scope::payload_inner_alias_address()) {
		return 26;
	}
	if (forward_scope::wide_alias_address() == reverse_scope::wide_holder_alias_address() ||
		forward_scope::class_holder_address() == reverse_scope::class_holder_address()) {
		return 27;
	}
	runtime_value = forward_scope::MemberOwner::binder_member<forward_scope::WrapAlias, forward_scope::Payload>;
	if (runtime_value != 45) {
		return 28;
	}
	runtime_value = reverse_scope::ReverseMemberOwner::binder_member<reverse_scope::WrapAlias, reverse_scope::Payload>;
	if (runtime_value != 46) {
		return 29;
	}
	return 0;
}
