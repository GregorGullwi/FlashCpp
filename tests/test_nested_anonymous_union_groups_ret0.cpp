// Nested anonymous unions must keep their own members and share the outer
// union's storage instead of being flattened into duplicate variants.
struct Payload {
	long long value;
	char tag;
};

struct LeadingNested {
	union {
		union {
			int first;
			Payload record;
		};
		int direct;
	};
};

struct TrailingNested {
	union {
		int direct;
		union {
			short nested_short;
			Payload nested_record;
		};
	};
};

struct DefaultedNested {
	union {
		union {
			int chosen{29};
			long long ignored;
		};
		short outer_direct;
	};
};

int main() {
	static_assert(sizeof(LeadingNested) == sizeof(Payload));
	static_assert(sizeof(TrailingNested) == sizeof(Payload));

	LeadingNested leading{};
	leading.first = 7;
	if (leading.first != 7) {
		return 1;
	}
	leading.record.value = 11;
	leading.record.tag = 3;
	if (leading.record.value != 11 || leading.record.tag != 3) {
		return 2;
	}
	leading.direct = 13;
	if (leading.direct != 13) {
		return 3;
	}

	TrailingNested trailing{};
	trailing.nested_short = 17;
	trailing.nested_record.value = 19;
	trailing.nested_record.tag = 5;
	if (trailing.nested_record.value != 19 || trailing.nested_record.tag != 5) {
		return 4;
	}
	trailing.direct = 23;
	if (trailing.direct != 23) {
		return 5;
	}

	DefaultedNested defaulted{};
	return defaulted.chosen == 29 ? 0 : 6;
}
