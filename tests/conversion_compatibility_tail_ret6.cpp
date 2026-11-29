// Both argument conversions are planned canonically. The derived-to-base
// pointer conversion also checks the converted Base* argument against the
// parameter, which can carry its declarator in a different representation.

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
