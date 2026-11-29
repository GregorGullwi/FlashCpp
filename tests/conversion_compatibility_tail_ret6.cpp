// Focused migration-counter test: the derived-to-base pointer argument still
// leaves the canonical planner and is planned by the syntax compatibility tail,
// so canonical_conversion_compatibility_fallback must stay non-zero here. The
// converting-constructor argument and most derived-to-base pointer cases are
// now planned canonically.

struct Target {
	int value;
	Target(int v) : value(v) {}
};

struct Base {
	int value;
};

struct Derived : Base {
	Derived() {
		value = 2;
	}
};

static int acceptTarget(Target target) {
	return target.value;
}

static int acceptBase(Base* base) {
	return base->value;
}

int main() {
	Derived derived;
	return acceptTarget(4) + acceptBase(&derived);
}
