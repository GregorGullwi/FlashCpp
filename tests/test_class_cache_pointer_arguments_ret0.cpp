template<class T> struct Leaf { T data; };
template<class T> struct Box { T value; };
using Scalar = short;
using Pointer = Scalar*;
using Nested = Leaf<long long>;
using NestedPointer = Nested*;

// The member must retain the pointer layer when its pointee is itself a
// specialization. Arithmetic forces semantic analysis to resolve the arrow.
long long read(Box<Leaf<long long>*>& box, short extra) {
	return box.value->data + extra;
}

int main() {
	Scalar value = 5;
	Box<Pointer> single;
	single.value = &value;
	Box<short**> twice;
	twice.value = &single.value;
	Box<short*> again;
	again.value = *twice.value;
	Box<Scalar> plain;
	plain.value = *again.value;
	if (plain.value != 5 || sizeof(plain) != sizeof(short)) {
		return 1;
	}
	Box<Nested> object;
	object.value.data = 37;
	Box<NestedPointer> indirect;
	indirect.value = &object.value;
	Box<Leaf<long long>*> repeated;
	repeated.value = indirect.value;
	if (read(repeated, plain.value) != 42) {
		return 2;
	}
	return repeated.value->data + plain.value == 42 ? 0 : 3;
}
