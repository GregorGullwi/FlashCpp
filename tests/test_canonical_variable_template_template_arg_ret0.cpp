// Variable-template template-template arguments publish their canonical
// TemplateDeclId links and resolve from declared owner/type identity. The two
// scopes declare same-spelled wrapper templates in opposite orders and use
// them in opposite orders; reads must keep each specialization distinct and
// agree with the sizes of the selected wrapper template.

namespace forward_scope {
template <class T>
struct Wrap {
	T value;
};
namespace reverse_wrap {
template <class T>
struct Wrap {
	T value;
	long long extra;
};
}

template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;
template <template <class> class TT>
constexpr int narrow_holder = sizeof(TT<char>) + 5;
template <template <class> class TT>
constexpr short short_holder = static_cast<short>(sizeof(TT<short>) + 6);
template <template <class> class TT, class U>
constexpr long long binder = sizeof(TT<long long>) + sizeof(U) + 2;

struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<long long>) + 3;
};

template <class T>
struct TemplateOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<short>) + sizeof(T);
};

const long long *holder_first_address() { return &holder<Wrap>; }
const long long *holder_second_address() { return &holder<reverse_wrap::Wrap>; }
constexpr long long holder_first() { return holder<Wrap>; }
constexpr long long holder_second() { return holder<reverse_wrap::Wrap>; }
constexpr long long narrow_first() { return narrow_holder<Wrap>; }
constexpr long long narrow_second() { return narrow_holder<reverse_wrap::Wrap>; }
constexpr long long short_first() { return short_holder<Wrap>; }
constexpr long long short_second() { return short_holder<reverse_wrap::Wrap>; }
constexpr long long binder_first() { return binder<Wrap, long long>; }
constexpr long long binder_second() { return binder<reverse_wrap::Wrap, char>; }
constexpr long long member_first() { return MemberOwner::member<Wrap>; }
constexpr long long member_second() { return MemberOwner::member<reverse_wrap::Wrap>; }
constexpr long long template_member_first() { return TemplateOwner<short>::member<Wrap>; }
constexpr long long template_member_second() { return TemplateOwner<long long>::member<reverse_wrap::Wrap>; }
}

namespace reverse_scope {
namespace reverse_wrap {
template <class T>
struct Wrap {
	T value;
	long long extra;
};
}
template <class T>
struct Wrap {
	T value;
};

template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;
template <template <class> class TT>
constexpr int narrow_holder = sizeof(TT<char>) + 5;
template <template <class> class TT>
constexpr short short_holder = static_cast<short>(sizeof(TT<short>) + 6);
template <template <class> class TT, class U>
constexpr long long binder = sizeof(TT<long long>) + sizeof(U) + 2;

struct MemberOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<long long>) + 3;
};

template <class T>
struct TemplateOwner {
	template <template <class> class TT>
	static constexpr long long member = sizeof(TT<short>) + sizeof(T);
};

const long long *holder_second_address() { return &holder<reverse_wrap::Wrap>; }
const long long *holder_first_address() { return &holder<Wrap>; }
constexpr long long holder_second() { return holder<reverse_wrap::Wrap>; }
constexpr long long holder_first() { return holder<Wrap>; }
constexpr long long narrow_second() { return narrow_holder<reverse_wrap::Wrap>; }
constexpr long long narrow_first() { return narrow_holder<Wrap>; }
constexpr long long short_second() { return short_holder<reverse_wrap::Wrap>; }
constexpr long long short_first() { return short_holder<Wrap>; }
constexpr long long binder_second() { return binder<reverse_wrap::Wrap, char>; }
constexpr long long binder_first() { return binder<Wrap, long long>; }
constexpr long long member_second() { return MemberOwner::member<reverse_wrap::Wrap>; }
constexpr long long member_first() { return MemberOwner::member<Wrap>; }
constexpr long long template_member_second() { return TemplateOwner<long long>::member<reverse_wrap::Wrap>; }
constexpr long long template_member_first() { return TemplateOwner<short>::member<Wrap>; }
}

template <class T>
struct SameWrap {
	T value;
};
namespace alt_wrap {
template <class T>
struct SameWrap {
	T value;
	long long extra;
};
}

template <template <class> class TT>
constexpr long long global_size = sizeof(TT<int>);
constexpr const long long *global_same_address() { return &global_size<SameWrap>; }
constexpr const long long *global_alt_address() { return &global_size<alt_wrap::SameWrap>; }

namespace ambiguous_scope {
template <template <class> class TT>
constexpr long long size_of = sizeof(TT<long long>);
constexpr long long global_wrapper_size() { return size_of<SameWrap>; }
constexpr long long alt_wrapper_size() { return size_of<alt_wrap::SameWrap>; }
}

int main() {
	if (forward_scope::holder_first() != 9 || forward_scope::holder_second() != 17) {
		return 1;
	}
	if (reverse_scope::holder_first() != 9 || reverse_scope::holder_second() != 17) {
		return 2;
	}
	if (forward_scope::narrow_first() != 6 || forward_scope::narrow_second() != 21 ||
		forward_scope::short_first() != 8 || forward_scope::short_second() != 22) {
		return 3;
	}
	if (reverse_scope::narrow_first() != 6 || reverse_scope::narrow_second() != 21 ||
		reverse_scope::short_first() != 8 || reverse_scope::short_second() != 22) {
		return 4;
	}
	if (forward_scope::binder_first() != 18 || forward_scope::binder_second() != 19) {
		return 5;
	}
	if (reverse_scope::binder_first() != 18 || reverse_scope::binder_second() != 19) {
		return 6;
	}
	if (forward_scope::member_first() != 11 || forward_scope::member_second() != 19) {
		return 7;
	}
	if (reverse_scope::member_first() != 11 || reverse_scope::member_second() != 19) {
		return 8;
	}
	if (forward_scope::template_member_first() != 4 || forward_scope::template_member_second() != 24) {
		return 9;
	}
	if (reverse_scope::template_member_first() != 4 || reverse_scope::template_member_second() != 24) {
		return 10;
	}
	if (forward_scope::holder_first_address() == forward_scope::holder_second_address()) {
		return 11;
	}
	if (reverse_scope::holder_first_address() == reverse_scope::holder_second_address()) {
		return 12;
	}
	if (global_size<SameWrap> != 4 || global_size<alt_wrap::SameWrap> != 16) {
		return 13;
	}
	if (global_same_address() == global_alt_address()) {
		return 14;
	}
	if (ambiguous_scope::global_wrapper_size() != 8 || ambiguous_scope::alt_wrapper_size() != 16) {
		return 15;
	}
	return 0;
}
