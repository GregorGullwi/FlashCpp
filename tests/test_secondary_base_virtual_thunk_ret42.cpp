struct First {
	long long first;
	virtual int value(int add) { return static_cast<int>(first) + add; }
};

struct Second {
	long long second;
	virtual int value(int add) { return static_cast<int>(second) + add; }
};

struct Derived : First, Second {
	int own;
	int value(int add) override { return own + add; }
};

int invoke(Second& object, int add) {
	return object.value(add);
}

int main() {
	Derived object;
	object.first = 3;
	object.second = 5;
	object.own = 40;
	return invoke(object, 2);
}
