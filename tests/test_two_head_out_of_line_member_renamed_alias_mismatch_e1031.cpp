struct Carrier {
	template<class U>
	struct AddPtr {
		using type = U*;
	};
};

template<class T>
struct Owner {
	template<class V>
	int f(typename T::template AddPtr<int>::type);
};

template<class X>
template<class W>
int Owner<X>::f(typename X::template AddPtr<long>::type value) {
	return sizeof(*value);
}

int main() {
	Owner<Carrier> owner;
	int value = 0;
	return owner.f<int>(&value);
}
