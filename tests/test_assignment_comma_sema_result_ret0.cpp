// Boundary 4: built-in assignment and comma result types come from sema, not
// from parser-local operand spelling rules. Cross-type assignment used to fall
// through to `int` in the parser.
int main() {
	long target = 0;
	int source = 7;
	static_assert(__is_same(decltype((target = source)), long&));
	static_assert(__is_same(decltype((target += source)), long&));
	static_assert(__is_same(decltype((source, target)), long&));
	static_assert(__is_same(decltype((source, 42)), int));
	(target = source);
	if (target != 7) {
		return 1;
	}
	return 0;
}
