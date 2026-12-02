// A virtual member declared in a secondary polymorphic base must dispatch
// through that base subobject's vtable. Its slot index is relative to the
// declaring class's vtable, not the most-derived primary vtable (where it may
// not appear at all).

struct Left {
	long long left_value;
	virtual int left() {
		return 1;
	}
};

struct Right {
	long long right_value;
	virtual int right() {
		return 2;
	}
	virtual int other() {
		return 3;
	}
};

struct Derived : Left, Right {
	int right() override {
		return 20;
	}
	int other() override {
		return 30;
	}
};

struct Sibling : Left, Right {};

int main() {
	Derived derived;
	int (Derived::*right)() = &Derived::right;
	if ((derived.*right)() != 20) {
		return 1;
	}
	int (Derived::*other)() = &Derived::other;
	if ((derived.*other)() != 30) {
		return 2;
	}
	int (Right::*right_base)() = &Right::right;
	if ((derived.*right_base)() != 20) {
		return 3;
	}
	int (Right::*other_base)() = &Right::other;
	if ((derived.*other_base)() != 30) {
		return 4;
	}

	Derived* object_pointer = &derived;
	if ((object_pointer->*right)() != 20) {
		return 5;
	}
	Derived& object_reference = derived;
	if ((object_reference.*other)() != 30) {
		return 6;
	}

	// A non-overridden virtual still dispatches through the secondary vtable.
	Sibling sibling;
	int (Right::*plain)() = &Right::other;
	if ((sibling.*plain)() != 3) {
		return 7;
	}

	// The pointer value remains assignable and comparable.
	right = other;
	if ((derived.*right)() != 30) {
		return 8;
	}
	if (right == other_base) {
		return 9;
	}
	if (right != other) {
		return 10;
	}

	// Data in the secondary subobject stays intact across dispatch.
	derived.right_value = 17;
	derived.left_value = 11;
	if (derived.right_value != 17 || derived.left_value != 11) {
		return 11;
	}
	return 0;
}
