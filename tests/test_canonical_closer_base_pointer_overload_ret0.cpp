struct Base {
	int value;
};

template<class T>
struct Mid : Base {
	T extra;
};

struct Derived : Mid<short> {};

int pick(Base* p) {
	return p->value;
}

int pick(Mid<short>* p) {
	return p->extra;
}

int pickQualified(const Mid<short>* p) {
	return p->extra;
}

int pickQualified(Base* p) {
	return p->value;
}

int pickQualified(const Base* p) {
	return p->value + 1;
}

int main() {
	Derived value;
	value.value = 7;
	value.extra = 19;
	Derived* pointer = &value;
	if (pick(pointer) != 19) {
		return 1;
	}
	if (pickQualified(&value) != 19) {
		return 2;
	}
	const Derived* qualified_pointer = pointer;
	if (pickQualified(qualified_pointer) != 19) {
		return 3;
	}
	Derived array[2];
	array[0].value = 5;
	array[0].extra = 23;
	if (pick(array) != 23) {
		return 4;
	}
	return 0;
}
