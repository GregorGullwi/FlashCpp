struct Payload {
	long long wide;
	short tag = 0x3333;
};

struct Box {
	unsigned char before;
	union {
		union {
			Payload record;
			short nested_scalar;
		};
		short outer_scalar;
	};
	unsigned long long after;
};

constexpr Box elided{0x11, 0x2222222222222222LL, static_cast<short>(0x4444), 0x5555555555555555ULL};
constexpr Box partial{0x11, 0x2222222222222222LL};
static_assert(elided.before == 0x11);
static_assert(elided.record.wide == 0x2222222222222222LL);
static_assert(elided.record.tag == 0x4444);
static_assert(elided.after == 0x5555555555555555ULL);
static_assert(partial.record.tag == 0x3333);

int main() {
	return elided.record.tag == 0x4444 && partial.record.tag == 0x3333 ? 0 : 1;
}
