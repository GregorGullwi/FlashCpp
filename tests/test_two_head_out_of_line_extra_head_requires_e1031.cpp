template<class T>
concept Small = sizeof(T) <= 4;

template<class T>
concept Large = sizeof(T) > 4;

template<class Tag>
struct Picker {
	template<class T>
	int pick(T value) requires Small<T>;

	template<class T>
	int pick(T value) requires Large<T>;
};

template<class Tag>
template<class V>
int Picker<Tag>::pick(V value) requires Large<V> {
	return static_cast<int>(value) + 40;
}

template<class Tag>
template<class V> requires (sizeof(V) <= 8)
int Picker<Tag>::pick(V value) requires Small<V> {
	return static_cast<int>(value) + 10;
}

int main() {
	Picker<char> picker;
	return picker.pick(static_cast<short>(2));
}
