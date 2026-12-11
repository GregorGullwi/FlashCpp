// A deleted constructor whose parameter only looks like the class name is not
// a copy/move special member. Reference-to-pointer, reference-to-array and
// multi-argument deleted declarations must not suppress a viable defaulted
// copy constructor for a same-type lvalue.
struct RefToPointer {
	unsigned long long wide;
	unsigned short narrow;
	RefToPointer() : wide(7), narrow(3) {}
	RefToPointer(RefToPointer&) = default;
	RefToPointer(RefToPointer*&) = delete;
};

struct ArrayElement {
	unsigned int value;
};

struct RefToArray {
	unsigned long long wide;
	unsigned char narrow;
	RefToArray() : wide(11), narrow(5) {}
	RefToArray(RefToArray&) = default;
	RefToArray(ArrayElement (&items)[2]) = delete;
};

struct OwnArrayRef {
	unsigned int value;
	OwnArrayRef() : value(13) {}
	OwnArrayRef(OwnArrayRef&) = default;
	OwnArrayRef(OwnArrayRef (&items)[2]) = delete;
};

struct MultiArgDeleted {
	unsigned long long wide;
	unsigned short narrow;
	MultiArgDeleted() : wide(17), narrow(9) {}
	MultiArgDeleted(MultiArgDeleted&) = default;
	MultiArgDeleted(MultiArgDeleted&, int) = delete;
};

template <typename T>
struct TemplatedDeletedTwin {
	T value;
	TemplatedDeletedTwin() : value(19) {}
	TemplatedDeletedTwin(TemplatedDeletedTwin&) = default;
	TemplatedDeletedTwin(TemplatedDeletedTwin*&) = delete;
};

int main() {
	ArrayElement elements[2] = {{1}, {2}};
	OwnArrayRef own_array[2];
	RefToPointer pointer_source;
	RefToPointer pointer_copy(pointer_source);
	RefToArray array_source;
	RefToArray array_copy(array_source);
	OwnArrayRef own_array_source;
	OwnArrayRef own_array_copy(own_array_source);
	MultiArgDeleted multi_source;
	MultiArgDeleted multi_copy(multi_source);
	TemplatedDeletedTwin<unsigned long long> wide_source;
	TemplatedDeletedTwin<unsigned long long> wide_copy(wide_source);
	TemplatedDeletedTwin<unsigned short> narrow_source;
	TemplatedDeletedTwin<unsigned short> narrow_copy(narrow_source);
	return pointer_copy.wide == 7 && pointer_copy.narrow == 3 &&
		array_copy.wide == 11 && array_copy.narrow == 5 &&
		own_array_copy.value == 13 && multi_copy.wide == 17 && multi_copy.narrow == 9 &&
		wide_copy.value == 19 && narrow_copy.value == 19 &&
		elements[0].value == 1 && elements[1].value == 2 &&
		own_array[0].value == 13 && own_array[1].value == 13 ? 0 : 1;
}
