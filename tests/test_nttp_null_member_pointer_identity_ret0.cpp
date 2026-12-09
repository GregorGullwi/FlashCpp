struct S {
	int x;
	int y;
	int f() {
		return x + y;
	}
};

constexpr int S::* g_null_member_obj = nullptr;

typedef int S::* member_obj_ptr;

template <member_obj_ptr Member>
struct member_obj_tag {
	static constexpr int value = 1;
};

template <>
struct member_obj_tag<nullptr> {
	static constexpr int value = 11;
};

template <>
struct member_obj_tag<&S::x> {
	static constexpr int value = 12;
};

template <member_obj_ptr Member>
int use_member_obj_tag() {
	return member_obj_tag<Member>::value;
}

namespace test_msvc_function_template_ids {
struct NullPlain {
	int first;
};

struct NullSecond {
	long long second;
};

struct NullSingle : NullPlain {
	long long other;
};

struct NullMultiple : NullPlain, NullSecond {
	short value;
};

struct NullPolymorphic {
	virtual int inspect() const = 0;
	int value;
};

struct NullVirtual : virtual NullPlain {
	int value;
};

struct NullIndirectVirtual : NullVirtual {
	short other;
};

template<class T>
struct NullRecord {
	T value;
};

using NullTemplateOwner = NullRecord<long long>;
using NullPlainPointer = int NullPlain::*;
constexpr NullPlainPointer named_null = nullptr;

template<NullPlainPointer Member>
int null_member_plain(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullSingle::* Member>
int null_member_single(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullMultiple::* Member>
int null_member_multiple(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullPolymorphic::* Member>
int null_member_polymorphic(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullVirtual::* Member>
int null_member_virtual(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullIndirectVirtual::* Member>
int null_member_indirect_virtual(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<long long NullTemplateOwner::* Member>
int null_member_template_owner(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int (NullPlain::* Member)(short)>
int null_member_function(short input) {
	return Member == nullptr ? input + 7 : -1;
}

struct NullReceiver {
	template<int NullPlain::* Member>
	short null_member_value(short input) const & {
		return Member == nullptr ? input : static_cast<short>(-1);
	}
};
}

int main() {
	if (member_obj_tag<nullptr>::value != 11) {
		return 1;
	}
	if (member_obj_tag<g_null_member_obj>::value != 11) {
		return 2;
	}
	if (member_obj_tag<&S::x>::value != 12) {
		return 3;
	}
	if (use_member_obj_tag<nullptr>() != 11) {
		return 4;
	}
	if (use_member_obj_tag<g_null_member_obj>() != 11) {
		return 5;
	}
	using namespace test_msvc_function_template_ids;
	if (null_member_plain<nullptr>(static_cast<short>(35)) != 42 || null_member_plain<named_null>(static_cast<short>(35)) != 42) {
		return 6;
	}
	if (null_member_multiple<nullptr>(static_cast<short>(35)) != 42 || null_member_polymorphic<nullptr>(static_cast<short>(35)) != 42) {
		return 7;
	}
	if (null_member_virtual<nullptr>(static_cast<short>(35)) != 42 || null_member_indirect_virtual<nullptr>(static_cast<short>(35)) != 42) {
		return 8;
	}
	if (null_member_template_owner<nullptr>(static_cast<short>(35)) != 42 || null_member_function<nullptr>(static_cast<short>(35)) != 42) {
		return 9;
	}
	NullReceiver receiver;
	if (receiver.null_member_value<nullptr>(static_cast<short>(42)) != 42) {
		return 10;
	}
	if (null_member_single<nullptr>(static_cast<short>(35)) != 42) {
		return 11;
	}
	return 0;
}
