// Only the integer literal zero and nullptr can enter the pointer overload.
// A named zero and a floating value select the ellipsis overload.
int select(int*) { return 1; }
int select(...) { return 2; }

int select_double(double*) { return 1; }
int select_double(...) { return 2; }

// The pointer overload has 97 levels, one more than the named argument.
int select_deep(int*************************************************************************************************) { return 1; }
int select_deep(...) { return 2; }

int main() {
	int zero = 0;
	double value = 0.0;
	int************************************************************************************************ deep = nullptr;
	return select(0) == 1 && select(nullptr) == 1 && select(zero) == 2 &&
		select_double(value) == 2 && select_deep(zero) == 2 &&
		select_deep(deep) == 2 && select_deep(&deep) == 1 ? 0 : 1;
}
