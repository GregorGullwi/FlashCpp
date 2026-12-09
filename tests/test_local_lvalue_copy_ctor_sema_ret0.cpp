// Ordinary lvalue local copy-initialization must publish the selected copy
// constructor as a semantic fact. The counters and field changes make a raw
// object copy distinguishable from the user-provided copy constructor, and a
// move constructor would change different fields. Assignment and comma results
// are lvalues too, so they must select the same copy constructor as a named
// lvalue. Mixed scalar widths and a nested struct keep offsets observable.
int copy_calls = 0;
int move_calls = 0;

struct Part {
	short tag;
	long long weight;
};

struct Tracked {
	int value;
	char small;
	long long wide;
	Part part;

	Tracked(int v) : value(v), small(0), wide(0), part{0, 0} {}
	Tracked(const Tracked& other) : value(other.value), small(other.small), wide(other.wide), part(other.part) {
		copy_calls += 1;
		value += 10;
		small = 1;
		part.tag = 2;
	}
	Tracked(Tracked&& other) : value(other.value), small(other.small), wide(other.wide), part(other.part) {
		move_calls += 1;
		other.value = -7;
		other.part.tag = -9;
		value += 100;
		wide += 3;
		part.tag = 4;
	}
	// A user-declared move constructor deletes the implicit copy assignment
	// ([class.copy.assign]/2), so declare one explicitly.
	Tracked& operator=(const Tracked& other) {
		value = other.value;
		small = other.small;
		wide = other.wide;
		part = other.part;
		return *this;
	}
};

// Wrapper relies on the implicit move constructor. Selecting it for an xvalue
// is what the published semantic authority fixes; the marker path misses it.
struct Wrapper {
	Tracked tracked;

	Wrapper(int v) : tracked(v) {}
};

int main() {
	Tracked source(5);
	source.wide = 2;
	source.part.weight = 11;

	Tracked copied = source;
	if (copy_calls != 1 || move_calls != 0) {
		return 1;
	}
	if (copied.value != 15 || copied.small != 1 || copied.wide != 2 || copied.part.tag != 2 || copied.part.weight != 11) {
		return 2;
	}
	if (source.value != 5 || source.part.tag != 0) {
		return 3;
	}

	Tracked assign_target(1);
	Tracked from_assign = (assign_target = source);
	if (copy_calls != 2 || move_calls != 0) {
		return 4;
	}
	if (from_assign.value != 15 || from_assign.small != 1 || from_assign.part.tag != 2 || from_assign.wide != 2) {
		return 5;
	}

	Tracked from_comma = (0, source);
	if (copy_calls != 3 || move_calls != 0) {
		return 6;
	}
	if (from_comma.value != 15 || from_comma.small != 1 || from_comma.part.tag != 2 || from_comma.part.weight != 11) {
		return 7;
	}

	Tracked move_source(3);
	Tracked moved = static_cast<Tracked&&>(move_source);
	if (move_calls != 1 || copy_calls != 3) {
		return 8;
	}
	if (moved.value != 103 || moved.wide != 3 || moved.part.tag != 4 || move_source.value != -7) {
		return 9;
	}

	const int copies_before_implicit_move = copy_calls;
	const int moves_before_implicit_move = move_calls;
	Wrapper wrapper_source(1);
	Wrapper wrapper_moved = static_cast<Wrapper&&>(wrapper_source);
	if (move_calls != moves_before_implicit_move + 1 || copy_calls != copies_before_implicit_move) {
		return 10;
	}
	if (wrapper_moved.tracked.value != 101 || wrapper_moved.tracked.part.tag != 4) {
		return 11;
	}

	return 0;
}
