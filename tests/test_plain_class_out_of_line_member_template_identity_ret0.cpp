// A member function template of a non-template class redeclares the in-class
// declaration through the class's published EntityId, not through a class
// template pattern. The out-of-line definition must adopt that declaration's
// identity so its delayed body is attached and its own parameter references are
// stamped by declaration and position. Distinct overloads keep distinct bodies.
namespace plain_identity {

struct Box {
	template<class T> T convert(T value);
	template<class T> T convert(T value, int offset);
	template<class T> T* address(T* value);
};

template<class T> T Box::convert(T value) { return value; }
template<class T> T Box::convert(T value, int offset) { return static_cast<T>(static_cast<int>(value) + offset); }
template<class T> T* Box::address(T* value) { return value; }

struct Wide {
	long long first;
	long long second;
};

} // namespace plain_identity

int main() {
	plain_identity::Box box;
	if (box.convert(static_cast<short>(40)) != 40) {
		return 1;
	}
	if (box.convert(41LL, 1) != 42LL) {
		return 2;
	}
	int target = 42;
	int* address = box.address(&target);
	if (address != &target || *address != 42) {
		return 3;
	}
	plain_identity::Wide wide{40, 2};
	if (box.convert(wide).first != 40) {
		return 4;
	}
	return 0;
}
