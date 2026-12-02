// A `.*` call on a namespace-scope object must operate on the object's own
// storage, not on a truncated lvalue-to-rvalue copy. [expr.mptr.oper] does not
// perform that conversion for the object operand of `.*`.

struct Left {
	virtual int left() { return 1; }
	int left_value;
};

struct Right {
	virtual int right() { return 2; }
	int right_value;
};

struct Derived : Left, Right {
	int right() override { return 20; }
};

struct Simple {
	virtual int value() { return 1; }
	int simple_value;
};

struct SimpleDerived : Simple {
	int value() override { return 2; }
	int derived_value;
};

Derived global_derived;
SimpleDerived global_simple;
int (Derived::*global_pointer)() = &Derived::right;

namespace inner {
SimpleDerived nested_simple;
}

int main() {
	global_derived.left_value = 3;
	global_derived.right_value = 4;
	int (Derived::*secondary)() = &Derived::right;
	if ((global_derived.*secondary)() != 20) {
		return 1;
	}
	if ((global_derived.*global_pointer)() != 20) {
		return 2;
	}
	int (Right::*secondary_base)() = &Right::right;
	if ((global_derived.*secondary_base)() != 20) {
		return 3;
	}
	if (global_derived.left_value != 3 || global_derived.right_value != 4) {
		return 4;
	}

	int (SimpleDerived::*simple)() = &SimpleDerived::value;
	if ((global_simple.*simple)() != 2) {
		return 5;
	}
	if ((inner::nested_simple.*simple)() != 2) {
		return 8;
	}
	global_simple.simple_value = 7;
	global_simple.derived_value = 8;
	if (global_simple.simple_value != 7 || global_simple.derived_value != 8) {
		return 6;
	}

	// A data-member pointer on a global object remains a control.
	int Left::*left_data = &Left::left_value;
	global_derived.*left_data = 9;
	if (global_derived.left_value != 9) {
		return 7;
	}
	return 0;
}
