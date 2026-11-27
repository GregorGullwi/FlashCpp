// Address-of a virtual member function lowers to a dispatch descriptor that
// carries the declaring class's vtable slot instead of the function's code
// address. A call through the pointer must dispatch through the object's vtable
// on the declaring-class subobject, so an override answers even though the
// pointer was formed from the base member.

struct Base {
	long long value;
	virtual int read() {
		return 1;
	}
	virtual int other() {
		return 2;
	}
};

struct Derived : Base {
	int read() override {
		return static_cast<int>(value) + 2;
	}
};

int main() {
	Base base{};
	base.value = 5;
	int (Base::*read)() = &Base::read;
	if ((base.*read)() != 1) {
		return 1;
	}
	Derived derived{};
	derived.value = 40;
	if ((derived.*read)() != 42) {
		return 2;
	}
	Base& base_reference = derived;
	if ((base_reference.*read)() != 42) {
		return 3;
	}
	Base* base_pointer = &derived;
	if ((base_pointer->*read)() != 42) {
		return 4;
	}
	int (Base::*other)() = &Base::other;
	if ((derived.*other)() != 2) {
		return 5;
	}
	if (read == other) {
		return 6;
	}
	read = other;
	if ((derived.*read)() != 2) {
		return 7;
	}
	int (Base::*empty)() = nullptr;
	if (empty != nullptr) {
		return 8;
	}
	if (read == empty) {
		return 9;
	}
	return 0;
}
