// Local copy-initialization from an xvalue must call the user-defined move
// constructor, not copy the source's bytes. The constructor's changes to both
// objects must be visible at runtime. An lvalue initializer is the control for
// the copy constructor path. Mixed native widths and a nested struct cover
// members whose offsets depend on more than one scalar size.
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
		part.tag = 2;
	}
	Payload(Payload&& other) : value(other.value), small(other.small), wide(other.wide), part(other.part) {
		move_calls += 1;
		other.value = -7;
		other.part.tag = -9;
		value += 100;
		wide += 3;
		part.tag = 4;
	}
};

template<typename T> int movedValue(T& source) {
	T local = static_cast<T&&>(source);
	return local.value + static_cast<int>(local.wide) + local.part.tag + local.small;
}

template<typename T>
struct Box {
	T value;
	char marker;

	Box(T v) : value(v), marker(0) {}
	Box(const Box& other) : value(other.value), marker(1) {
		copy_calls += 1;
	}
	Box(Box&& other) : value(other.value), marker(2) {
		move_calls += 1;
		other.marker = 3;
	}
};

int main() {
	Payload source(5);
	source.wide = 2;
	source.part.weight = 11;

	Payload local = static_cast<Payload&&>(source);
	if (move_calls != 1) {
		return 1;
	}
	if (local.value != 105 || local.small != 0 || local.wide != 5) {
		return 2;
	}
	if (local.part.tag != 4 || local.part.weight != 11) {
		return 3;
	}
	if (source.value != -7 || source.part.tag != -9) {
		return 4;
	}

	Payload copy_source(1);
	Payload copied = copy_source;
	if (copy_calls != 1 || copied.value != 11 || copied.small != 1 || copied.part.tag != 2) {
		return 5;
	}
	if (copy_source.value != 1 || move_calls != 1) {
		return 6;
	}

	Payload template_source(3);
	template_source.wide = 4;
	if (movedValue(template_source) != 3 + 100 + 7 + 4) {
		return 7;
	}
	if (move_calls != 2 || template_source.value != -7) {
		return 8;
	}

	Box<long long> wide_source(12);
	Box<long long> wide_moved = static_cast<Box<long long>&&>(wide_source);
	if (move_calls != 3 || wide_moved.value != 12 || wide_moved.marker != 2 || wide_source.marker != 3) {
		return 9;
	}

	Box<char> char_source('z');
	Box<char> char_copy = char_source;
	if (copy_calls != 2 || char_copy.value != 'z' || char_copy.marker != 1) {
		return 10;
	}

	Box<Part> nested_source(Part{6, 77});
	Box<Part> nested_moved = static_cast<Box<Part>&&>(nested_source);
	if (move_calls != 4 || nested_moved.value.tag != 6 || nested_moved.value.weight != 77 || nested_moved.marker != 2 || nested_source.marker != 3) {
		return 11;
	}

	return 0;
}
