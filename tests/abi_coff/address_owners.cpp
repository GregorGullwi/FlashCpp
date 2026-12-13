volatile short signal = 1;
short sample = 2;
namespace east {
int data = 3;
int adjust(short n) {
	return n + 4;
}
}
namespace west {
int data = 7;
int adjust(short n) {
	return n + 8;
}
}

struct Item {
	char tag;
	int left;
	int right;
	int first() {
		return left;
	}
	int second() {
		return right;
	}
};

template<int* P> struct Object {
	Object() {}
};
template<volatile short* P> struct Signal {
	Signal() {}
};
template<int (*P)(short)> struct Callback {
	Callback() {}
};
template<int* A, int (*B)(short)> struct Pair {
	Pair() {}
};
template<int Item::*P> struct Field {
	Field() {}
};
template<int (Item::*P)()> struct Method {
	Method() {}
};

void consume(const Object<&east::data>&, const Callback<&west::adjust>&, const Field<&Item::right>&, const Method<&Item::first>&) {}
void construct() {
	Signal<&signal> source;
	// The parameter adds volatile, but the referenced object remains unqualified.
	Signal<&sample> converted;
	Object<&east::data> a;
	Object<&west::data> b;
	Callback<&east::adjust> c;
	Callback<&west::adjust> d;
	Field<&Item::left> e;
	Field<&Item::right> f;
	Method<&Item::first> g;
	Method<&Item::second> h;
	Pair<&east::data, &east::adjust> pair;
	consume(a, d, f, g);
}
