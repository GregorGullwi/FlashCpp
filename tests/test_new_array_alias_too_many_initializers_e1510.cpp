// An array-alias new-expression cannot initialize more alias elements than the
// outer bound supplies. The extra braced clause has no element to initialize and
// must be reported with the shared TooManyInitializers owner.

struct Value {
	int data;

	Value() : data(0) {}
	Value(int value) : data(value) {}
};

using Values = Value[4];

int main() {
	Values* values = new Values[1]{ {}, {} };
	delete[] values;
	return 0;
}
