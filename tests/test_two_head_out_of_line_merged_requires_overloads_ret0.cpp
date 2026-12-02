// Both the template-head and the trailing requires-clause contribute to a
// member template's associated constraints. An out-of-line definition that
// carries both must identify the same in-class declaration as its overload.
template<class T> concept PositiveSize = sizeof(T) > 0;
template<class T> concept SmallType = sizeof(T) <= 4;
template<class T> concept WideType = sizeof(T) > 4;

template<class Tag>
struct MergedPicker {
	template<class T> requires PositiveSize<T> int pick(T value) requires SmallType<T>;
	template<class T> requires PositiveSize<T> int pick(T value) requires WideType<T>;
};

template<class Tag>
template<class V> requires PositiveSize<V>
int MergedPicker<Tag>::pick(V value) requires WideType<V> {
	return static_cast<int>(value) + static_cast<int>(sizeof(Tag));
}

template<class Tag>
template<class V> requires PositiveSize<V>
int MergedPicker<Tag>::pick(V value) requires SmallType<V> {
	return static_cast<int>(value) + static_cast<int>(sizeof(Tag)) + 100;
}

int main() {
	MergedPicker<char> picker;
	if (picker.pick(static_cast<short>(2)) != 103) {
		return 1;
	}
	if (picker.pick(static_cast<int>(4)) != 105) {
		return 2;
	}
	if (picker.pick(static_cast<long long>(4)) != 5) {
		return 3;
	}
	return 0;
}
