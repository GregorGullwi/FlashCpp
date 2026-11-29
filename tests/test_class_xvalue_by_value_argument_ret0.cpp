template <class T>
struct Base {
	T value;
};

struct Derived : Base<short> {
	long long tag;
};

static bool hasValues(Derived value) {
	const bool matches = value.value == 6 && value.tag == 36;
	value.tag = 0;
	return matches;
}

struct Large {
	long long values[3];
};

static bool hasLargeValues(Large value, int sentinel) {
	return value.values[0] == 3 && value.values[1] == 5 && value.values[2] == 7 && sentinel == 11;
}

#if defined(__ELF__)
struct Tiny {
	unsigned char x;
	unsigned char y;
	unsigned char z;
};

static bool hasTinyValues(Tiny value) {
	return value.x == 3 && value.y == 5 && value.z == 7;
}
#endif

int main() {
	Derived source;
	source.value = 6;
	source.tag = 36;
	Derived moved = static_cast<Derived&&>(source);
	if (!hasValues(moved)) {
		return 1;
	}
	if (!hasValues(static_cast<Derived&&>(source))) {
		return 2;
	}
	bool (*indirect)(Derived) = &hasValues;
	if (!indirect(static_cast<Derived&&>(source)) || source.tag != 36) {
		return 3;
	}
	Large large{{3, 5, 7}};
	if (!hasLargeValues(static_cast<Large&&>(large), 11)) {
		return 4;
	}
#if defined(__ELF__)
	Tiny tiny{3, 5, 7};
	if (!hasTinyValues(static_cast<Tiny&&>(tiny))) {
		return 5;
	}
#endif
	return 0;
}
