struct Shared {
	int value;
	virtual int read() { return value; }
};

struct Middle : virtual Shared {
	int override_value;
	int read() override { return override_value; }
};

struct First {
	long long padding;
	virtual int marker() { return 1; }
};

struct Derived : First, Middle {};

int invoke(Shared& base) {
	return base.read();
}

int main() {
	Derived object;
	object.value = 2;
	object.override_value = 42;
	return invoke(object);
}
