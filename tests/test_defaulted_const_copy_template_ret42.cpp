// Deletion must be judged on the substituted subobject's copy signature, not
// on the dependent pattern. The mutable-only member's copy cannot bind the
// const source of the instantiated defaulted copy; a const-copy member is the
// control and stays constructible.
struct MutableOnlyPayload {
	unsigned long long wide;
	MutableOnlyPayload() : wide(0) {}
	MutableOnlyPayload(MutableOnlyPayload& other) : wide(other.wide) {}
};

struct ConstCopyPayload {
	unsigned short narrow;
	ConstCopyPayload() : narrow(0) {}
	ConstCopyPayload(const ConstCopyPayload& other) : narrow(other.narrow) {}
};

template <typename T>
struct ConstDefaultedBox {
	unsigned int tag;
	T value;
	ConstDefaultedBox() : tag(0), value() {}
	ConstDefaultedBox(const ConstDefaultedBox&) = default;
};

int main() {
	const bool mutable_deleted = !__is_constructible(ConstDefaultedBox<MutableOnlyPayload>, const ConstDefaultedBox<MutableOnlyPayload>&);
	const bool const_usable = __is_constructible(ConstDefaultedBox<ConstCopyPayload>, const ConstDefaultedBox<ConstCopyPayload>&);
	return mutable_deleted && const_usable ? 42 : 0;
}
