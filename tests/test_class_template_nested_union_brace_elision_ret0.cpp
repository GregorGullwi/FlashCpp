struct Payload {
	long long wide;
	short tag;
};

template<class Record>
struct Box {
	unsigned char before;
	union {
		union {
			Record record;
			short nested_scalar;
		};
		short outer_scalar;
		union {
			unsigned int sibling_scalar;
			Record sibling_record;
		};
		unsigned long long outer_wide;
	};
	unsigned long long after;
};

template<class Record>
struct Box<Record*> {
	unsigned short before;
	union {
		short outer_scalar;
		union {
			Record record;
			unsigned int nested_scalar;
		};
	};
	unsigned long long after;
};

int main() {
	Box<Payload> nested_first{0x11, 0x2222222222222222LL, static_cast<short>(0x3333), 0x4444444444444444ULL};
	if (nested_first.before != 0x11 || nested_first.record.wide != 0x2222222222222222LL || nested_first.record.tag != 0x3333) {
		return 1;
	}
	if (nested_first.after != 0x4444444444444444ULL) {
		return 2;
	}
	void* nested_storage = &nested_first.record;
	if (nested_storage != &nested_first.outer_scalar || nested_storage != &nested_first.sibling_record || nested_storage != &nested_first.outer_wide) {
		return 3;
	}

	Box<Payload*> outer_first{0x5555, static_cast<short>(0x6666), 0x7777777777777777ULL};
	if (outer_first.before != 0x5555 || outer_first.outer_scalar != 0x6666 || outer_first.after != 0x7777777777777777ULL) {
		return 4;
	}
	void* outer_storage = &outer_first.outer_scalar;
	if (outer_storage != &outer_first.record) {
		return 5;
	}
	return 0;
}
