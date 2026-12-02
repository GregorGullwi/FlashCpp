// A non-const member template operator+ must not bind through a const receiver.
// The instantiated body would otherwise be selected and called silently.
template<class T>
struct MutableBox {
	template<class V>
	V operator+(V rhs) {
		return static_cast<V>(rhs + sizeof(T));
	}
};

int main() {
	const MutableBox<long long> box;
	unsigned char value = 2;
	int result = box + value;
	return result;
}
