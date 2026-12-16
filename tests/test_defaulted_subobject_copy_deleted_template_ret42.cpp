// Deletion must be published on the instantiated defaulted copy constructor,
// not just on the class-template pattern whose member type is dependent.
// A wrapper with its own defaulted copy checks transitive propagation.
struct NoCopyPayload {
	unsigned long long wide;
	unsigned short narrow;
	NoCopyPayload() : wide(0), narrow(0) {}
	NoCopyPayload(const NoCopyPayload&) = delete;
};

template <typename T>
struct DefaultedBox {
	unsigned int tag;
	T value;
	DefaultedBox() : tag(0), value() {}
	DefaultedBox(const DefaultedBox&) = default;
};

template <typename T>
struct DefaultedWrapper {
	unsigned short tag;
	T value;
	DefaultedWrapper() : tag(0), value() {}
	DefaultedWrapper(const DefaultedWrapper&) = default;
};

int main() {
	const bool box_deleted = !__is_constructible(DefaultedBox<NoCopyPayload>, const DefaultedBox<NoCopyPayload>&);
	const bool copyable_wrapper = __is_constructible(DefaultedWrapper<DefaultedBox<unsigned long long>>,
		const DefaultedWrapper<DefaultedBox<unsigned long long>>&);
	const bool transitive_deleted =
		!__is_constructible(DefaultedWrapper<DefaultedBox<NoCopyPayload>>, const DefaultedWrapper<DefaultedBox<NoCopyPayload>>&);
	return box_deleted && copyable_wrapper && transitive_deleted ? 42 : 0;
}
