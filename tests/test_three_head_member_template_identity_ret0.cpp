namespace three_heads {
template<class T>
struct Owner {
	template<class U>
	struct Box {
		template<class V>
		V convert(V value);

		template<class V, class W>
		V convert(V value);

		template<class V>
		V select(T, V value);

		template<class V>
		V select(U, V value);
	};
};
}

template<class T>
template<class U>
template<class V>
V three_heads::Owner<T>::Box<U>::convert(V value) {
	return value + sizeof(T) + sizeof(U);
}

template<class T>
template<class U>
template<class V, class W>
V three_heads::Owner<T>::Box<U>::convert(V value) {
	return value + sizeof(T) + sizeof(U) + sizeof(W);
}

template<class U>
template<class T>
template<class V>
V three_heads::Owner<U>::Box<T>::select(U, V value) {
	return value + 41;
}

template<class U>
template<class T>
template<class V>
V three_heads::Owner<U>::Box<T>::select(T, V value) {
	return value + 23;
}

int main() {
	three_heads::Owner<char>::Box<short> box;
	if (box.convert(4) != 7 || box.convert<int, long long>(4) != 15) {
		return 1;
	}
	return box.select('a', 1) == 42 ? 0 : 2;
}
