// This pins behavior across the move of same-type constructor selection from a
// const void* side table to the ExprId result arena: both implementations select
// the same constructors, so this is a characterization guard rather than a test
// that fails on the parent. The structural removal is guarded by
// tests/architecture/check_const_void_key_tables.py.
// Same-class copy/move selection for lvalues and xvalues must stay a semantic
// fact when it reaches new-expressions, member initializers, locals, and
// namespace-scope objects. A prvalue initializer must still be elided without
// adding a redundant copy. Mixed scalar widths make an accidental raw store
// observable through padding-sensitive fields.
struct Part {
	short tag;
	long long weight;
};

int copy_calls = 0;
int move_calls = 0;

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

struct Holder {
	Payload member;

	Holder(Payload& source) : member(source) {}
	Holder(Payload&& source) : member(static_cast<Payload&&>(source)) {}
};

// Class-template instantiation with mixed native widths and a nested struct:
// copy/move must be recorded on the initializer expression, just like Payload.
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

Payload global_source(2);

Payload fromNamespaceScope() {
	return global_source;
}

int main() {
	Payload source(5);
	source.wide = 2;
	source.part.weight = 11;
	Payload copied = source;
	if (copy_calls != 1 || copied.value != 15 || copied.small != 1 || copied.wide != 2 || copied.part.tag != 2 || copied.part.weight != 11) {
		return 1;
	}

	Payload move_source(3);
	Payload moved = static_cast<Payload&&>(move_source);
	if (move_calls != 1 || moved.value != 103 || moved.wide != 3 || moved.part.tag != 4 || move_source.value != -7) {
		return 2;
	}

	Payload* heap_copy = new Payload(source);
	if (copy_calls != 2 || heap_copy->value != 15 || heap_copy->part.tag != 2) {
		return 3;
	}
	delete heap_copy;

	Payload* heap_move = new Payload(static_cast<Payload&&>(move_source));
	if (move_calls != 2 || heap_move->value != 93 || heap_move->part.tag != 4) {
		return 4;
	}
	delete heap_move;

	Holder from_lvalue(source);
	if (copy_calls != 3 || from_lvalue.member.value != 15 || from_lvalue.member.small != 1) {
		return 5;
	}

	Payload another_source(8);
	Holder from_xvalue(static_cast<Payload&&>(another_source));
	if (move_calls != 3 || from_xvalue.member.value != 108 || from_xvalue.member.part.tag != 4) {
		return 6;
	}

	Payload from_global = fromNamespaceScope();
	if (copy_calls != 4 || from_global.value != 12 || from_global.part.tag != 2) {
		return 7;
	}

	Payload elided = Payload(20);
	if (copy_calls != 4 || move_calls != 3 || elided.value != 20) {
		return 8;
	}

	Box<short> box_source(7);
	Box<short> box_copy = box_source;
	if (copy_calls != 5 || box_copy.value != 7 || box_copy.marker != 1 || box_source.marker != 0) {
		return 9;
	}

	Box<long long> box_move_source(9);
	Box<long long> box_move = static_cast<Box<long long>&&>(box_move_source);
	if (move_calls != 4 || box_move.value != 9 || box_move.marker != 2 || box_move_source.marker != 3) {
		return 10;
	}

	Part nested_part{3, 44};
	Box<Part> nested_source(nested_part);
	Box<Part> nested_copy = nested_source;
	if (copy_calls != 6 || nested_copy.value.tag != 3 || nested_copy.value.weight != 44 || nested_copy.marker != 1) {
		return 11;
	}

	return 0;
}
