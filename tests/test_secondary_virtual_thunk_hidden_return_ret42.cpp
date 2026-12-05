struct Result {
	long long first;
	long long second;
	long long third;
};

struct Primary {
	char padding[160];
	virtual int marker() { return 1; }
};

struct Secondary {
	int base;
	virtual Result result(int add) const { return Result{base, add, 0}; }
};

struct Derived : Primary, Secondary {
	int own;
	Result result(int add) const override { return Result{own, add, 2}; }
};

long long invoke(const Secondary& object) {
	Result result = object.result(3);
	return result.first + result.second + result.third;
}

int main() {
	Derived object;
	object.base = 5;
	object.own = 37;
	return static_cast<int>(invoke(object));
}
