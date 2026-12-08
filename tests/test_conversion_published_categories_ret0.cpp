// Characterization guard: this passed on the unmodified compiler, so it pins
// observable behavior rather than exposing a pre-existing failure. The lvalue,
// xvalue, and prvalue arguments below reach by-value conversions, mixed-width
// overload ranking, array/pointer decay, and reference binding through the
// conversion planning tails; every result must keep the same overload selection
// after the legacy type-marker bridge is removed.

static int promoted(int) {
	return 1;
}

static int promoted(long long) {
	return 2;
}

static int mutableRef(char&) {
	return 4;
}

static int constRef(const char&) {
	return 5;
}

static int rvalueRef(char&&) {
	return 6;
}

static int decayed(const int*) {
	return 8;
}

static int decayed(const void*) {
	return 16;
}

static int constWideRef(const long long&) {
	return 32;
}

static int wideRvalueRef(long long&&) {
	return 64;
}

int main() {
	char narrow = 1;
	short middle = 2;
	long long wide = 3;
	int elements[2] = {1, 2};
	int* pointer = elements;
	int result = 0;
	if (promoted(narrow) != 1) {
		result |= 1;
	}
	if (promoted(static_cast<short&&>(middle)) != 1) {
		result |= 2;
	}
	if (promoted(static_cast<long long>(wide)) != 2) {
		result |= 4;
	}
	if (mutableRef(narrow) != 4) {
		result |= 8;
	}
	if (rvalueRef(static_cast<char&&>(narrow)) != 6) {
		result |= 16;
	}
	if (constRef(static_cast<char>(narrow)) != 5) {
		result |= 32;
	}
	if (decayed(elements) != 8) {
		result |= 64;
	}
	if (decayed(pointer) != 8) {
		result |= 128;
	}
	if (constWideRef(wide) != 32) {
		result |= 256;
	}
	if (wideRvalueRef(static_cast<long long&&>(wide)) != 64) {
		result |= 512;
	}
	return result;
}
