// An ordered declarator whose spine contains a nested Function component owns
// its canonical identity through the composed function nodes, not through the
// synthesized pattern spelling. A different nested parameter type must select a
// different partial, and the selected record's schema must be the one published
// for that environment.

template <class T>
struct SpineProbe {
	static constexpr int value = 0;
	long marker = 0;
};

template <class T>
struct SpineProbe<T (*(*)(int))(long)> {
	static constexpr int value = sizeof(T);
	char marker = 0;
};

template <class T>
struct SpineProbe<T (*(*)(short))(long)> {
	static constexpr int value = sizeof(T) + 1;
	short marker = 0;
};

static_assert(SpineProbe<int (*(*)(int))(long)>::value == sizeof(int));
static_assert(SpineProbe<short (*(*)(short))(long)>::value == sizeof(short) + 1);
static_assert(SpineProbe<int>::value == 0);
static_assert(sizeof(SpineProbe<int (*(*)(int))(long)>::marker) == sizeof(char));
static_assert(sizeof(SpineProbe<short (*(*)(short))(long)>::marker) == sizeof(short));

int main() {
	const SpineProbe<int (*(*)(int))(long)> integer;
	const SpineProbe<short (*(*)(short))(long)> small;
	const SpineProbe<int> primary;
	if (integer.value != sizeof(int) || integer.marker != 0) {
		return 1;
	}
	if (small.value != static_cast<int>(sizeof(short)) + 1 || small.marker != 0) {
		return 2;
	}
	if (primary.value != 0) {
		return 3;
	}
	return 0;
}
