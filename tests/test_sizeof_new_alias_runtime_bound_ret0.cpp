// sizeof does not evaluate its operand, so a new-expression inside it has no
// lowering-time initializer stores to bound. A runtime array bound must stay
// accepted even with brace initializers; sema must not publish initializer
// facts or diagnose the unevaluated operand.
struct Values {
	int value;

	Values(int v) : value(v) {}
};

using ValuesArray = Values[4];

int main() {
	int bound = 2;
	const unsigned long long size = sizeof(new ValuesArray[bound]{1, 2});
	return size == sizeof(ValuesArray*) ? 0 : 1;
}
