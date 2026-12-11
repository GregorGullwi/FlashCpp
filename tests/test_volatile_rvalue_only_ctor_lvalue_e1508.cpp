// `T(volatile T&&)` cannot bind a volatile lvalue, so it must not suppress the
// missing-constructor diagnostic.
struct Target {
	int value;

	Target(int v) : value(v) {}
	Target(volatile Target&& other) : value(other.value) {}
};

int main() {
	volatile Target source(1);
	Target copy = source;
	return copy.value == 1 ? 0 : 1;
}
