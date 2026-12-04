// A nested struct variant in nested anonymous unions keeps its final scalar field
// reachable both through brace elision and through a whole-expression initializer
// clause. The latter used to fail with "Final member 'tag' not reachable via
// scalar initializer (brace elision) in nested aggregate" during constant
// evaluation, even though the runtime clause partition selected the right
// variant. Narrow and wide members use distinct native widths so a wrong
// variant or a lost member binding cannot pass by accident.
struct Wide {
	long long wide;
	short tag;
};

struct Narrow {
	unsigned char narrow;
	unsigned short marker;
	unsigned long long trailing;
};

struct WideBox {
	unsigned char before;
	union {
		union {
			Wide record;
			unsigned short inner_scalar;
		};
		short outer_scalar;
	};
	unsigned long long after;
};

struct NarrowBox {
	unsigned short before;
	union {
		union {
			Narrow record;
			unsigned char inner_scalar;
		};
		unsigned char outer_scalar;
	};
	unsigned long long after;
};

struct DirectBox {
	unsigned char before;
	union {
		short outer_scalar;
		union {
			Wide record;
			unsigned short inner_scalar;
		};
	};
	unsigned long long after;
};

constexpr Wide wide_seed{0x2222222222222222LL, static_cast<short>(0x3333)};
constexpr Narrow narrow_seed{0x44, static_cast<unsigned short>(0x5555), 0x6666666666666666ULL};

constexpr WideBox elided{0x11, 0x2222222222222222LL, static_cast<short>(0x3333), 0x7777777777777777ULL};
constexpr WideBox seeded{0x11, wide_seed, 0x7777777777777777ULL};
constexpr NarrowBox narrow_seeded{0x1111, narrow_seed, 0x8888888888888888ULL};
static_assert(elided.record.tag == 0x3333);
static_assert(elided.record.wide == 0x2222222222222222LL);
static_assert(seeded.record.tag == 0x3333);
static_assert(seeded.record.wide == 0x2222222222222222LL);
static_assert(narrow_seeded.record.narrow == 0x44);
static_assert(narrow_seeded.record.marker == 0x5555);
static_assert(narrow_seeded.record.trailing == 0x6666666666666666ULL);

int main() {
	if (elided.before != 0x11 || elided.after != 0x7777777777777777ULL) {
		return 1;
	}
	if (seeded.record.wide != 0x2222222222222222LL || seeded.record.tag != 0x3333) {
		return 2;
	}
	if (narrow_seeded.before != 0x1111 || narrow_seeded.record.narrow != 0x44 ||
		narrow_seeded.record.marker != 0x5555 || narrow_seeded.record.trailing != 0x6666666666666666ULL) {
		return 3;
	}
	DirectBox control{0x55, static_cast<short>(0x6666), 0x7777777777777777ULL};
	if (control.before != 0x55 || control.outer_scalar != 0x6666 || control.after != 0x7777777777777777ULL) {
		return 4;
	}
	return 0;
}
