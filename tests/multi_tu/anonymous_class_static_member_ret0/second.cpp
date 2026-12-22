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
		static constexpr short tag = 66;
	};
	template <class T>
	static constexpr T slot = T(77);
};

template <class T>
struct Box {
	static T value;
};

int Cell::small = 111;
long long Cell::wide = 222;
Payload Cell::payload = {333, 444};
template <class T>
T Box<T>::value = T(555);
}

int second_anonymous_class_data_value() {
	return Cell::small + static_cast<int>(Cell::wide) + static_cast<int>(Cell::payload.wide) + Cell::payload.narrow +
		Cell::Inner::tag + Cell::slot<int> + Box<int>::value;
}
