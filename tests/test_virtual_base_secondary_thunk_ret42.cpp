int trace = 0;

struct Primary {
	int first;
	virtual int value() { return first; }
	virtual ~Primary() { trace += 2; }
};

struct Shared {
	int second;
	virtual ~Shared() { trace += 4; }
	virtual int value() { return second; }
};

struct Derived : Primary, virtual Shared {
	int own;
	int value() override { return own; }
	~Derived() override { trace += 8; }
};

int invoke(Shared& object) {
	return object.value();
}

void destroy(Shared* object) {
	delete object;
}

int main() {
	Derived* object = new Derived;
	object->first = 1;
	object->second = 2;
	object->own = 28;
	Shared* shared = object;
	const int result = invoke(*shared);
	destroy(shared);
	return result + trace;
}
