// Expand 128 nested anonymous union declarations without adding template levels.
#define OPEN_1 union {
#define CLOSE_1 };
#define OPEN_8 OPEN_1 OPEN_1 OPEN_1 OPEN_1 OPEN_1 OPEN_1 OPEN_1 OPEN_1
#define CLOSE_8 CLOSE_1 CLOSE_1 CLOSE_1 CLOSE_1 CLOSE_1 CLOSE_1 CLOSE_1 CLOSE_1
#define OPEN_64 OPEN_8 OPEN_8 OPEN_8 OPEN_8 OPEN_8 OPEN_8 OPEN_8 OPEN_8
#define CLOSE_64 CLOSE_8 CLOSE_8 CLOSE_8 CLOSE_8 CLOSE_8 CLOSE_8 CLOSE_8 CLOSE_8

struct Payload {
	long long wide;
	short tag;
};

template<class Record>
struct DeepBox {
	union {
		OPEN_64 OPEN_64
			Record record;
			short nested_scalar;
		CLOSE_64 CLOSE_64
		unsigned int outer_scalar;
	};
	unsigned short after;
};

int main() {
	DeepBox<Payload> value{0x1122334455667788LL, static_cast<short>(0x2233), 0x4455};
	if (value.record.wide != 0x1122334455667788LL || value.record.tag != 0x2233 || value.after != 0x4455) {
		return 1;
	}
	void* storage = &value.record;
	if (storage != &value.outer_scalar) {
		return 2;
	}
	return 0;
}
