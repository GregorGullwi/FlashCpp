// The bounded subobject walk must reach every element of an array member
// whose element type has a deleted copy, deleting the enclosing defaulted
// copy constructor. Mixed element widths cover array layout paths.
struct NoCopyElement {
	unsigned long long wide;
	NoCopyElement() : wide(0) {}
	NoCopyElement(const NoCopyElement&) = delete;
};

struct DefaultedArray {
	unsigned short head;
	NoCopyElement items[2];
	DefaultedArray() : head(0) {}
	DefaultedArray(const DefaultedArray&) = default;
};

int main() {
	return !__is_constructible(DefaultedArray, const DefaultedArray&) ? 42 : 0;
}
