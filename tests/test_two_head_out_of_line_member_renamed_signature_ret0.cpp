template<class T, class U>
struct Owner {
	template<class V>
	V select(T*, V);

	template<class V>
	V select(U*, V);

	template<class V>
	V measure(T, V);
};

template<class U, class T>
template<class W>
W Owner<U, T>::select(U*, W value) {
	return value + 10 * sizeof(U) + sizeof(T);
}

template<class U, class T>
template<class W>
W Owner<U, T>::select(T*, W value) {
	return value + 100 * sizeof(T) + sizeof(U);
}

template<class X, class Y>
template<class Z>
Z Owner<X, Y>::measure(X, Z value) {
	return value + sizeof(X) + 10 * sizeof(Y);
}

int main() {
	Owner<char, int> owner;
	char ch = 0;
	int number = 0;
	if (owner.select(&ch, 1) != 15 || owner.select(&number, 2) != 403) {
		return 1;
	}
	return owner.measure(ch, 1) == 42 ? 0 : 2;
}
