// A requires-clause on the member class head constrains that class, not the
// function template. A three-head definition carrying it still redeclares the
// in-class member template of the very same member class pattern.
template<class U> concept BoxAllowed = sizeof(U) <= 8;

template<class T>
struct ClassHeadOwner {
	template<class U> requires BoxAllowed<U>
	struct Box {
		template<class V> V convert(V value);
	};
};

template<class T>
template<class U> requires BoxAllowed<U>
template<class V>
V ClassHeadOwner<T>::Box<U>::convert(V value) {
	return value + static_cast<V>(sizeof(T));
}

int main() {
	ClassHeadOwner<char>::Box<short> small_box;
	ClassHeadOwner<long long>::Box<int> wide_box;
	if (small_box.convert(static_cast<short>(2)) != 3) {
		return 1;
	}
	return wide_box.convert(4) == 12 ? 0 : 2;
}
