// Published expression results must be independent of declaration order: this
// file mirrors the query regression with reversed member/constructor order and
// different native widths in the nested and template shapes.
int copies = 0;
int moves = 0;

template<typename T>
struct Crate {
	T payload;
	Crate(T v) : payload(v) {}
	Crate(Crate&& other) : payload(static_cast<T&&>(other.payload)) { ++moves; }
	Crate(const Crate& other) : payload(other.payload) { ++copies; }
};

struct Deep {
	long long tail;
	char head;
	Deep(long long t, char h) : tail(t), head(h) {}
};

struct OuterB {
	Deep deep;
	Crate<long long> crate;
	short tag;
	OuterB(long long t, char h, long long c, short g) : deep(t, h), crate(c), tag(g) {}
	OuterB(OuterB&& other) : deep(other.deep), crate(static_cast<Crate<long long>&&>(other.crate)), tag(other.tag) {}
	OuterB(const OuterB& other) : deep(other.deep), crate(other.crate), tag(other.tag) {}
};

struct OuterA {
	short tag;
	Crate<short> crate;
	Deep deep;
	OuterA(short g, short c, long long t, char h) : tag(g), crate(c), deep(t, h) {}
	OuterA(const OuterA& other) : tag(other.tag), crate(other.crate), deep(other.deep) {}
	OuterA(OuterA&& other) : tag(other.tag), crate(static_cast<Crate<short>&&>(other.crate)), deep(other.deep) {}
};

long long select_a(long long left, long long right) { return true ? left : right; }

int main() {
	OuterA first(static_cast<short>(4), static_cast<short>(6), 12LL, static_cast<char>('a'));
	OuterB second(20LL, static_cast<char>('b'), 30LL, static_cast<short>(8));

	Crate<short> copied = first.crate;
	if (copies != 1 || copied.payload != 6) {
		return 1;
	}
	Crate<short> moved = static_cast<Crate<short>&&>(first.crate);
	if (moves != 1 || moved.payload != 6) {
		return 2;
	}
	Crate<long long> wide_copied = second.crate;
	if (copies != 2 || wide_copied.payload != 30LL) {
		return 3;
	}
	Crate<long long> wide_moved = static_cast<Crate<long long>&&>(second.crate);
	if (moves != 2 || wide_moved.payload != 30LL) {
		return 4;
	}
	long long selected = select_a(first.deep.tail, static_cast<long long>(first.tag) + second.deep.tail);
	if (selected != 12LL) {
		return 5;
	}
	long long casted = static_cast<long long>(second.tag) + static_cast<long long>(copied.payload);
	if (casted != 14LL) {
		return 6;
	}
	OuterA returned = first;
	if (copies != 3 || returned.deep.tail != 12LL || returned.tag != 4) {
		return 7;
	}
	return 0;
}
