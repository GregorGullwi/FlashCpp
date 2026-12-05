// Boundary 4: the semantic expression result must carry the value category of
// identifiers and literals. Every named storage form stays an lvalue for
// reference binding and overload selection, while a literal stays a prvalue.
int global_value = 7;

struct Holder {
	static int shared;
	int instance;
};

int Holder::shared = 11;

int select(int&) { return 1; }
int select(const int&) { return 2; }
int select(int&&) { return 3; }

int main() {
	static int local_static = 13;
	int local = 17;
	Holder holder;
	holder.instance = 19;

	int& global_ref = global_value;
	int& shared_ref = Holder::shared;
	int& static_ref = local_static;
	int& member_ref = holder.instance;

	if (global_ref != 7) {
		return 1;
	}
	if (shared_ref != 11) {
		return 2;
	}
	if (static_ref != 13) {
		return 3;
	}
	if (member_ref != 19) {
		return 4;
	}
	if (select(global_value) != 1) {
		return 5;
	}
	if (select(Holder::shared) != 1) {
		return 6;
	}
	if (select(local_static) != 1) {
		return 7;
	}
	if (select(holder.instance) != 1) {
		return 8;
	}
	if (select(local) != 1) {
		return 9;
	}
	if (select(23) != 3) {
		return 10;
	}
	const int& literal_ref = 23;
	if (literal_ref != 23) {
		return 11;
	}
	return 0;
}
