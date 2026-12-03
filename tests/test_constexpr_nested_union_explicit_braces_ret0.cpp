struct Payload {
	long long wide;
	short tag;
};

struct Tail {
	unsigned long long value;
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
	Tail after;
};

struct ScalarFirst {
	union {
		union {
			short scalar;
			Payload record;
		};
		unsigned short outer_scalar;
	};
	Tail after;
};

template<class Record>
struct SingleVariant {
	union {
		union {
			Record record;
		};
	};
};

constexpr Box elided{0x11, 0x2222222222222222LL, static_cast<short>(0x3333), 0x4444444444444444ULL};
constexpr Box one_level{0x11, {0x2222222222222222LL, static_cast<short>(0x3333)}, {0x4444444444444444ULL}};
constexpr Box two_levels{0x11, {{0x2222222222222222LL, static_cast<short>(0x3333)}}, {0x4444444444444444ULL}};
constexpr Box three_levels{0x11, {{{0x2222222222222222LL, static_cast<short>(0x3333)}}}, {0x4444444444444444ULL}};
constexpr Box from_record{0x11, {{Payload{0x2222222222222222LL, static_cast<short>(0x3333)}}}, {0x4444444444444444ULL}};
constexpr ScalarFirst scalar{{{static_cast<short>(0x5555)}}, {0x6666666666666666ULL}};
constexpr SingleVariant<Payload> single{{{{0x1234567890123456LL, static_cast<short>(0x7777)}}}};
static_assert(two_levels.record.tag == 0x3333);
static_assert(three_levels.after.value == 0x4444444444444444ULL);
static_assert(scalar.scalar == 0x5555 && scalar.after.value == 0x6666666666666666ULL);
static_assert(single.record.wide == 0x1234567890123456LL && single.record.tag == 0x7777);

template<Box Value>
struct Tag {};

static_assert(__is_same(Tag<elided>, Tag<one_level>));
static_assert(__is_same(Tag<one_level>, Tag<two_levels>));
static_assert(__is_same(Tag<two_levels>, Tag<three_levels>));
static_assert(__is_same(Tag<three_levels>, Tag<from_record>));

int main() {
	Box runtime{0x22, {{0x7777777777777777LL, static_cast<short>(0x1234)}}, {0x8888888888888888ULL}};
	return runtime.before == 0x22 && runtime.record.wide == 0x7777777777777777LL && runtime.record.tag == 0x1234 &&
		runtime.after.value == 0x8888888888888888ULL ? 0 : 1;
}
