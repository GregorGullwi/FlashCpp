namespace abi_delete {
struct Base {
	int value;
	Base();
	virtual ~Base();
};

struct Derived : Base {
	int extra;
	Derived();
	~Derived() override;
};

Base::Base() {}
Base::~Base() {}
Derived::Derived() {}
Derived::~Derived() {}

Base* make() { return new Derived; }
void destroy(Base* object) { delete object; }
}
