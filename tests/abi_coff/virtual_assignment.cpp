namespace abi_virtual_assign {
struct Left {
	long long anchor;
	virtual int operator=(short next) {
		anchor = next;
		return next;
	}
};

template<class T> struct Slot {
	T value;
	virtual int operator=(T next) {
		value = next;
		return next;
	}
};

struct Right : Left, Slot<short> {
	int operator=(short next) override {
		value = static_cast<short>(next + 1);
		return value;
	}
};

short store(Slot<short>& slot, short next) {
	slot.operator=(next);
	return slot.value;
}

int exercise() {
	Right value;
	value.anchor = 0;
	return store(value, 41);
}
}
