template <decltype(nullptr) P>
struct null_tag {
	static constexpr int value = 1;
};

template <>
struct null_tag<nullptr> {
	static constexpr int value = 42;
};

namespace test_msvc_function_template_ids {
template<auto Value>
int auto_null_argument(short input) {
	return Value == nullptr ? input + 7 : -1;
}

template<decltype(nullptr) Value>
int typed_null_argument(short input) {
	return static_cast<int*>(Value) == nullptr ? input + 7 : -1;
}

template<auto... Values>
int mixed_null_pack() {
	return static_cast<int>(sizeof...(Values));
}

struct NullValueMember {
	template<auto Value>
	short null_member(short input) const & {
		return Value == nullptr ? input : static_cast<short>(-1);
	}
};

template<class T>
struct NullValueOwner {
	T base;
	template<auto Value>
	T null_member(short input) const & {
		return Value == nullptr ? base + input : static_cast<T>(-1);
	}
};
}

int main() {
	if (null_tag<nullptr>::value != 42) {
		return 1;
	}
	using namespace test_msvc_function_template_ids;
	NullValueMember member;
	NullValueOwner<long long> owner{35LL};
	if (auto_null_argument<nullptr>(static_cast<short>(35)) != 42 || typed_null_argument<nullptr>(static_cast<short>(35)) != 42) {
		return 2;
	}
	if (member.null_member<nullptr>(static_cast<short>(42)) != 42 || owner.null_member<nullptr>(static_cast<short>(7)) != 42LL) {
		return 3;
	}
	if (mixed_null_pack<nullptr, static_cast<short>(2), 3LL, nullptr>() != 4 || mixed_null_pack<>() != 0) {
		return 4;
	}
	return 0;
}
