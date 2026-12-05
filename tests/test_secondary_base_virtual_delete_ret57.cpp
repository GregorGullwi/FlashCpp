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

int main() {
	Derived* object = new Derived;
	Second* base = object;
	delete base;
	return trace;
}
