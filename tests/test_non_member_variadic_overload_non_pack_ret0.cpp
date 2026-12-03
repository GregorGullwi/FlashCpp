// Namespace-scope function templates that differ only by a trailing type pack
// must prefer the single-parameter template for one argument: [temp.deduct.partial]
// makes it more specialized. Calls the pack cannot serve must still select it,
// so the test cannot pass by always preferring the non-pack spelling.
struct SmallValue { char bytes[3]; };

template <class T>
struct Wrapper { T value; };

template <class T>
int choose(T value) {
	return static_cast<int>(sizeof(T)) + 1;
}

template <class... Args>
int choose(Args... values) {
	return static_cast<int>(sizeof...(Args)) + 10;
}

// Same pair with the declarations reversed: ordering must not depend on which
// overload the lookup iterator happens to see first.
template <class... Args>
int select(Args... values) {
	return static_cast<int>(sizeof...(Args)) + 20;
}

template <class T>
int select(T value) {
	return static_cast<int>(sizeof(T)) + 30;
}

int main() {
	short small = 7;
	SmallValue custom;
	if (choose(small) != 3) {
		return 1;
	}
	if (choose(custom) != 4) {
		return 2;
	}
	if (choose(1LL) != 9) {
		return 3;
	}
	if (choose() != 10) {
		return 4;
	}
	if (choose(small, custom) != 12) {
		return 5;
	}
	if (choose(1, 2.0, 'c') != 13) {
		return 6;
	}
	Wrapper<long long> wide;
	if (select(wide) != 38) {
		return 7;
	}
	if (select() != 20) {
		return 8;
	}
	if (select(1, small) != 22) {
		return 9;
	}
	return 0;
}
