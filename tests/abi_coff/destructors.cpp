namespace abi_dtor {
template<class T>
struct Value {
	T value;
	int* trace;
	~Value() { *trace = *trace * 10 + value; }
};

struct Hidden {
	int value;
private:
	~Hidden();
};

Hidden::~Hidden() {}

template<class T>
struct Dynamic {
	int* trace;
	virtual ~Dynamic() { *trace += sizeof(T); }
};

struct Derived : Dynamic<short> {
	~Derived() { *trace += 3; }
};

template<class T>
struct Wrapper {
	Value<T> value;
};

void release_wrapper(Wrapper<short>* value) {
	delete value;
}

int use_destructors() {
	int trace = 0;
	{
		Value<short> first{2, &trace};
		Value<long long> second{4, &trace};
	}
	return trace;
}

int use_virtual_destructor() {
	int trace = 0;
	{
		Dynamic<short> value;
		value.trace = &trace;
		Derived derived;
		derived.trace = &trace;
	}
	return trace;
}
}
