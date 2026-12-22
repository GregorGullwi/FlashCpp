// Same-spelled unnamed-namespace class static data in two translation units.
// Each unnamed namespace is a distinct namespace, so its static data members
// must stay in their own unit with local COFF binding, including class-template
// and static-member variable-template instantiations.
namespace {
struct Payload {
	long long wide;
	short narrow;
};

struct Cell {
	static int small;
	static long long wide;
	static Payload payload;
	struct Inner {
		static constexpr short tag = 11;
	};
	template <class T>
	static constexpr T slot = T(22);
};

template <class T>
struct Box {
	static T value;
};

int Cell::small = 11;
long long Cell::wide = 22;
Payload Cell::payload = {33, 44};
template <class T>
T Box<T>::value = T(55);
}

int first_anonymous_class_data_value() {
	return Cell::small + static_cast<int>(Cell::wide) + static_cast<int>(Cell::payload.wide) + Cell::payload.narrow +
		Cell::Inner::tag + Cell::slot<int> + Box<int>::value;
}
