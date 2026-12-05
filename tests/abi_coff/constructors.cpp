namespace abi_ctor {
template<class T>
struct Value {
	long long number;

	Value() : Value(static_cast<T>(1)) {}
	Value(T narrow, long long wide) : number(narrow + wide) {}
	Value(const Value& other) : number(other.number + 2) {}
	Value(Value&& other) : number(other.number + 4) {}

private:
	Value(T narrow) : number(narrow) {}
};

long long use_constructors() {
	Value<short> first;
	Value<short> second(5, 23LL);
	Value<short> copy(second);
	Value<short> moved(static_cast<Value<short>&&>(copy));
	return first.number + copy.number + moved.number;
}
}
