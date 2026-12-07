// Unqualified namespace globals and function-local statics must lower their
// address through published semantic addressability instead of a backend name
// designator. This pins reference declaration, reference member store, and
// reference return across char/short/long long, plus an unchanged local
// reference control. No standard library headers are used so the regression
// tests only the language mechanism.

namespace Scoped {
char narrow = 11;
long long wide = 22;

int unqualifiedReferences() {
	char& narrow_ref = narrow;
	long long& wide_ref = wide;
	narrow_ref = 12;
	wide_ref = 23;
	return narrow == 12 && wide == 23 ? 0 : 1;
}
}

char global_narrow = 31;
short global_middle = 42;
long long global_wide = 53;

struct Refs {
	char& narrow = global_narrow;
	short& middle = global_middle;
	long long& wide = global_wide;
};

char& returnGlobalNarrow() {
	return global_narrow;
}

short& returnGlobalMiddle() {
	return global_middle;
}

long long& returnGlobalWide() {
	return global_wide;
}

int localReferenceControl() {
	int local = 7;
	int& reference = local;
	reference = 9;
	return local == 9 ? 0 : 1;
}

int staticLocalReferences() {
	static char static_narrow = 61;
	static short static_middle = 72;
	static long long static_wide = 83;
	char& narrow_ref = static_narrow;
	short& middle_ref = static_middle;
	long long& wide_ref = static_wide;
	narrow_ref = 62;
	middle_ref = 73;
	wide_ref = 84;
	if (static_narrow != 62 || static_middle != 73 || static_wide != 84) {
		return 1;
	}
	// A reference member store sourced from each function-local static.
	Refs refs;
	refs.narrow = static_narrow;
	refs.middle = static_middle;
	refs.wide = static_wide;
	return global_narrow == 62 && global_middle == 73 && global_wide == 84 ? 0 : 2;
}

int main() {
	char& narrow_ref = global_narrow;
	short& middle_ref = global_middle;
	long long& wide_ref = global_wide;
	narrow_ref = 32;
	middle_ref = 43;
	wide_ref = 54;
	if (global_narrow != 32 || global_middle != 43 || global_wide != 54) {
		return 1;
	}

	// Reference member stores bound to each unqualified global.
	Refs refs;
	refs.narrow = 33;
	refs.middle = 44;
	refs.wide = 55;
	if (global_narrow != 33 || global_middle != 44 || global_wide != 55) {
		return 2;
	}

	// Reference returns to each unqualified global.
	returnGlobalNarrow() = 34;
	returnGlobalMiddle() = 45;
	returnGlobalWide() = 56;
	if (global_narrow != 34 || global_middle != 45 || global_wide != 56) {
		return 3;
	}

	if (staticLocalReferences() != 0) {
		return 4;
	}
	if (Scoped::unqualifiedReferences() != 0) {
		return 5;
	}
	return localReferenceControl();
}
