namespace coff_constructor {
template<class T>
struct Value {
	long long number;
	Value() : number(2) {}
	Value(T narrow, long long wide) : number(narrow + wide) {}
	Value(const Value& other) : number(other.number + 2) {}
	Value(Value&& other) : number(other.number + 4) {}
};
}
