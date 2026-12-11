// [class.copy.elision]/3: returning a by-value parameter performs overload
// resolution first as if the object were an rvalue, so the move constructor is
// selected even though the named object is an lvalue. A reference parameter
// declares no object and only takes the lvalue phase.
struct MoveOnly {
	int value;
	char marker;

	MoveOnly(int v) : value(v), marker(0) {}
	MoveOnly(MoveOnly&& other) : value(other.value + 1), marker(1) { other.value = -1; }
	MoveOnly(const MoveOnly&) = delete;
};

struct CopyTracked {
	int value;
	char marker;

	CopyTracked(int v) : value(v), marker(0) {}
	CopyTracked(const CopyTracked& other) : value(other.value), marker(1) {}
	CopyTracked(CopyTracked&& other) : value(other.value), marker(2) {}
};

MoveOnly passThrough(MoveOnly parameter) {
	return parameter;
}

CopyTracked fromReference(CopyTracked& parameter) {
	return parameter;
}

int main() {
	// The argument move-constructs the parameter (3 -> 4); the return then
	// move-constructs the result from the parameter (4 -> 5).
	MoveOnly source(3);
	MoveOnly moved = passThrough(static_cast<MoveOnly&&>(source));
	if (moved.value != 5 || moved.marker != 1) {
		return 1;
	}
	CopyTracked referenced(5);
	CopyTracked copied = fromReference(referenced);
	return copied.value == 5 && copied.marker == 1 ? 0 : 2;
}
