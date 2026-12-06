// A ctor-template member initializer in a class-template specialization must
// resolve sizeof...(args) against the constructor's function parameter pack,
// independently of the class template's own parameter pack.
template<class T>
struct Counter {
	long long total;

	template<class... Args>
	Counter(long long seed, Args&&... args) : total(seed + sizeof...(args)) {}
};

template<class... Tags>
struct Probe {
	long long value;

	template<class... Args>
	Probe(long long seed, Args&&... args)
		: value(seed + static_cast<long long>(sizeof...(Tags)) * 10 +
				 static_cast<long long>(sizeof...(args)) +
				 (0 + ... + static_cast<int>(sizeof(Args)))) {}
};

int main() {
	Counter<short> empty(1);
	Counter<long long> two(2, 3, 4);
	if (empty.total != 1) {
		return 1;
	}
	if (two.total != 4) {
		return 2;
	}

	Probe<int, short, char> three_tags(1, 2, 3, 4);
	Probe<int> one_tag(5);
	if (three_tags.value != 46) {
		return 3;
	}
	if (one_tag.value != 15) {
		return 4;
	}
	return 0;
}
