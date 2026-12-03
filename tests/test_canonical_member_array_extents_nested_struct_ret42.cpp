// Fully nested and brace-elided aggregate initialization both count array
// elements from the canonical member shape. The struct element mixes an int
// and a long long so a wrong base element size cannot pass by accident.
struct Pair {
	int lo;
	long long hi;
};

struct Outer {
	Pair nested[2][3];
	Pair elided[2][2];
};

int main() {
	Outer value{
		{
			{{1, 2LL}, {3, 4LL}, {5, 6LL}},
			{{7, 8LL}, {9, 10LL}, {11, 12LL}}
		},
		{
			{{13, 14LL}, {15, 16LL}},
			{{17, 18LL}, {19, 20LL}}
		}
	};
	const bool nested_ok = value.nested[1][2].hi == 12 && value.nested[0][1].lo == 3;
	const bool elided_ok = value.elided[1][1].hi == 20 && value.elided[0][0].lo == 13;
	return nested_ok && elided_ok ? 42 : 0;
}
