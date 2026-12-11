// Boundary 4 operand-common-type authority: [expr.eq]/[expr.rel] pointer
// comparisons read the composite pointer type published by semantic analysis
// instead of re-deriving a common operand type in lowering. The forms covered
// are a derived pointer against its base subobject, a function pointer against
// another function pointer and against nullptr, a pointer against nullptr, and
// a Box<T> class comparison. Each comparison result is bool, so a common-type
// result would also change sizeof().
struct Base {
	long long payload;
	int value;
};

struct Derived : Base {
	short extra;
};

struct Nested {
	Derived derived;
	long long tail;
};

template <class T>
struct Box {
	T value;
	bool operator==(const Box& other) const {
		return value == other.value;
	}
};

int free_a() {
	return 1;
}

int free_b() {
	return 2;
}

int main() {
	Derived derived;
	derived.payload = 7;
	derived.value = 11;
	derived.extra = 13;
	Base* base = &derived;
	Derived* derived_ptr = &derived;
	if (base != derived_ptr)
		return 1;
	if (!(base == derived_ptr))
		return 2;
	if (sizeof(base == derived_ptr) != sizeof(bool))
		return 3;

	Nested nested;
	nested.derived.payload = 17;
	nested.tail = 19;
	Base* nested_base = &nested.derived;
	Derived* nested_derived = &nested.derived;
	if (nested_base != nested_derived)
		return 4;

	int (*fn_a)() = &free_a;
	int (*fn_b)() = &free_b;
	if (fn_a == fn_b)
		return 5;
	if (!(fn_a != fn_b))
		return 6;
	if (fn_a == nullptr)
		return 7;
	if (!(fn_a == &free_a))
		return 8;
	if (sizeof(fn_a == fn_b) != sizeof(bool))
		return 9;

	int value = 5;
	int* ptr = &value;
	if (ptr == nullptr)
		return 10;
	if (!(ptr != nullptr))
		return 11;
	// [expr.eq]/2: nullptr compares equal to a null pointer constant in either
	// operand order; lowering must find the published comparison type.
	if (!(nullptr == 0))
		return 15;
	if (!(0 == nullptr))
		return 16;
	if (nullptr != 0)
		return 17;

	Box<short> box_a{3};
	Box<short> box_b{4};
	if (box_a == box_b)
		return 12;
	if (!(box_a == box_a))
		return 13;
	if (sizeof(box_a == box_b) != sizeof(bool))
		return 14;
	return 0;
}
