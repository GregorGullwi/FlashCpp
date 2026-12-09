struct UnusedAggregate {
	int x;
	int y;
};

constexpr UnusedAggregate gUnused{7, 9};

struct Point {
	int x;
	int y;
};

struct Wide {
	short a;
	char b;
	long long c;
};

struct Nested {
	Wide wide;
	char flag;
};

template<typename T>
struct Box {
	T value;
	char marker;
};

int main() {
	Point a{1, 2};
	Point b{a};						// ODR-use copy constructor
	Point c{b};
	Point d{};						// ODR-use default constructor
	d = a;							// ODR-use copy assignment
	d.x += c.y;

	Wide wide{11, 'k', 1234567890123LL};
	Wide wide_copy = wide;
	Nested nested{wide, 4};
	Nested nested_copy = nested;
	Box<short> short_box{7, 1};
	Box<short> short_box_copy = short_box;
	Box<long long> wide_box{9000000000LL, 2};
	Box<long long> wide_box_copy = wide_box;

	if (gUnused.x != 7 || wide_copy.a != 11 || wide_copy.b != 'k' || wide_copy.c != 1234567890123LL ||
		nested_copy.wide.c != wide.c || nested_copy.flag != 4 ||
		short_box_copy.value != 7 || short_box_copy.marker != 1 ||
		wide_box_copy.value != 9000000000LL || wide_box_copy.marker != 2) {
		return 1;
	}

	return 0;
}
