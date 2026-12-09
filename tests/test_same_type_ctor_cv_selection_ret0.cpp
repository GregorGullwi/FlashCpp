// [over.match.ctor]/[over.ics.ref]: same-type initialization selects the
// constructor that actually binds the source value category and cv. A mutable
// lvalue must not bind to `const T&` when `T&` exists, and a const lvalue must
// never bind to `T&`. An xvalue prefers the move constructor.
struct Target {
	int value;

	Target(int v) : value(v) {}
	Target(Target& other) : value(other.value + 1) {}
	Target(const Target& other) : value(other.value + 2) {}
	Target(Target&& other) : value(other.value + 3) { other.value = -1; }
};

int main() {
	Target mutable_source(1);
	Target from_mutable = mutable_source;
	if (from_mutable.value != 2) {
		return 1;
	}

	const Target const_source(1);
	Target from_const = const_source;
	if (from_const.value != 3) {
		return 2;
	}
	if (const_source.value != 1) {
		return 3;
	}

	Target move_source(1);
	Target from_move = static_cast<Target&&>(move_source);
	if (from_move.value != 4 || move_source.value != -1) {
		return 4;
	}
	return 0;
}
