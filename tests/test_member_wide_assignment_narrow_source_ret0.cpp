// Assigning a narrow scalar to a wider member must materialize the converted
// value at the member's width. Otherwise the backend can store only the low
// bytes of the converted value and later read uninitialized upper bytes.

struct Source {
	short small;
};

struct Destination {
	long long wide;
	int medium;
};

int main() {
	Source source{17};
	Destination destination{0, 0};
	for (int index = 0; index < 128; ++index) {
		destination.wide = source.small;
		destination.medium = source.small;
		if (destination.wide != 17 || destination.medium != 17) {
			return 1;
		}
		(void)index;
	}
	return 0;
}
