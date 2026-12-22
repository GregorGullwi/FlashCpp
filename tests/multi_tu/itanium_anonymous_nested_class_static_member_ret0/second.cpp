namespace {
struct Payload {
	long long wide;
	short narrow;
};

struct Nested {
	static Payload payload;
	struct Inner {
		static int tag;
		static long long wide;
	};
};

Payload Nested::payload = {111, 112};
int Nested::Inner::tag = 113;
long long Nested::Inner::wide = 114;
}

int second_nested_class_data_value() {
	return Nested::Inner::tag + static_cast<int>(Nested::Inner::wide) +
		static_cast<int>(Nested::payload.wide) + Nested::payload.narrow;
}
