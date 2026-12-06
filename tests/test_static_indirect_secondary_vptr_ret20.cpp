// A namespace-scope object with an indirect secondary base must initialize that
// subobject's vptr from the most-derived class, so virtual dispatch through the
// indirect base reaches Derived's override (20) rather than Middle/Second (2).
struct First {
	long long first_value;
	virtual int first() const { return 1; }
};

struct Second {
	int second_value;
	virtual int second() const { return 2; }
};

struct Middle : First, Second {
	char middle_value;
};

struct Derived : Middle {
	int derived_value;
	int second() const override { return 20; }
};

Derived global_derived;

int main() {
	Second& indirect_base = global_derived;
	return indirect_base.second();
}
