// Member-owned primary class templates in function signatures must carry their
// full Itanium identity. The companion shell corpus pins the exact clang spellings;
// this test exercises the same shapes at runtime after a normal build.
namespace member_abi {
template<class T> struct Box {
	T value;
};

template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		template<class V> struct Deep {
			template<class W> struct Deeper { W value; };
			V value;
		};
	};
};

template<class T> using Alias = Box<T>;

int narrow(typename Owner<long long>::template Inner<short> value) {
	return value.value;
}

long long wide(typename Owner<unsigned long long>::template Inner<long long> value) {
	return value.value;
}

int deep(typename Owner<int>::template Inner<short>::template Deep<char> value) {
	return value.value;
}

long long very_deep(typename Owner<int>::template Inner<short>::template Deep<char>::template Deeper<long long> value) {
	return value.value;
}

int via_alias(Alias<unsigned short> value) {
	return value.value;
}

int namespace_control(Box<int> value) {
	return value.value;
}

int repeated(typename Owner<int>::template Inner<short> first, typename Owner<int>::template Inner<short> second) {
	return first.value + second.value;
}
}

int main() {
	typename member_abi::Owner<int>::template Inner<short> inner_short{6};
	typename member_abi::Owner<long long>::template Inner<short> owner_ll_short{7};
	typename member_abi::Owner<unsigned long long>::template Inner<long long> owner_ull_long{8LL};
	typename member_abi::Owner<int>::template Inner<short>::template Deep<char> nested{'a'};
	typename member_abi::Owner<int>::template Inner<short>::template Deep<char>::template Deeper<long long> deepest{13LL};
	member_abi::Alias<unsigned short> aliased{10};
	member_abi::Box<int> control_box{11};
	int failures = 0;
	failures += member_abi::narrow(owner_ll_short) != 7;
	failures += member_abi::wide(owner_ull_long) != 8LL;
	failures += member_abi::deep(nested) != 'a';
	failures += member_abi::very_deep(deepest) != 13LL;
	failures += member_abi::via_alias(aliased) != 10;
	failures += member_abi::namespace_control(control_box) != 11;
	failures += member_abi::repeated(inner_short, inner_short) != 12;
	return failures;
}
