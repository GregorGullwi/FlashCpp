// Each checking function has two distinct member-function-pointer call sites.
// Identically shaped checks reuse the same per-function temporary numbering,
// so their labels must stay owned by their own call site instead of collapsing
// through string interning. Differing owners, cv/noexcept, and native widths
// keep the two call shapes distinct; the returned values prove both sites ran.

struct NarrowOwner {
	int value;

	int read() const noexcept {
		return value;
	}
};

struct WideOwner {
	long long value;

	long long add(long long amount) const {
		return value + amount;
	}
};

int checkFirst(NarrowOwner& narrow, WideOwner& wide) {
	int (NarrowOwner::*read)() const noexcept = &NarrowOwner::read;
	long long (WideOwner::*add)(long long) const = &WideOwner::add;
	if ((narrow.*read)() != 17) {
		return 1;
	}
	if ((wide.*add)(1LL) != 26LL) {
		return 2;
	}
	int NarrowOwner::*data = &NarrowOwner::value;
	return narrow.*data == 17 ? 0 : 3;
}

int checkSecond(NarrowOwner& narrow, WideOwner& wide) {
	int (NarrowOwner::*read)() const noexcept = &NarrowOwner::read;
	long long (WideOwner::*add)(long long) const = &WideOwner::add;
	if ((narrow.*read)() != 17) {
		return 1;
	}
	if ((wide.*add)(1LL) != 26LL) {
		return 2;
	}
	int NarrowOwner::*data = &NarrowOwner::value;
	return narrow.*data == 17 ? 0 : 3;
}

int main() {
	NarrowOwner narrow{17};
	WideOwner wide{25};
	return checkFirst(narrow, wide) + checkSecond(narrow, wide);
}
