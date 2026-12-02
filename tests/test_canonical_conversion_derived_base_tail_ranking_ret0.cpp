// One conversion function feeds two overloads whose second standard conversion
// sequences end at different bases. The shared conversion identity must let
// [over.ics.rank]/4.4 prefer the closer base instead of reporting ambiguity.
struct Root {
	int root;
};

template<class T>
struct Middle : Root {
	T middle;
};

struct Leaf : Middle<short> {
	long long wide;
};

struct Source {
	Leaf* pointer;
	operator Leaf*() const { return pointer; }
};

int pick(Root* value) { return value->root; }
int pick(Middle<short>* value) { return static_cast<int>(value->middle); }

int main() {
	Leaf leaf{};
	leaf.root = 3;
	leaf.middle = 41;
	leaf.wide = 97;
	Source source{&leaf};
	return pick(source) == 41 ? 0 : 1;
}
