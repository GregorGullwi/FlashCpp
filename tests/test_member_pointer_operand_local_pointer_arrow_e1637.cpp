// The arrow form has the same right-operand requirement. A local plain pointer
// is not a pointer-to-member and must be rejected by sema.

struct S {
	int value;
};

int main() {
	S object{};
	S* pointer = &object;
	int value = 0;
	int* operand = &value;
	return pointer->*operand;
}
