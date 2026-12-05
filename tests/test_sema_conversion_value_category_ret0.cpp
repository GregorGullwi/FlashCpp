// Boundary 4: call conversion planning must take the source value category
// from semantic analysis, so lvalues keep reference binding and prvalues take
// by-value conversions even when the argument type carries a legacy marker.
int global_value = 5;

enum OldEnum { OldValue };

int pick(int&) { return 1; }
int pick(const int&) { return 2; }
int pick(int&&) { return 3; }

int takeEnum(OldEnum) { return 1; }

int main() {
	if (pick(global_value) != 1) {
		return 1;
	}
	if (pick(23) != 3) {
		return 2;
	}
	if (takeEnum(OldValue) != 1) {
		return 3;
	}
	const int local = 7;
	if (pick(local) != 2) {
		return 4;
	}
	return 0;
}
