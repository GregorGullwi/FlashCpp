// A namespace-scope object of a class derived from a polymorphic base must
// dispatch through its own vtable, exactly like an automatic object.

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

Derived global_derived;
Sibling global_sibling;
Deeper global_deeper;
Base global_base;

static int callReference(Base& object) {
	return object.value();
}

static int callPointer(Base* object) {
	return object->value();
}

int main() {
	Base& base_reference = global_base;
	if (base_reference.value() != 1) {
		return 1;
	}
	Base& derived_reference = global_derived;
	if (derived_reference.value() != 2) {
		return 2;
	}
	if (derived_reference.extra() != 20) {
		return 10;
	}
	Base* derived_pointer = &global_derived;
	if (derived_pointer->value() != 2) {
		return 3;
	}
	if (callReference(global_derived) != 2) {
		return 4;
	}
	if (callPointer(&global_derived) != 2) {
		return 5;
	}
	Base& sibling_reference = global_sibling;
	if (sibling_reference.value() != 3) {
		return 6;
	}
	if (sibling_reference.extra() != 30) {
		return 11;
	}
	Base& deeper_reference = global_deeper;
	if (deeper_reference.value() != 4) {
		return 12;
	}
	if (deeper_reference.extra() != 20) {
		return 13;
	}
	if (callPointer(&global_sibling) != 3) {
		return 7;
	}
	global_derived.base_value = 7;
	global_derived.derived_value = 8;
	if (global_derived.base_value != 7 || global_derived.derived_value != 8) {
		return 8;
	}
	Derived local_derived;
	Base& local_reference = local_derived;
	if (local_reference.value() != 2) {
		return 9;
	}
	return 0;
}
