// Copying namespace-scope objects by value must read from the global storage,
// including register-class, SSE-class, and memory-class aggregates.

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

struct Mixed {
	double real;
	int C::* pointer;
};

struct Large {
	long long first;
	long long second;
	long long third;
	int C::* pointer;
};

Derived global_derived;
Mixed global_mixed;
Large global_large;

int main() {
	C object{1, 2};
	global_derived.inherited_pointer = &C::first;
	global_derived.direct_pointer = &C::second;
	global_derived.inherited_value = 3;
	global_derived.direct_value = 4;
	Derived derived_copy = global_derived;
	if (object.*derived_copy.inherited_pointer != 1) {
		return 1;
	}
	if (object.*derived_copy.direct_pointer != 2) {
		return 2;
	}
	if (derived_copy.inherited_value != 3 || derived_copy.direct_value != 4) {
		return 3;
	}

	global_mixed.real = 1.5;
	global_mixed.pointer = &C::second;
	Mixed mixed_copy = global_mixed;
	if (mixed_copy.real != 1.5) {
		return 4;
	}
	if (object.*mixed_copy.pointer != 2) {
		return 5;
	}

	global_large.first = 11;
	global_large.second = 12;
	global_large.third = 13;
	global_large.pointer = &C::first;
	Large large_copy = global_large;
	if (large_copy.first != 11 || large_copy.second != 12 || large_copy.third != 13) {
		return 6;
	}
	if (object.*large_copy.pointer != 1) {
		return 7;
	}
	return 0;
}
