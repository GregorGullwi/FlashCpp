// Positional aggregate-init clauses must reserve one active variant per union
// storage cluster. A clause that would initialize another variant of the same
// nested anonymous union must instead initialize the member after the cluster.
// Guards use different native widths so a stray variant store cannot pass by
// accident, and each case contains a struct variant that shares the cluster.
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

struct TwoClusters {
	unsigned long long before;
	union {
		int first_choice;
		WideVariant first_inactive;
	};
	union {
		short second_choice;
		unsigned long long second_alternative;
	};
	unsigned char after;
};

int main() {
	NestedCluster nested{0x11, 0x22222222, 0x3333};
	if (nested.before != 0x11) {
		return 1;
	}
	if (nested.chosen != 0x22222222) {
		return 2;
	}
	if (nested.after != 0x3333) {
		return 3;
	}

	TwoClusters two{0x1111111111111111ULL, 0x2222, 0x3333, 0x44};
	if (two.before != 0x1111111111111111ULL) {
		return 4;
	}
	if (two.first_choice != 0x2222) {
		return 5;
	}
	if (two.second_choice != 0x3333) {
		return 6;
	}
	if (two.after != 0x44) {
		return 7;
	}
	return 0;
}
