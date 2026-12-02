// An address-of qualified member is a base member pointer that converts to
// member pointers of two derived classes. Ranking must prefer the closer
// derived owner so the call is not ambiguous and selects the nearer overload.
struct Root {
	int root_value;
	void shared() {}
};
template<class T>
struct Middle : Root {
	T middle_value;
};
struct Leaf : Middle<short> {
	long long leaf_value;
};

int pick(void (Middle<short>::*)()) { return 2; }
int pick(void (Leaf::*)()) { return 3; }

int main() {
	Leaf leaf{};
	leaf.root_value = 7;
	leaf.middle_value = 11;
	leaf.leaf_value = 13;
	return pick(&Root::shared) == 2 ? 0 : 1;
}
