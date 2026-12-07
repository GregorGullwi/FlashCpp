// This pins behavior across the move to a published source value category: the
// misclassification was latent in the result arena, so the source-level test
// also passes on the parent compiler. A temporary setSlot probe (removed before
// commit) showed LValue -> PRValue rewrites on the widening calls. The structural
// change is that SemanticExprInfo now carries a separate source category.
// Boundary 4: widening an ordinary lvalue argument must not turn the source
// expression into a prvalue for category consumers; literals and xvalues keep
// their own categories. Mixed native widths and member access cover storage.
using FnPtr = int (*)(int);

short small_value = 3;
long wide_value = 5;
int medium_value = 7;

int widen(long value) {
	return static_cast<int>(value) + 1;
}

int& asLref(int& value) {
	return value;
}

long&& asRref(long&& value) {
	return static_cast<long&&>(value);
}

int pick(long&) { return 1; }
int pick(const long&) { return 2; }
int pick(long&&) { return 3; }

struct Mixed {
	long wide;
	short small;
};

Mixed mixed{11, 13};

template <class T> int category(T&&) {
	if (__is_same(T, short&)) {
		return 1;
	}
	if (__is_same(T, long&)) {
		return 2;
	}
	if (__is_same(T, int&)) {
		return 3;
	}
	if (__is_same(T, short)) {
		return 4;
	}
	if (__is_same(T, long)) {
		return 5;
	}
	if (__is_same(T, int)) {
		return 6;
	}
	if (__is_same(T, FnPtr)) {
		return 7;
	}
	return 9;
}

int free_function(int value) {
	return value;
}

int main() {
	// decltype reads the expression's own category for every named storage form.
	static_assert(__is_same(decltype((small_value)), short&));
	static_assert(__is_same(decltype((wide_value)), long&));
	static_assert(__is_same(decltype((mixed.wide)), long&));
	static_assert(__is_same(decltype((21)), int));
	static_assert(__is_same(decltype((static_cast<long&&>(wide_value))), long&&));

	// Widening lvalues of three native widths as by-value call arguments leaves
	// the converted slot a prvalue, but the source expressions stay lvalues.
	if (widen(small_value) != 4) {
		return 1;
	}
	if (widen(medium_value) != 8) {
		return 2;
	}
	if (category(small_value) != 1) {
		return 3;
	}
	if (category(wide_value) != 2) {
		return 4;
	}
	if (category(mixed.small) != 1) {
		return 5;
	}
	if (category(mixed.wide) != 2) {
		return 6;
	}

	// Controls: genuine prvalues, xvalues, and function decay keep their categories.
	if (category(42) != 6) {
		return 7;
	}
	if (category(static_cast<long&&>(wide_value)) != 5) {
		return 8;
	}
	if (category(asLref(medium_value)) != 3) {
		return 9;
	}
	if (category(asRref(static_cast<long&&>(wide_value))) != 5) {
		return 10;
	}
	if (category(free_function) != 7) {
		return 11;
	}
	if (pick(wide_value) != 1) {
		return 12;
	}
	if (pick(mixed.wide) != 1) {
		return 13;
	}
	if (pick(static_cast<long&&>(wide_value)) != 3) {
		return 14;
	}
	return 0;
}
