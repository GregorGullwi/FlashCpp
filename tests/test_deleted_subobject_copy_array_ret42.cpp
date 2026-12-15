// [class.copy.ctor]/6: array elements are potentially constructed subobjects,
// so an array of a non-copyable class deletes the enclosing copy constructor.
struct NoCopyElement {
	unsigned int value;
	NoCopyElement() : value(0) {}
	NoCopyElement(const NoCopyElement&) = delete;
};

struct WithArray {
	unsigned long long prefix;
	NoCopyElement elements[3];
};

int main() {
	return __is_constructible(WithArray, const WithArray&) ? 0 : 42;
}
