// Multiple returns no longer disable NRVO when every exit that can execute
// after the candidate transfers that candidate itself. Exits that precede the
// declaration are non-blocking, and several branches may name the same local.

extern "C" int printf(const char*, ...);

static int constructor_count = 0;
static int copy_count = 0;
static int destructor_count = 0;

struct Sealed {
	long long value;
	unsigned int tag;

	Sealed(long long initial, unsigned int marker) : value(initial), tag(marker) {}
	Sealed(const Sealed&) = delete;
	~Sealed() {}
};

struct Pair {
	unsigned char small;
	short medium;

	Pair(unsigned char first, short second) : small(first), medium(second) {}
};

struct Counted {
	Pair pair;
	unsigned int word;
	long long wide;

	Counted(unsigned char first, short second, unsigned int third, long long fourth)
		: pair(first, second), word(third), wide(fourth) {
		++constructor_count;
	}
	Counted(const Counted& other) : pair(other.pair), word(other.word), wide(other.wide) {
		++copy_count;
	}
	~Counted() {
		++destructor_count;
	}
};

static Sealed earlierTopLevelReturns(bool first) {
	if (first) {
		return Sealed(1LL, 1u);
	}
	return Sealed(2LL, 2u);
	Sealed local(3LL, 3u);
	return local;
}

static Counted severalReturnsForSameLocal(bool branch) {
	Counted local(1, 2, 3u, 4LL);
	if (branch) {
		return local;
	}
	return local;
}

static Counted nestedLambdaIsNotAnExit() {
	Counted local(4, 5, 6u, 7LL);
	auto nested = []() {
		return 12;
	};
	if (nested() == 12) {
		return local;
	}
	return local;
}

int main() {
	{
		Sealed second = earlierTopLevelReturns(false);
		if (second.value != 2LL || second.tag != 2u) {
			return 1;
		}
		Sealed first = earlierTopLevelReturns(true);
		if (first.value != 1LL || first.tag != 1u) {
			return 2;
		}
	}
	{
		Counted result = severalReturnsForSameLocal(true);
		if (result.pair.small != 1 || result.pair.medium != 2 || result.word != 3u || result.wide != 4LL) {
			return 3;
		}
		if (constructor_count != 1 || copy_count != 0 || destructor_count != 0) {
			printf("branch counts=%d,%d,%d\n", constructor_count, copy_count, destructor_count);
			return 4;
		}
	}
	if (destructor_count != 1) {
		return 5;
	}

	constructor_count = 0;
	copy_count = 0;
	destructor_count = 0;
	{
		Counted result = severalReturnsForSameLocal(false);
		if (result.pair.small != 1 || result.pair.medium != 2 || result.word != 3u || result.wide != 4LL) {
			return 6;
		}
		if (constructor_count != 1 || copy_count != 0 || destructor_count != 0) {
			printf("fallthrough counts=%d,%d,%d\n", constructor_count, copy_count, destructor_count);
			return 7;
		}
	}
	if (destructor_count != 1) {
		return 8;
	}

	constructor_count = 0;
	copy_count = 0;
	destructor_count = 0;
	{
		Counted result = nestedLambdaIsNotAnExit();
		if (result.pair.small != 4 || result.pair.medium != 5 || result.word != 6u || result.wide != 7LL) {
			return 9;
		}
		// A return inside the nested lambda is not an exit from this function.
		if (constructor_count != 1 || copy_count != 0 || destructor_count != 0) {
			printf("lambda counts=%d,%d,%d\n", constructor_count, copy_count, destructor_count);
			return 10;
		}
	}
	return destructor_count == 1 ? 0 : 11;
}
