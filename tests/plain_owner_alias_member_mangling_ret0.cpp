// Member class templates owned by a plain class, and aliases resolving to
// member-owned specializations, must carry their full Itanium identity in a
// function signature. The companion shell corpus pins the exact clang spellings;
// this test exercises the same shapes at runtime after a normal build.
namespace plain_owner_alias_abi {
struct Plain {
	template<class T> struct Inner {
		T value;
		template<class U> struct Deep { U value; };
	};
};

template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		template<class V> struct Deep { V value; };
	};
};

int owner_control(typename Owner<int>::template Inner<short> value) {
	return value.value;
}

int owner_deep(typename Owner<int>::template Inner<short>::template Deep<char> value) {
	return value.value;
}

template<class T> using MemberAlias = typename Owner<int>::template Inner<T>;
template<class T> using PlainAlias = typename Plain::template Inner<T>;
template<class T> using DeepAlias = typename Owner<long long>::template Inner<short>::template Deep<T>;

int plain_value(typename Plain::template Inner<short> value) {
	return value.value;
}

long long plain_wide(typename Plain::template Inner<long long> value, typename Plain::template Inner<char> other) {
	return value.value + other.value;
}

int plain_deep(typename Plain::template Inner<unsigned short>::template Deep<unsigned long long> value) {
	return static_cast<int>(value.value);
}

int via_member_alias(MemberAlias<unsigned short> value) {
	return value.value;
}

int via_plain_alias(PlainAlias<unsigned short> value) {
	return value.value;
}

int via_deep_alias(DeepAlias<char> value) {
	return value.value;
}

int repeated(typename Plain::template Inner<short> first, typename Plain::template Inner<short> second) {
	return first.value + second.value;
}
}

int main() {
	using namespace plain_owner_alias_abi;
	typename Plain::template Inner<short> plain_short{6};
	typename Plain::template Inner<long long> plain_long{7LL};
	typename Plain::template Inner<char> plain_char{2};
	typename Plain::template Inner<unsigned short>::template Deep<unsigned long long> plain_nested{11ULL};
	MemberAlias<unsigned short> member_aliased{4};
	PlainAlias<unsigned short> plain_aliased{5};
	DeepAlias<char> deep_aliased{'c'};
	typename Owner<int>::template Inner<short> owner_inner{8};
	typename Owner<int>::template Inner<short>::template Deep<char> owner_nested{'d'};
	int failures = 0;
	failures += plain_owner_alias_abi::plain_value(plain_short) != 6;
	failures += plain_owner_alias_abi::plain_wide(plain_long, plain_char) != 9LL;
	failures += plain_owner_alias_abi::plain_deep(plain_nested) != 11;
	failures += plain_owner_alias_abi::via_member_alias(member_aliased) != 4;
	failures += plain_owner_alias_abi::via_plain_alias(plain_aliased) != 5;
	failures += plain_owner_alias_abi::via_deep_alias(deep_aliased) != 'c';
	failures += plain_owner_alias_abi::owner_control(owner_inner) != 8;
	failures += plain_owner_alias_abi::owner_deep(owner_nested) != 'd';
	failures += plain_owner_alias_abi::repeated(plain_short, plain_short) != 12;
	return failures;
}
