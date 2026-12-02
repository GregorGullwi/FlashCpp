// Operator declarators are ordinary member declarators: three-head out-of-line
// definitions of an operator must adopt the in-class member template declaration
// instead of declining identity. Two arities and mixed native widths keep the
// overload identities distinct.
template<class T>
struct OperatorOwner {
	template<class U>
	struct Box {
		template<class V> V operator()(V value);
		template<class V, class W> V operator()(V value, W extra);
	};
};

template<class T>
template<class U>
template<class V>
V OperatorOwner<T>::Box<U>::operator()(V value) {
	return value + static_cast<V>(sizeof(T));
}

template<class T>
template<class U>
template<class V, class W>
V OperatorOwner<T>::Box<U>::operator()(V value, W extra) {
	return value + static_cast<V>(sizeof(U) + extra);
}

int main() {
	OperatorOwner<char>::Box<short> box;
	short single = box(static_cast<short>(2));
	if (single != 3) {
		return 1;
	}
	short pair = box(static_cast<short>(2), 1);
	return pair == 5 ? 0 : 2;
}
