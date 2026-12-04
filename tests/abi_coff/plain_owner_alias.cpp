namespace plain_alias {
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

void owner_control(typename Owner<int>::template Inner<short>) {}
void owner_deep(typename Owner<int>::template Inner<short>::template Deep<char>) {}
template<class T> using MemberAlias = typename Owner<int>::template Inner<T>;
template<class T> using PlainAlias = typename Plain::template Inner<T>;
template<class T> using DeepAlias = typename Owner<long long>::template Inner<short>::template Deep<T>;
void plain_value(typename Plain::template Inner<short>) {}
void plain_wide(typename Plain::template Inner<long long>, typename Plain::template Inner<char>) {}
void plain_deep(typename Plain::template Inner<unsigned short>::template Deep<unsigned long long>) {}
void plain_repeated(typename Plain::template Inner<short>, typename Plain::template Inner<short>) {}
void plain_ptr(int (Plain::Inner<short>::*)(Plain::Inner<long long>)) {}
void via_member_alias(MemberAlias<unsigned short>) {}
void via_plain_alias(PlainAlias<unsigned short>) {}
void via_deep_alias(DeepAlias<char>) {}
}
void global_control(plain_alias::Plain::Inner<int>, plain_alias::Owner<int>::Inner<short>) {}
