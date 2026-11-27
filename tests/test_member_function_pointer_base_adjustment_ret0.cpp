// A member function declared in a non-primary base records the published
// base-to-derived `this` adjustment when its address is converted to a
// pointer-to-member of the derived class. The value is a runtime descriptor, so
// the call must adjust the object before entering the member. The primary and
// secondary members hold distinct values, so a missed adjustment reads the
// wrong subobject instead of only mis-typing the receiver.

struct Primary {
	int primaryValue;
	int readPrimary() {
		return primaryValue;
	}
};

struct Secondary {
	int secondaryValue;
	int readSecondary() {
		return secondaryValue + 100;
	}
};

struct Derived : Primary, Secondary {};

struct Packet {
	int (Derived::*pointer)();
	long long guard;
};

int main() {
	Derived object{};
	object.primaryValue = 7;
	object.secondaryValue = 42;
	int (Derived::*adjusted)() = &Derived::readSecondary;
	if ((object.*adjusted)() != 142) {
		return 1;
	}
	Derived* object_pointer = &object;
	if ((object_pointer->*adjusted)() != 142) {
		return 2;
	}
	int (Derived::*local)() = adjusted;
	if ((object.*local)() != 142) {
		return 3;
	}
	Packet packet{adjusted, 5};
	if ((object.*packet.pointer)() != 142) {
		return 4;
	}
	if (packet.guard != 5) {
		return 5;
	}
	// The primary base needs no adjustment and keeps its member values intact
	// through the same descriptor representation.
	int (Derived::*primary)() = &Derived::readPrimary;
	if ((object.*primary)() != 7) {
		return 6;
	}
	if (adjusted == primary) {
		return 7;
	}
	return 0;
}
