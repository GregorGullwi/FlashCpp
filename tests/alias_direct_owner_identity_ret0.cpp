// A deferred member-owned alias declared before a direct nested or
// member-pointer use must publish the same canonical target to both paths. The
// companion shell corpus pins the exact clang-matching Itanium spellings; this
// test exercises the same signatures at runtime after a normal build.
namespace alias_direct_owner {
template<class T> struct Box {
	T value;
};

template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		int flag;
		template<class V> struct Deep {
			V value;
		};
	};
};

template<class T> using Early = typename Owner<int>::template Inner<T>;
template<class T> using EarlyDeep = typename Early<short>::template Deep<T>;

int via_alias(Early<short> value) {
	return value.value;
}

int direct_simple(typename Owner<int>::template Inner<short> value) {
	return value.value;
}

int via_nested_alias(EarlyDeep<char> value) {
	return value.value;
}

int direct_nested(typename Owner<int>::template Inner<short>::template Deep<char> value) {
	return value.value;
}

long long member_object_pointer(int Owner<int>::Inner<short>::*) {
	return 13LL;
}

long long via_wide_alias(Early<unsigned long long> value) {
	return static_cast<long long>(value.value);
}

long long direct_wide(typename Owner<int>::template Inner<unsigned long long> value) {
	return static_cast<long long>(value.value);
}
}

int main() {
	using namespace alias_direct_owner;
	Early<short> aliased{7};
	typename Owner<int>::template Inner<short> simple{9};
	EarlyDeep<char> nested_aliased{'c'};
	typename Owner<int>::template Inner<short>::template Deep<char> nested{'d'};
	Early<unsigned long long> wide_aliased{5ULL};
	typename Owner<int>::template Inner<unsigned long long> wide_direct{11ULL};
	int Owner<int>::Inner<short>::*member = &Owner<int>::Inner<short>::flag;
	int failures = 0;
	failures += alias_direct_owner::via_alias(aliased) != 7;
	failures += alias_direct_owner::direct_simple(simple) != 9;
	failures += alias_direct_owner::via_nested_alias(nested_aliased) != 'c';
	failures += alias_direct_owner::direct_nested(nested) != 'd';
	failures += alias_direct_owner::member_object_pointer(member) != 13LL;
	failures += alias_direct_owner::via_wide_alias(wide_aliased) != 5LL;
	failures += alias_direct_owner::direct_wide(wide_direct) != 11LL;
	failures += sizeof(aliased) != sizeof(simple);
	failures += sizeof(nested_aliased) != sizeof(nested);
	failures += sizeof(wide_aliased) != sizeof(wide_direct);
	static_assert(sizeof(Box<int>) == sizeof(int));
	static_assert(sizeof(Owner<int>::Inner<short>) >= sizeof(short) + sizeof(int));
	static_assert(sizeof(Owner<int>::Inner<unsigned long long>::Deep<char>) == sizeof(char));
	return failures;
}
