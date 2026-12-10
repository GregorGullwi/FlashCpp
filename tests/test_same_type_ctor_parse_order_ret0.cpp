// Same-type constructor selection must not depend on declaration order: the
// two shapes below are declared in opposite relative order for the nested,
// template and scalar-width members, but must select the same kind of special
// member for lvalues and xvalues.
int copy_calls = 0;
int move_calls = 0;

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
	LateShape(short t, long long w, short v) : nested(t, w), box(v) {}
	LateShape(const LateShape& other) : nested(other.nested), box(other.box) {}
	LateShape(LateShape&& other) : nested(static_cast<NestedWide&&>(other.nested)), box(static_cast<Box<short>&&>(other.box)) {}
};

struct EarlyShape {
	Box<long long> box;
	NestedWide nested;
	EarlyShape(short t, long long w, long long v) : box(v), nested(t, w) {}
	EarlyShape(const EarlyShape& other) : box(other.box), nested(other.nested) {}
	EarlyShape(EarlyShape&& other) : box(static_cast<Box<long long>&&>(other.box)), nested(static_cast<NestedWide&&>(other.nested)) {}
};

int main() {
	LateShape late(static_cast<short>(3), 17LL, static_cast<short>(9));
	LateShape late_copy = late;
	if (late_copy.nested.tag != 3 || late_copy.nested.weight != 17 || late_copy.box.value != 9 || copy_calls != 1) {
		return 1;
	}

	LateShape late_moved = static_cast<LateShape&&>(late);
	if (late_moved.nested.tag != 4 || late_moved.nested.weight != 19 || late_moved.box.marker != 2 || move_calls != 1) {
		return 2;
	}

	EarlyShape early(static_cast<short>(6), 23LL, 44LL);
	EarlyShape early_moved = static_cast<EarlyShape&&>(early);
	if (early_moved.box.value != 44 || early_moved.box.marker != 2 || early_moved.nested.tag != 7 || move_calls != 2) {
		return 3;
	}

	EarlyShape early_copy = early;
	if (early_copy.box.value != 44 || early_copy.box.marker != 1 || early_copy.nested.weight != 23 || copy_calls != 2) {
		return 4;
	}
	return 0;
}
