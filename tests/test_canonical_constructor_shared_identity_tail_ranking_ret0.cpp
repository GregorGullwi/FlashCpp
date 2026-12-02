// Both overloads use the same converting constructor of Target. The second
// standard sequences are an rvalue-reference binding and a const lvalue binding,
// so [over.ics.rank]/3.2.3 must prefer the rvalue reference. The constructor is
// keyed by its canonical parameter shape, not by a schema index.
struct Source {
	short small;
	long long wide;
};

struct Target {
	int tag;
	Target(Source) : tag(42) {}
};

int pick(const Target&) { return 1; }
int pick(Target&&) { return 2; }

int main() {
	Source source{7, 35};
	return pick(source) == 2 ? 0 : 1;
}
