// Boundary 4: reference initialization must consult the semantic value
// category of its initializer instead of the lowered temp's category metadata.
// Each of these initializers is an lvalue and must name its original storage.
int global_value = 4;

int& getGlobalRef() {
	return global_value;
}

struct Holder {
	static int value;
};

int Holder::value = 6;

int main() {
	int& from_call = getGlobalRef();
	from_call = 8;
	if (global_value != 8) {
		return 1;
	}

	int& from_static = Holder::value;
	from_static = 10;
	if (Holder::value != 10) {
		return 2;
	}

	int local = 12;
	int& from_conditional = (global_value > 0 ? local : global_value);
	from_conditional = 14;
	if (local != 14) {
		return 3;
	}
	return 0;
}
