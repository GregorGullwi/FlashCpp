// A published plan deliberately omits implicit copy/move winners. A same-type
// clause must still copy-construct the alias leaf, as the old lowering mapping
// did. Mix a native struct and a class template to cover both class identities.

struct Plain {
	int value;
};

using Pair = Plain[2];

template <class T>
struct Boxed {
	T value;
};

using BoxedPair = Boxed<long long>[2];

int main() {
	Plain source;
	source.value = 7;
	Pair* pair = new Pair[1]{source};
	if (pair[0][0].value != 7) {
		return 1;
	}
	delete[] pair;

	Boxed<long long> boxed;
	boxed.value = 99LL;
	BoxedPair* boxes = new BoxedPair[1]{boxed};
	if (boxes[0][0].value != 99LL) {
		return 2;
	}
	delete[] boxes;
	return 0;
}
