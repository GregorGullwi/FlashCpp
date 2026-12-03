// An indirect member call through (*pointer) reads the pointee from the
// published canonical shape. The mix covers two native widths, struct pointers,
// a function pointer, and a member-function-pointer owner; a canonical pointee
// that loses the struct or its pointer shape breaks the call or the result.
struct Wide {
	long long big;
	int value() const { return static_cast<int>(big); }
};
struct Narrow {
	int value() const { return 3; }
};
struct Holder {
	int (*free_fn)(Wide*);
	int (Wide::*getter)() const;
};

int free_value(Wide* value) { return static_cast<int>(value->big); }
int free_other(Wide* value) { return static_cast<int>(value->big) + 1; }

int main() {
	Wide wide{7};
	Wide* wide_ptr = &wide;
	if ((*wide_ptr).value() != 7) {
		return 1;
	}
	Narrow narrow;
	Narrow* narrow_ptr = &narrow;
	if ((*narrow_ptr).value() != 3) {
		return 2;
	}
	Holder holder{&free_value, &Wide::value};
	Wide* pointers[2] = {&wide, &wide};
	if (holder.free_fn(pointers[1]) != 7) {
		return 3;
	}
	holder.free_fn = &free_other;
	if (holder.free_fn(pointers[1]) != 8) {
		return 4;
	}
	int (Wide::*getter)() const = &Wide::value;
	if ((wide.*getter)() != 7) {
		return 5;
	}
	return 42;
}
