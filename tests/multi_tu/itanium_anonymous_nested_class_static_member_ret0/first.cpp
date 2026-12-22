// Same-spelled plain nested class static data in two translation units. Each
// unnamed namespace is a distinct namespace, so the canonical Itanium symbols
// must carry local ELF binding and keep each unit's values separate.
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

Payload Nested::payload = {11, 12};
int Nested::Inner::tag = 13;
long long Nested::Inner::wide = 14;
}

int first_nested_class_data_value() {
	return Nested::Inner::tag + static_cast<int>(Nested::Inner::wide) +
		static_cast<int>(Nested::payload.wide) + Nested::payload.narrow;
}
