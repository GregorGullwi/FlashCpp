// Boundary 4: a qualified static data member is a named lvalue. Reference
// binding, assignment, and address-of must all name its storage, not a loaded
// temporary.
struct Holder {
	static int value;
	static double scaled;
};

int Holder::value = 5;
double Holder::scaled = 1.25;

int main() {
	int& ref = Holder::value;
	ref = 9;
	if (Holder::value != 9) {
		return 1;
	}

	int* pointer = &Holder::value;
	*pointer = 11;
	if (Holder::value != 11) {
		return 2;
	}

	double& scaled_ref = Holder::scaled;
	scaled_ref = 2.5;
	if (Holder::scaled != 2.5) {
		return 3;
	}
	return 0;
}
