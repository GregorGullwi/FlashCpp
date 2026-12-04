// A same-class xvalue passed to a by-value parameter must be copy-initialized
// through Payload(Payload&&): the constructor's changes to both objects have to
// survive into read() and back to the caller.  A local copy-initialization from
// an lvalue is the control that exercises the copy constructor.
struct Part {
	short tag;
	long long weight;
};

int move_calls = 0;
int copy_calls = 0;

struct Payload {
	int value;
	char small;
	long long wide;
	Part part;

	Payload(int v) : value(v), small(0), wide(0), part{0, 0} {}
	Payload(const Payload& other) : value(other.value), small(other.small), wide(other.wide), part(other.part) {
		copy_calls += 1;
		value += 10;
		small = 1;
	}
	Payload(Payload&& other) : value(other.value), small(other.small), wide(other.wide), part(other.part) {
		move_calls += 1;
		other.value = -7;
		value += 100;
		wide += other.wide + 3;
		part.tag = 4;
	}
};

int read(Payload p) {
	return p.value + p.small + static_cast<int>(p.wide) + p.part.tag;
}

int main() {
	Payload source(5);
	Payload copy = source;
	if (copy_calls != 1 || copy.value != 15 || source.value != 5)
		return 1;

	int copied_via_call = read(source);
	if (copy_calls != 2 || copied_via_call != 16 || source.value != 5)
		return 5;

	Payload moved_from(5);
	int result = read(static_cast<Payload&&>(moved_from));
	if (move_calls != 1)
		return 2;
	if (result != 112)
		return 3;
	if (moved_from.value != -7)
		return 4;

	return 0;
}
