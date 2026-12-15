// Both a class-template instantiation with a deleted copy constructor and a
// wrapper whose template argument has a deleted copy must delete the implicit
// copy constructor of the enclosing class.
struct DeletedCopy {
	unsigned long long wide;
	DeletedCopy() : wide(0) {}
	DeletedCopy(const DeletedCopy&) = delete;
};

template <typename T>
struct Box {
	unsigned short tag;
	T value;
	Box() : tag(0), value() {}
	Box(const Box&) = delete;
};

template <typename T>
struct Wrapper {
	unsigned int marker;
	T value;
	Wrapper() : marker(0), value() {}
};

struct HoldsBox {
	unsigned long long head;
	Box<unsigned long long> box;
};

int main() {
	const bool box_deleted = !__is_constructible(Box<unsigned long long>, const Box<unsigned long long>&);
	const bool wrapper_deleted = !__is_constructible(Wrapper<DeletedCopy>, const Wrapper<DeletedCopy>&);
	const bool holder_deleted = !__is_constructible(HoldsBox, const HoldsBox&);
	return box_deleted && wrapper_deleted && holder_deleted ? 42 : 0;
}
