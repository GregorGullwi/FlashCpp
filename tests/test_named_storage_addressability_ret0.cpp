// Semantic expression results publish addressability for qualified globals and
// static data members, which now share one lowering path for loads, stores, and
// reference binding. A direct store to a namespace-qualified object previously
// had no lowering and left the value unchanged; check it before any reference
// store can write the same value. Unqualified globals and function-local statics
// still use the backend designator path. Object pointers and pointers-to-members
// are unchanged controls.

namespace Store {
int scalar = 11;
long long wide = 22;
}

struct Holder {
	static int count;
	static short small;
	int data;
	int other;
};

int Holder::count = 33;
short Holder::small = 44;

int readQualified() {
	return Store::scalar + static_cast<int>(Store::wide);
}

void writeQualified() {
	Store::scalar = 15;
	Store::wide = 25;
}

int staticLocal() {
	static int counter = 55;
	static long long wide_counter = 66;
	++counter;
	wide_counter += 2;
	return counter + static_cast<int>(wide_counter);
}

int main() {
	if (readQualified() != 33) {
		return 1;
	}
	writeQualified();
	if (Store::scalar != 15 || Store::wide != 25) {
		return 2;
	}
	int& scalar_ref = Store::scalar;
	scalar_ref = 15;
	long long& wide_ref = Store::wide;
	wide_ref = 25;
	int& qualified_ref = Store::scalar;
	qualified_ref = 17;
	if (Store::scalar != 17 || qualified_ref != 17) {
		return 3;
	}

	Holder::count = 35;
	Holder::small = 46;
	if (Holder::count != 35 || Holder::small != 46) {
		return 4;
	}
	int& member_ref = Holder::count;
	member_ref = 37;
	if (Holder::count != 37 || member_ref != 37) {
		return 5;
	}
	short& small_ref = Holder::small;
	small_ref = 48;
	if (Holder::small != 48) {
		return 6;
	}

	if (staticLocal() != 124) {
		return 7;
	}
	if (staticLocal() != 127) {
		return 8;
	}

	int* global_pointer = &Store::scalar;
	*global_pointer = 19;
	if (Store::scalar != 19 || global_pointer != &Store::scalar) {
		return 9;
	}
	int Holder::*member_pointer = &Holder::data;
	Holder object{7, 9};
	object.*member_pointer = 8;
	if (object.data != 8 || object.other != 9) {
		return 10;
	}
	return 0;
}
