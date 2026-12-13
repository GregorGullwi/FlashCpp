// Brace elision must not let unbraced clauses run past the alias's flat leaf
// bound. With E=4 and N=2 the ninth clause has no leaf to initialize and must
// report the shared TooManyInitializers owner at that clause.

struct Value {
	int data;

	Value() : data(0) {}
	Value(int value) : data(value) {}
};

using Values = Value[4];

int main() {
	Values* values = new Values[2]{ 1, 2, 3, 4, 5, 6, 7, 8, 9 };
	delete[] values;
	return 0;
}
