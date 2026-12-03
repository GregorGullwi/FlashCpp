// A member-access chain rooted at a dereferenced pointer reaches nested
// members of different native widths through a function-pointer member. The
// base dereference must keep the struct pointee from the canonical shape; a
// wrong pointee loses the owner or the member offsets.
struct Inner {
	long long wide;
	int narrow;
};

struct Outer {
	Inner inner;
	int (*callback)(int);
};

int increment(int value) { return value + 1; }
int decrement(int value) { return value - 1; }

int main() {
	Outer outer{{7000000000LL, 3}, &increment};
	Outer* pointer = &outer;
	if ((*pointer).inner.narrow != 3) {
		return 1;
	}
	if ((*pointer).inner.wide != 7000000000LL) {
		return 2;
	}
	if ((*pointer).callback(4) != 5) {
		return 3;
	}
	Outer* second = &outer;
	second->callback = &decrement;
	if ((*second).callback(4) != 3) {
		return 4;
	}
	return 42;
}
