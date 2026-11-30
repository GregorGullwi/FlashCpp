template<class T>
concept Sized = sizeof(T) != 0;

struct Carrier {
	template<class U>
	struct AddPtr {
		using type = U*;
	};
};

template<class T>
struct Owner {
	template<class V>
	int pick(typename T::template AddPtr<int>::type) requires Sized<V>;
};

template<class T>
template<class V>
int Owner<T>::pick(typename T::template AddPtr<long>::type value) requires Sized<V> {
	return sizeof(*value);
}

int main() {
	Owner<Carrier> owner;
	int value = 0;
	return owner.pick<int>(&value);
}
