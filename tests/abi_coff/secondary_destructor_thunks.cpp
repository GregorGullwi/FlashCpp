namespace abi_thunk {
struct First {
	int first;
	virtual ~First();
};

struct Second {
	int second;
	virtual ~Second();
};

struct Derived : First, Second {
	int derived;
	~Derived() override;
};

First::~First() {}
Second::~Second() {}
Derived::~Derived() {}

void use_secondary_destructor(Second* object) { delete object; }
Derived* make() { return new Derived; }
}
