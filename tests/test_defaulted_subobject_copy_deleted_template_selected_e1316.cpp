// The instantiated defaulted copy constructor must publish its deleted state
// so overload resolution diagnoses DeletedCopyConstructor (#1316) rather than
// treating the template specialization as a viable copy.
struct NoCopyPayload {
	unsigned long long wide;
	NoCopyPayload() : wide(0) {}
	NoCopyPayload(const NoCopyPayload&) = delete;
};

template <typename T>
struct DefaultedBox {
	unsigned short tag;
	T value;
	DefaultedBox() : tag(0), value() {}
	DefaultedBox(const DefaultedBox&) = default;
};

int main() {
	DefaultedBox<NoCopyPayload> source;
	DefaultedBox<NoCopyPayload> copy(source);
	return static_cast<int>(copy.tag);
}
