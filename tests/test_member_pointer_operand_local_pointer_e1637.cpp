// A local plain-pointer right operand is conclusively not a pointer-to-member.
// [expr.mptr.oper]/3 requires the right operand of `.*` to be a pointer to
// member; a pointer whose member identity was never collapsed must be rejected
// by sema, not deferred to lowering.

struct S {
	int value;
};

int main() {
	S object{};
	int value = 0;
	int* operand = &value;
	return object.*operand;
}
