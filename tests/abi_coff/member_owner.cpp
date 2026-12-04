namespace member_abi {
template<class T> struct Box { T value; };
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
void narrow(typename Owner<long long>::template Inner<short>) {}
void wide(typename Owner<unsigned long long>::template Inner<long long>) {}
void deep(typename Owner<int>::template Inner<short>::template Deep<char>) {}
void very_deep(typename Owner<int>::template Inner<short>::template Deep<char>::template Deeper<long long>) {}
void alias(Alias<unsigned short>) {}
void control(Box<int>) {}
void repeated(typename Owner<int>::template Inner<short>, typename Owner<int>::template Inner<short>) {}
void differing(typename Owner<int>::template Inner<short>, typename Owner<int>::template Inner<long>) {}
void member_ptr(int (Owner<int>::template Inner<short>::*)(Box<unsigned int>)) {}
}
void global_control(member_abi::Box<int>, member_abi::Box<long>) {}
