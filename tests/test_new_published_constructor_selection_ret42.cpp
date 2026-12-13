// Sema publishes the constructor winner for a multi-argument new-expression
// using its own conversion ranking, including conversion-function templates.
// The old lowering resolver could not recover that winner and failed with
// NoMatchingConstructor. Returning 42 requires consuming the published plan.

template <class T>
concept EightByte = sizeof(T) == 8;

struct Source {
	template <EightByte T> operator T() const { return T(2); }
};

struct Target {
	int which;
	Target(int, long) : which(1) {}
	Target(double, int) : which(2) {}
};

int main() {
	Source source;
	Target* pointer = new Target(source, 1);
	const int which = pointer->which;
	delete pointer;
	return which == 2 ? 42 : 0;
}
