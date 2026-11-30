// Both reference overloads must find the inherited conversion in a deep base
// graph. Mutating through the result verifies that it binds the original member.
struct Target {
	int value;
};

struct Root {
	Target target;
	operator Target&() & { return target; }
};

template<int N> struct Source : Source<N - 1> {};
template<> struct Source<0> : Root {};

int update(Target& target) {
	target.value += 5;
	return target.value;
}

int update(...) { return -1; }

int read(const Target& target) { return target.value; }
int read(...) { return -1; }

int readRoot(const Root* root) { return root->target.value; }
int readRoot(...) { return -1; }

int main() {
	Source<96> source;
	source.target.value = 37;
	using SourcePointer = const Source<96>*;
	SourcePointer pointer = &source;
	return update(source) == 42 && read(source) == 42 && readRoot(pointer) == 42 && source.target.value == 42 ? 0 : 1;
}
