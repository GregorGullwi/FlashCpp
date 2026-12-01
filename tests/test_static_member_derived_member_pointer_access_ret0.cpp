// Access through a static data member whose class has a base subobject must use
// the complete layout: the inherited and direct data-member pointers have
// different offsets and are both pointer-sized.

struct C {
	int first;
	int second;
};

struct Base {
	int C::* inherited_pointer;
	int inherited_value;
};

struct Derived : Base {
	int C::* direct_pointer;
	int direct_value;
};

struct Holder {
	static Derived value;
};

Derived Holder::value;

int main() {
	C object{1, 2};
	Holder::value.inherited_pointer = &C::first;
	Holder::value.direct_pointer = &C::second;
	if (object.*Holder::value.inherited_pointer != 1) {
		return 1;
	}
	if (object.*Holder::value.direct_pointer != 2) {
		return 2;
	}
	object.*Holder::value.inherited_pointer = 5;
	if (object.first != 5) {
		return 3;
	}
	object.*Holder::value.direct_pointer = 6;
	if (object.second != 6) {
		return 4;
	}
	// Assigning the direct member must not corrupt the inherited subobject.
	if (object.*Holder::value.inherited_pointer != 5) {
		return 5;
	}
	Holder::value.inherited_value = 31;
	Holder::value.direct_value = 32;
	if (Holder::value.inherited_value != 31) {
		return 6;
	}
	if (Holder::value.direct_value != 32) {
		return 7;
	}
	// A global and a local of the same type are the controls for the layout.
	Derived global_value;
	global_value.inherited_pointer = &C::first;
	global_value.direct_pointer = &C::second;
	Derived local_value;
	local_value.inherited_pointer = &C::first;
	local_value.direct_pointer = &C::second;
	C second_object{7, 8};
	if (second_object.*global_value.inherited_pointer != 7 || second_object.*global_value.direct_pointer != 8) {
		return 8;
	}
	if (second_object.*local_value.inherited_pointer != 7 || second_object.*local_value.direct_pointer != 8) {
		return 9;
	}
	// A static member reached through an instance is the same object and must
	// use the same complete layout.
	Holder instance;
	instance.value.inherited_pointer = &C::first;
	instance.value.direct_pointer = &C::second;
	C third_object{9, 10};
	if (third_object.*instance.value.inherited_pointer != 9) {
		return 10;
	}
	if (third_object.*instance.value.direct_pointer != 10) {
		return 11;
	}
	if (Holder::value.direct_pointer != instance.value.direct_pointer) {
		return 12;
	}
	return 0;
}
