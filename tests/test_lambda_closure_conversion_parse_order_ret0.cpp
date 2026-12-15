// Closure conversions must resolve by semantic identity rather than by the
// order closures are encountered. The lambdas below are declared in one order
// and consumed in another, including nested calls and a struct-returning
// factory whose closure is declared after its use site in source order.

struct Pair {
	long long first;
	long long second;

	Pair(int value) : first(value), second(value + 1) {}
};

static Pair (*make_pair_factory())(int);

static int (*select_int(int (*function)(int)))(int) {
	return function;
}

static long long (*select_long(long long (*function)(long long)))(long long) {
	return function;
}

int main() {
	auto increment = [](int value) { return value + 1; };
	auto widen = [](long long value) { return value + 2; };
	auto pair_maker = [](int value) { return Pair(value); };

	int (*first)(int) = select_int(increment);
	long long (*second)(long long) = select_long(widen);
	Pair (*third)(int) = +pair_maker;

	if (first(40) != 41) {
		return 1;
	}
	if (second(40LL) != 42LL) {
		return 2;
	}
	Pair pair = third(41);
	if (pair.first != 41 || pair.second != 42) {
		return 3;
	}

	auto outer = []() -> int (*)(int) {
		return [](int value) { return value + 3; };
	};
	int (*nested)(int) = outer();
	if (nested(39) != 42) {
		return 4;
	}
	Pair (*late)(int) = make_pair_factory();
	Pair late_pair = late(40);
	return (late_pair.first == 40 && late_pair.second == 41) ? 0 : 5;
}

static Pair (*make_pair_factory())(int) {
	return [](int value) { return Pair(value); };
}
