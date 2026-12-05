int trace = 0;

struct Root {
	long long value;
	explicit Root(long long initial) : value(initial) { ++trace; }
};

struct Left : virtual Root {
	long long left;

	Left(short a, double b, long long c, int d) : Root(a), left(static_cast<long long>(b) + c + d) {}
	Left(short a, long long b, ...) : Root(a), left(b) {}
	explicit Left(short a) : Left(a, 4LL) {}
};

struct Right : virtual Root {
	long long right;
	explicit Right(long long value) : Root(100), right(value) {}
};

struct Diamond : Left, Right {
	Diamond() : Root(6), Left(1, 2.0, 2LL, 4), Right(7) {}
	explicit Diamond(short value) : Root(6), Left(value), Right(7) {}
};

int main() {
	Left standalone(8);
	Diamond diamond;
	Diamond delegated(5);
	Left variadic(static_cast<short>(3), 2LL);
	if (trace != 4 || standalone.value != 8 || standalone.left != 4 || diamond.value != 6 || variadic.value != 3 || delegated.value != 6 || delegated.left != 4) {
		return 1;
	}
	return static_cast<int>(standalone.value + standalone.left + diamond.value + diamond.left + diamond.right + variadic.value + variadic.left + trace);
}
