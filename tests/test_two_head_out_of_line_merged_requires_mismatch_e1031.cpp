// The definitions' template-head constraints differ from the declarations'.
// The merged associated constraints cannot identify a replay target, and two
// same-signature overloads make structural attachment ambiguous, so the
// definitions must fail closed instead of attaching to the wrong overload.
template<class T> concept PositiveSize = sizeof(T) > 0;
template<class T> concept SmallType = sizeof(T) <= 4;
template<class T> concept WideType = sizeof(T) > 4;
template<class T> concept OtherSize = sizeof(T) >= 2;

template<class Tag>
struct MergedMismatchPicker {
	template<class T> requires PositiveSize<T> int pick(T value) requires SmallType<T>;
	template<class T> requires PositiveSize<T> int pick(T value) requires WideType<T>;
};

template<class Tag>
template<class V> requires OtherSize<V>
int MergedMismatchPicker<Tag>::pick(V value) requires SmallType<V> {
	return static_cast<int>(value);
}

template<class Tag>
template<class V> requires OtherSize<V>
int MergedMismatchPicker<Tag>::pick(V value) requires WideType<V> {
	return static_cast<int>(value) + 1;
}

int main() {
	MergedMismatchPicker<char> picker;
	return picker.pick(static_cast<short>(2));
}
