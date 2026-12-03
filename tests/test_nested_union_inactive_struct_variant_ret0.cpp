// An inactive struct variant of a nested anonymous union must not be emitted
// or zero-initialized over the active scalar variant during aggregate init.
// The inactive variant's wide first member overlaps the chosen int, and the
// guards use different native widths so stray stores cannot pass by accident.
struct WideInactive {
	long long wide;
	short tag;
};

struct NestedActive {
	unsigned int leading{0xA5A5A5A5u};
	union {
		union {
			int chosen{0x12345678};
			WideInactive wide_inactive;
		};
		short outer_direct;
	};
	unsigned long long trailing{0xFEDCBA9876543210ULL};
};

struct OuterActive {
	unsigned long long leading{0x1122334455667788ULL};
	union {
		short outer_chosen{0x2468};
		union {
			WideInactive nested_inactive;
			int nested_scalar;
		};
	};
	unsigned int trailing{0x89ABCDEFu};
};

constexpr NestedActive nested_constant{};
constexpr OuterActive outer_constant{};

static_assert(nested_constant.chosen == 0x12345678);
static_assert(outer_constant.outer_chosen == 0x2468);

int main() {
	NestedActive nested{};
	if (nested.leading != 0xA5A5A5A5u) {
		return 1;
	}
	if (nested.trailing != 0xFEDCBA9876543210ULL) {
		return 2;
	}
	if (nested.chosen != 0x12345678) {
		return 3;
	}
	nested.chosen = 7777;
	if (nested.chosen != 7777) {
		return 4;
	}

	OuterActive outer{};
	if (outer.leading != 0x1122334455667788ULL) {
		return 5;
	}
	if (outer.trailing != 0x89ABCDEFu) {
		return 6;
	}
	if (outer.outer_chosen != 0x2468) {
		return 7;
	}
	return 0;
}
