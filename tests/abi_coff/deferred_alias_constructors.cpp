namespace alias_direct_abi {
template<class T>
struct Owner {
	T key;
	Owner() : key(3) {}

	template<class U>
	struct Inner {
		U value;
		Inner() : value(7) {}

		template<class V>
		struct Deep {
			V value;
			Deep() : value(9) {}
		};
	};
};

template<class T>
using Early = typename Owner<int>::template Inner<T>;

template<class T>
using EarlyDeep = typename Early<short>::template Deep<T>;

int useOwners() {
	Early<short> first;
	EarlyDeep<char> second;
	typename Owner<int>::template Inner<short> direct;
	Owner<int> owner;
	return first.value + second.value + direct.value + owner.key;
}
}
