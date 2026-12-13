// A member-template identity includes its enclosing specialization. Two
// enclosing specializations with the same member-template argument must stay
// distinct, including when the second spelling is instantiated first.
template <int N>
struct Outer {
	template <class T>
	struct Inner {
		static constexpr int tag = N + 100;
	};
};

constexpr int first_owner = Outer<1>::Inner<int>::tag;
constexpr int second_owner = Outer<2>::Inner<int>::tag;

int main() {
	if (first_owner != 101) {
		return 1;
	}
	if (second_owner != 102) {
		return 2;
	}
	if (Outer<1>::Inner<long>::tag != 101) {
		return 3;
	}
	if (Outer<2>::Inner<long>::tag != 102) {
		return 4;
	}
	return 0;
}
