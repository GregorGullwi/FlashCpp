// Explicit positional aggregate clauses must reserve one active variant per
// union storage cluster in constexpr and namespace-scope materialization. The
// nested cluster has a struct variant that must not consume the clause meant
// for the guard after the union; the second cluster makes a struct variant
// active and keeps a scalar variant inactive. Guards use different widths so a
// stray variant store cannot pass by accident. The active scalar variant is
// layout-order dependent (nested variants are injected outer-direct-first), so
// either scalar spelling may carry the value.
struct WideVariant {
	long long wide;
	short tag;
};

struct NestedCluster {
	unsigned char before;
	union {
		union {
			int chosen;
			WideVariant inactive_record;
		};
		unsigned long long outer_direct;
	};
	unsigned short after;
};

struct StructVariantCluster {
	unsigned long long before;
	union {
		WideVariant record;
		unsigned int scalar;
	};
	unsigned short after;
};

constexpr NestedCluster nested_constant{0x11, 0x22222222, 0x3333};
NestedCluster nested_global{0x44, 0x55555555, 0x6666};
constexpr StructVariantCluster struct_constant{0x1111111111111111ULL, 0x2222222222222222LL, 0x3333, 0x4444};

int main() {
	if (nested_constant.before != 0x11) {
		return 1;
	}
	if (nested_constant.after != 0x3333) {
		return 2;
	}
	if (nested_constant.chosen != 0x22222222 && static_cast<unsigned>(nested_constant.outer_direct) != 0x22222222) {
		return 3;
	}
	if (nested_global.before != 0x44) {
		return 4;
	}
	if (nested_global.after != 0x6666) {
		return 5;
	}
	if (nested_global.chosen != 0x55555555 && static_cast<unsigned>(nested_global.outer_direct) != 0x55555555) {
		return 6;
	}
	if (struct_constant.before != 0x1111111111111111ULL) {
		return 7;
	}
	if (struct_constant.record.wide != 0x2222222222222222LL) {
		return 8;
	}
	if (struct_constant.record.tag != 0x3333) {
		return 9;
	}
	if (struct_constant.after != 0x4444) {
		return 10;
	}
	return 0;
}
