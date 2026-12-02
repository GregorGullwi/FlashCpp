// A non-const member template operator[] must not bind through a const receiver.
// The instantiated body is otherwise selected correctly, so this guards the
// constness check on the member-template subscript resolution path.

template<class T>
struct MutableBox {
	template<class V>
	V operator[](V index) {
		return static_cast<V>(index + sizeof(T));
	}
};

int main() {
	const MutableBox<long long> box;
	unsigned char index = 2;
	int value = box[index];
	return value;
}
