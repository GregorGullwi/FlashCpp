// [except.throw]/2 adjusts an array throw operand to a pointer to its first
// element, and [except.handle]/2 adjusts an array handler parameter the same
// way. Neither path copy-initializes a class object, so a deleted copy
// constructor on the element type must not be diagnosed.
//
// This is a compile-only regression: sema must accept these forms. Array throw
// codegen still references the element copy constructor (a separate gap), so it
// is not linked here.
struct NoCopy {
	NoCopy() {}
	NoCopy(const NoCopy&) = delete;
	NoCopy& operator=(const NoCopy&) = delete;
	int value = 0;
};

void throw_array_operand() {
	NoCopy values[2];
	try {
		throw values;
	} catch (const NoCopy* pointer) {
		(void)pointer;
	}
}

void throw_reference_to_array_operand() {
	NoCopy values[2];
	NoCopy (&reference)[2] = values;
	try {
		throw reference;
	} catch (NoCopy* pointer) {
		(void)pointer;
	}
}

void catch_array_parameter() {
	try {
		throw static_cast<NoCopy*>(nullptr);
	} catch (NoCopy caught[2]) {
		(void)caught;
	}
}
