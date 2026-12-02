// A three-head definition whose function template has both a template-head
// requires-clause and a trailing requires-clause identifies the in-class
// declaration by their conjunction, not by just one of the two clauses.
template<class V> concept FunctionHeadOk = sizeof(V) > 0;
template<class V> concept FunctionTailOk = sizeof(V) <= 8;

template<class T>
struct FunctionRequiresOwner {
	template<class U>
	struct Box {
		template<class V> requires FunctionHeadOk<V> V convert(V value) requires FunctionTailOk<V>;
	};
};

template<class T>
template<class U>
template<class V> requires FunctionHeadOk<V>
V FunctionRequiresOwner<T>::Box<U>::convert(V value) requires FunctionTailOk<V> {
	return value + static_cast<V>(sizeof(T));
}

int main() {
	FunctionRequiresOwner<char>::Box<short> first;
	FunctionRequiresOwner<long long>::Box<int> second;
	if (first.convert(static_cast<short>(2)) != 3) {
		return 1;
	}
	return second.convert(4) == 12 ? 0 : 2;
}
