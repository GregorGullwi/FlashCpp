// Brace elision into a nested anonymous union must follow declaration order
// across union groups: a nested struct variant declared before an outer scalar
// owns the elided clauses, while a scalar declared first still owns its clause.
// Wide and narrow fields and guards use different native widths so selecting the
// wrong variant cannot pass by accident.
struct WideVariant {
	long long wide;
	short tag;
};

struct NarrowVariant {
	unsigned char narrow;
	unsigned long long trailing;
};

struct NestedFirstWide {
	unsigned char before;
	union {
		union {
			WideVariant record;
			short nested_scalar;
		};
		short outer_direct;
	};
	unsigned long long after;
};

struct NestedFirstNarrow {
	unsigned short before;
	union {
		union {
			NarrowVariant record;
			unsigned int nested_scalar;
		};
		unsigned char outer_direct;
	};
	unsigned int after;
};

struct DirectFirst {
	unsigned char before;
	union {
		short outer_direct;
		union {
			WideVariant record;
			short nested_scalar;
		};
	};
	unsigned long long after;
};

int main() {
	NestedFirstWide wide{0x11, 0x2222222222222222LL, static_cast<short>(0x3333), 0x4444444444444444ULL};
	if (wide.before != 0x11) {
		return 1;
	}
	if (wide.record.wide != 0x2222222222222222LL || wide.record.tag != 0x3333) {
		return 2;
	}
	if (wide.after != 0x4444444444444444ULL) {
		return 3;
	}

	NestedFirstNarrow narrow{static_cast<unsigned short>(0x1111), static_cast<unsigned char>(0x22), 0x33333333ULL, 0x44444444u};
	if (narrow.before != 0x1111) {
		return 4;
	}
	if (narrow.record.narrow != 0x22 || narrow.record.trailing != 0x33333333ULL) {
		return 5;
	}
	if (narrow.after != 0x44444444u) {
		return 6;
	}

	DirectFirst control{0x55, static_cast<short>(0x6666), 0x7777777777777777ULL};
	if (control.before != 0x55) {
		return 7;
	}
	if (control.outer_direct != 0x6666) {
		return 8;
	}
	if (control.after != 0x7777777777777777ULL) {
		return 9;
	}
	return 0;
}
