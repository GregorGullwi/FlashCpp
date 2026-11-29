template <int Depth>
struct Base : Base<Depth - 1> {};

template <>
struct Base<0> {
	short value;
};

struct Derived : Base<48> {
	long long tag;
};

static long long byValue(Derived value) {
	return value.value + value.tag;
}

int main() {
	Derived source;
	source.value = 6;
	source.tag = 36;
	const Derived& copy_source = source;
	if (byValue(copy_source) != 42) {
		return 1;
	}
	Derived moved = static_cast<Derived&&>(source);
	if (byValue(moved) != 42) {
		return 2;
	}
	if (byValue(static_cast<Derived&&>(source)) != 42) {
		return 3;
	}
	return 0;
}
