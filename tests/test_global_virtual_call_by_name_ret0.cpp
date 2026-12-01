// Direct virtual calls on namespace-scope objects must use the object's address,
// just like calls through a local or a reference.

struct Base {
	virtual int value() const { return 1; }
	virtual int extra() const { return 10; }
	int base_value;
};

struct Derived : Base {
	int value() const override { return 2; }
	int extra() const override { return 20; }
	int derived_value;
};

struct Sibling : Base {
	int value() const override { return 3; }
	int extra() const override { return 30; }
};

struct Deeper : Derived {
	int value() const override { return 4; }
};

Base global_base;
Derived global_derived;
Sibling global_sibling;
Deeper global_deeper;
Base* global_pointer = &global_derived;

namespace inner {
Derived nested_global;
}

int main() {
	if (global_base.value() != 1) {
		return 1;
	}
	if (global_base.extra() != 10) {
		return 2;
	}
	if (global_derived.value() != 2) {
		return 3;
	}
	if (global_derived.extra() != 20) {
		return 4;
	}
	if (global_sibling.value() != 3) {
		return 5;
	}
	if (global_deeper.value() != 4) {
		return 6;
	}
	if (global_deeper.extra() != 20) {
		return 7;
	}
	if (global_pointer->value() != 2) {
		return 8;
	}
	if (global_pointer->extra() != 20) {
		return 9;
	}
	global_derived.base_value = 11;
	global_derived.derived_value = 12;
	if (global_derived.base_value != 11 || global_derived.derived_value != 12) {
		return 10;
	}
	if (inner::nested_global.value() != 2) {
		return 13;
	}
	if (inner::nested_global.extra() != 20) {
		return 14;
	}
	return 0;
}
