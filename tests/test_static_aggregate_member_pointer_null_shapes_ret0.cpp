// Zero-initialized static storage around data-member pointers in less common
// shapes: inherited base subobjects, a non-primary base, bitfield neighbours,
// packed records, and polymorphic records that also need a vptr relocation.

struct C {
	int first;
	int second;
};

struct Base {
	int C::* base_pointer;
	int base_value;
};

struct Derived : Base {
	int C::* derived_pointer;
	int derived_value;
};

struct Filler {
	long long pad;
};

struct NonPrimary : Filler, Base {
	int C::* own_pointer;
};

#pragma pack(1)
struct PackedHolder {
	char tag;
	int C::* pointer;
	int value;
};
#pragma pack()

struct BitfieldNeighbour {
	unsigned head : 3;
	int C::* pointer;
	unsigned tail : 5;
};

struct Poly {
	virtual int kind() { return 7; }
	int C::* pointer;
	int value;
};

Derived uninitialized_derived;
Derived zero_derived{};
NonPrimary zero_non_primary{};
PackedHolder zero_packed{};
BitfieldNeighbour zero_bits{};
Poly zero_poly;
Derived derived_array[2]{};

static int checkInheritance() {
	if (uninitialized_derived.base_pointer != nullptr || uninitialized_derived.derived_pointer != nullptr) {
		return 1;
	}
	if (uninitialized_derived.base_value != 0 || uninitialized_derived.derived_value != 0) {
		return 2;
	}
	if (zero_derived.base_pointer != nullptr || zero_derived.derived_pointer != nullptr) {
		return 3;
	}
	if (zero_non_primary.base_pointer != nullptr || zero_non_primary.own_pointer != nullptr) {
		return 4;
	}
	if (zero_non_primary.base_value != 0) {
		return 5;
	}
	for (int index = 0; index < 2; ++index) {
		if (derived_array[index].base_pointer != nullptr || derived_array[index].derived_pointer != nullptr) {
			return 7;
		}
	}
	C object{11, 22};
	zero_derived.base_pointer = &C::first;
	zero_derived.derived_pointer = &C::second;
	object.*zero_derived.base_pointer = 33;
	object.*zero_derived.derived_pointer = 44;
	if (object.first != 33 || object.second != 44) {
		return 8;
	}
	zero_non_primary.base_pointer = &C::second;
	object.*zero_non_primary.base_pointer = 55;
	if (object.second != 55) {
		return 9;
	}
	return 0;
}

static int checkBitfieldsAndPacking() {
	if (zero_bits.head != 0 || zero_bits.tail != 0) {
		return 10;
	}
	if (zero_bits.pointer != nullptr) {
		return 11;
	}
	if (zero_packed.tag != 0 || zero_packed.value != 0) {
		return 12;
	}
	if (zero_packed.pointer != nullptr) {
		return 13;
	}
	C object{1, 2};
	zero_bits.head = 5;
	zero_bits.tail = 17;
	zero_bits.pointer = &C::second;
	object.*zero_bits.pointer = 66;
	if (zero_bits.head != 5 || zero_bits.tail != 17 || object.second != 66) {
		return 14;
	}
	zero_packed.pointer = &C::first;
	object.*zero_packed.pointer = 77;
	if (object.first != 77) {
		return 15;
	}
	return 0;
}

static int checkPolymorphic() {
	// A virtual call on a namespace-scope object name is a separate compiler
	// gap, so reach the same object through a reference.
	Poly& poly_reference = zero_poly;
	if (poly_reference.kind() != 7) {
		return 16;
	}
	if (zero_poly.pointer != nullptr || zero_poly.value != 0) {
		return 17;
	}
	C object{3, 4};
	zero_poly.pointer = &C::first;
	object.*zero_poly.pointer = 88;
	if (object.first != 88) {
		return 20;
	}
	return 0;
}

int main() {
	if (const int inheritance_result = checkInheritance(); inheritance_result != 0) {
		return inheritance_result;
	}
	if (const int layout_result = checkBitfieldsAndPacking(); layout_result != 0) {
		return layout_result;
	}
	return checkPolymorphic();
}
