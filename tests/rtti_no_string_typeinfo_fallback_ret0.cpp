// RTTI lowering must resolve class type_info through published canonical
// identity, not through the registry spelling. This reduced, non-standard-
// library regression exercises both typeid and dynamic_cast on a plain class,
// a class-template specialization, and a nested class, with mixed native widths.
// It also checks the dynamic type reached through a secondary base vtable.
// It uses only language operators; no standard header is required.

namespace rtti_no_string_fallback {
struct Base {
	char tag;
	virtual ~Base() {}
};
struct Secondary {
	int tag;
	virtual ~Secondary() {}
};
struct Wide : Base {
	short small_value;
	long long large_value;
};
template <class T, class U> struct Pair : Base {
	T first;
	U second;
};
struct Holder {
	struct Inner : Base, Secondary {
		short small_value;
		long long large_value;
	};
};
}

int main() {
	using namespace rtti_no_string_fallback;
	Wide wide;
	Pair<short, long long> pair;
	Holder::Inner inner;

	const Base* wide_base = &wide;
	const Base* pair_base = &pair;
	const Base* inner_base = &inner;
	const Secondary* inner_secondary = &inner;

	if (typeid(wide) != typeid(Wide)) {
		return 1;
	}
	if (typeid(*wide_base) != typeid(Wide)) {
		return 2;
	}
	if (dynamic_cast<const Wide*>(wide_base) == nullptr) {
		return 3;
	}
	if (typeid(pair) != typeid(Pair<short, long long>)) {
		return 4;
	}
	if (typeid(*pair_base) != typeid(Pair<short, long long>)) {
		return 5;
	}
	if (dynamic_cast<const Pair<short, long long>*>(pair_base) == nullptr) {
		return 6;
	}
	if (typeid(inner) != typeid(Holder::Inner)) {
		return 7;
	}
	if (typeid(*inner_base) != typeid(Holder::Inner)) {
		return 8;
	}
	if (dynamic_cast<const Holder::Inner*>(inner_base) == nullptr) {
		return 9;
	}
	if (typeid(Wide) == typeid(Pair<short, long long>) || typeid(Wide) == typeid(Holder::Inner) ||
		typeid(Pair<short, long long>) == typeid(Holder::Inner)) {
		return 10;
	}
	if (typeid(*inner_secondary) != typeid(Holder::Inner)) {
		return 11;
	}
	if (dynamic_cast<const Holder::Inner*>(dynamic_cast<const Secondary*>(inner_base)) != &inner) {
		return 12;
	}
	return 0;
}
