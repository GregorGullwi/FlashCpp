// Deleting through a pointer to a non-primary polymorphic base must reach the
// most-derived destructor. Each destructor appends a base-4 digit to trace:
// First=1, Second=2, Derived=3. Correct destruction records 3,2,1 = 57.
int trace = 0;

struct First {
	int first;
	virtual ~First() { trace = trace * 4 + 1; }
};

struct Second {
	long long second;
	virtual ~Second() { trace = trace * 4 + 2; }
};

struct Derived : First, Second {
	char derived;
	~Derived() override { trace = trace * 4 + 3; }
};

struct Member {
	~Member() { trace = trace * 4 + 3; }
};

struct ImplicitDerived : First, Second {
	Member member;
};

struct Pure {
	virtual ~Pure() = 0;
};

Pure::~Pure() { trace = trace * 4 + 1; }

struct Concrete : Pure {
	Member member;
};

struct Primary {
	virtual int value() { return 0; }
};

struct OnlySecondary : Primary, Second {
	Member member;
};

int main() {
	Derived* object = new Derived;
	Second* base = object;
	delete base;
	if (trace != 57) {
		return trace;
	}
	trace = 0;
	Second* implicit = new ImplicitDerived;
	delete implicit;
	if (trace != 57) {
		return trace;
	}
	trace = 0;
	Pure* pure = new Concrete;
	delete pure;
	if (trace != 13) {
		return 1;
	}
	trace = 0;
	delete new OnlySecondary;
	return trace == 14 ? 57 : 2;
}
