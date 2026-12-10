// Same-type selection must not depend on declaration order. The two shapes
// reverse their nested/template/scalar-width member order and declare their
// copy, move and forwarding constructors in opposite relative orders. A
// mutable lvalue must pick the forwarding template in both; an xvalue must
// still pick the ordinary move, and a const lvalue the ordinary copy.
int copy_calls = 0;
int move_calls = 0;
int template_calls = 0;

struct NestedWide {
	short tag;
	long long weight;
	NestedWide(short t, long long w) : tag(t), weight(w) {}
	NestedWide(const NestedWide& other) : tag(other.tag), weight(other.weight) {}
	NestedWide(NestedWide&& other) : tag(static_cast<short>(other.tag + 1)), weight(other.weight + 2) {}
};

template<typename T>
struct Box {
	T value;
	char marker;
	Box(T v) : value(v), marker(0) {}
	Box(const Box& other) : value(other.value), marker(1) { copy_calls += 1; }
	Box(Box&& other) : value(static_cast<T&&>(other.value)), marker(2) { move_calls += 1; }
};

struct LateShape {
	NestedWide nested;
	Box<short> box;
	int route;
	LateShape(short t, long long w, short v) : nested(t, w), box(v), route(0) {}
	template<typename U> LateShape(U&& other) : nested(static_cast<short>(0), 0LL), box(static_cast<short>(0)), route(3) { (void)other; template_calls += 1; }
	LateShape(LateShape&& other) : nested(static_cast<NestedWide&&>(other.nested)), box(static_cast<Box<short>&&>(other.box)), route(2) { move_calls += 1; }
	LateShape(const LateShape& other) : nested(other.nested), box(other.box), route(1) { copy_calls += 1; }
};

struct EarlyShape {
	Box<long long> box;
	NestedWide nested;
	int route;
	EarlyShape(short t, long long w, long long v) : box(v), nested(t, w), route(0) {}
	EarlyShape(const EarlyShape& other) : box(other.box), nested(other.nested), route(1) { copy_calls += 1; }
	EarlyShape(EarlyShape&& other) : box(static_cast<Box<long long>&&>(other.box)), nested(static_cast<NestedWide&&>(other.nested)), route(2) { move_calls += 1; }
	template<typename U> EarlyShape(U&& other) : box(0LL), nested(static_cast<short>(0), 0LL), route(3) { (void)other; template_calls += 1; }
};

int main() {
	LateShape late(static_cast<short>(3), 17LL, static_cast<short>(9));
	LateShape late_template = late;
	if (late_template.route != 3 || template_calls != 1) {
		return 1;
	}

	int moves_before = move_calls;
	LateShape late_moved = static_cast<LateShape&&>(late);
	if (late_moved.route != 2 || late_moved.nested.tag != 4 || late_moved.nested.weight != 19 || late_moved.box.marker != 2 ||
		move_calls != moves_before + 2) {
		return 2;
	}

	int copies_before = copy_calls;
	const LateShape const_late(static_cast<short>(5), 23LL, static_cast<short>(11));
	LateShape late_copy = const_late;
	if (late_copy.route != 1 || late_copy.nested.tag != 5 || late_copy.nested.weight != 23 || late_copy.box.value != 11 ||
		copy_calls != copies_before + 2) {
		return 3;
	}

	EarlyShape early(static_cast<short>(6), 31LL, 44LL);
	EarlyShape early_template = early;
	if (early_template.route != 3 || template_calls != 2) {
		return 4;
	}

	moves_before = move_calls;
	EarlyShape early_moved = static_cast<EarlyShape&&>(early);
	if (early_moved.route != 2 || early_moved.box.value != 44 || early_moved.box.marker != 2 || early_moved.nested.tag != 7 ||
		move_calls != moves_before + 2) {
		return 5;
	}

	copies_before = copy_calls;
	EarlyShape early_copy = static_cast<const EarlyShape&>(early);
	return early_copy.route == 1 && early_copy.box.value == 44 && early_copy.nested.weight == 31 && copy_calls == copies_before + 2 ? 0 : 6;
}
