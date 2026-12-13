struct Item {
	int left;
	int right;
	int first() {
		return left;
	}
	int second() {
		return right;
	}
};

template<int Item::*Field, int (Item::*Method)()>
struct Reader {
	int read() const {
		Item item{17, 25};
		int (Item::*callback)() = Method;
		return item.*Field + (item.*callback)();
	}
};

int main() {
	Reader<&Item::left, &Item::first> a;
	Reader<&Item::right, &Item::second> b;
	if (a.read() != 34 || b.read() != 50) {
		return 1;
	}
	return 42;
}
