int score = 0;

struct First {
	long long padding;
	virtual ~First() { score = 42; }
};

struct Second {
	long long padding;
	virtual ~Second() {}
};

struct Derived : First, Second {};

int main() {
	Derived* object = new Derived;
	Second* base = object;
	delete base;
	return score;
}
