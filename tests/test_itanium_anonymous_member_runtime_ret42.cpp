// Member functions of anonymous-namespace owners are emitted under their
// canonical Itanium name and every call site must use the same symbol. The
// shapes that previously fell back to the `$hash` owner spelling (a class
// template specialization member) or dropped the anonymous-namespace component
// (a destructor) would still link against their own calls, so this file checks
// the observable result at run time while the sibling corpus pins the names.
namespace {
struct Value {
	int small;
	int wide;
	Value();
	Value(const Value& other);
	~Value();
	int get() const;
	Value& operator=(const Value& other);
};
Value::Value() : small(1), wide(2) {}
Value::Value(const Value& other) : small(other.small), wide(other.wide) {}
Value::~Value() {}
int Value::get() const { return small + wide; }
Value& Value::operator=(const Value& other) {
	small = other.small;
	wide = other.wide;
	return *this;
}

namespace inner {
struct Named {
	int value;
	Named() : value(14) {}
	~Named() {}
	int get() const { return value; }
};
}

namespace {
struct Deep {
	int value;
	Deep() : value(12) {}
	~Deep() {}
	int get() const { return value; }
};
}

template<class T>
struct Box {
	T value;
	Box() : value() {}
	~Box() {}
	T get() const { return value; }
	Box& operator=(const Box& other) {
		value = other.value;
		return *this;
	}
};
template struct Box<int>;
}

int main() {
	Value first;
	Value second;
	second = first;
	inner::Named named;
	Deep deep;
	Box<int> box;
	box.value = 10;
	Box<int> copy;
	copy = box;
	return first.get() + second.get() + named.get() + deep.get() + copy.get();
}
