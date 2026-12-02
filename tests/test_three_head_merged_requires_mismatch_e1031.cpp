// A three-head overload set whose definitions carry a different template-head
// constraint than the declarations cannot identify a replay target. Two same-
// signature declarations keep the structural fallback ambiguous, so attachment
// must fail closed instead of choosing one of them.
template<class V> concept FunctionHeadOk = sizeof(V) > 0;
template<class V> concept OtherHead = sizeof(V) > 0;
template<class V> concept TailSmall = sizeof(V) <= 8;
template<class V> concept TailWide = sizeof(V) <= 16;

template<class T>
struct ThreeHeadMismatchOwner {
	template<class U>
	struct Box {
		template<class V> requires FunctionHeadOk<V> V convert(V value) requires TailSmall<V>;
		template<class V> requires FunctionHeadOk<V> V convert(V value) requires TailWide<V>;
	};
};

template<class T>
template<class U>
template<class V> requires OtherHead<V>
V ThreeHeadMismatchOwner<T>::Box<U>::convert(V value) requires TailSmall<V> {
	return value;
}

template<class T>
template<class U>
template<class V> requires OtherHead<V>
V ThreeHeadMismatchOwner<T>::Box<U>::convert(V value) requires TailWide<V> {
	return value + 1;
}

int main() {
	ThreeHeadMismatchOwner<int>::Box<short> box;
	return box.convert(static_cast<short>(2));
}
