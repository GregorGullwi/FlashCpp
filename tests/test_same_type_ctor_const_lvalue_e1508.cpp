// A const lvalue cannot bind to `T&`, so copy-initialization with only that
// constructor is ill-formed ([dcl.init.ref]/5).
struct Target {
	int value;

	Target(int v) : value(v) {}
	Target(Target& other) : value(other.value) {}
};

int main() {
	const Target source(1);
	Target copy = source;
	return copy.value;
}
