// [temp.deduct.call]: forwarding deduction must read semantic value categories
// for assignment and comma arguments, not the parser's spelling-based walk.
// Built-in assignment is an lvalue, comma keeps its RHS category, and an
// overloaded assignment keeps the category of its declared return type.
using FnPtr = int (*)(int);

namespace fwd {
template <class T> int category(T&&) {
	if (__is_same(T, long&)) {
		return 1;
	}
	if (__is_same(T, long)) {
		return 0;
	}
	if (__is_same(T, int&)) {
		return 2;
	}
	if (__is_same(T, int)) {
		return 3;
	}
	if (__is_same(T, FnPtr)) {
		return 4;
	}
	return 9;
}
}

int& lref(int& value) {
	return value;
}

int&& rref(int&& value) {
	return static_cast<int&&>(value);
}

struct Holder {
	long value;
};

int free_function(int value) {
	return value;
}

struct CrossWidth {
	long value;
	int operator=(int rhs) {
		value = rhs;
		return rhs;
	}
};

struct RefAssign {
	int value;
	int& operator=(int rhs) {
		value = rhs;
		return value;
	}
};

struct RvalueAssign {
	int value;
	int&& operator=(int rhs) {
		value = rhs;
		return static_cast<int&&>(value);
	}
};

template <class T> int dependentCategory(T& target, int rhs) {
	return fwd::category((target = rhs));
}

int main() {
	long target = 0;
	int source = 7;
	Holder holder{0};
	CrossWidth cross{0};
	RefAssign ref_assign{0};
	RvalueAssign rvalue_assign{0};

	// Built-in assignment and comma with mixed native widths.
	if (fwd::category(target) != 1) { return 1; }
	if (fwd::category((target = source)) != 1) { return 2; }
	if (fwd::category((target += source)) != 1) { return 3; }
	if (fwd::category((source, target)) != 1) { return 4; }
	if (fwd::category((source, 42)) != 3) { return 5; }

	// An overloaded assignment is not automatically an lvalue.
	if (fwd::category((cross = source)) != 3) { return 6; }
	if (fwd::category((source, cross = source)) != 3) { return 7; }

	// Controls for categories sema already published before this slice.
	if (fwd::category(static_cast<long&&>(target)) != 0) { return 8; }
	if (fwd::category(42) != 3) { return 9; }
	if (fwd::category(lref(source)) != 2) { return 10; }
	if (fwd::category(rref(static_cast<int&&>(source))) != 3) { return 11; }
	if (fwd::category(static_cast<Holder&&>(holder).value) != 0) { return 12; }
	if (fwd::category((source, lref(source))) != 2) { return 13; }
	if (fwd::category((source, rref(static_cast<int&&>(source)))) != 3) { return 14; }
	if (fwd::category(free_function) != 4) { return 15; }

	// A selected assignment operator keeps its declared return category.
	if (fwd::category((ref_assign = source)) != 2) { return 16; }
	if (fwd::category((rvalue_assign = source)) != 3) { return 17; }
	if (dependentCategory(target, source) != 1) { return 18; }
	if (dependentCategory(cross, source) != 3) { return 19; }

	target = source;
	if (target != 7) { return 20; }
	cross = source;
	return cross.value == 7 ? 0 : 21;
}
