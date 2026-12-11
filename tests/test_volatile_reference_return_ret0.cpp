// Returning a volatile member by volatile reference is direct reference binding,
// not initialization by a copy constructor, and must stay well-formed.
struct Payload {
	long long wide;
	unsigned short narrow;

	Payload(long long w, unsigned short n) : wide(w), narrow(n) {}
};

struct Holder {
	volatile Payload member;

	Holder() : member(3LL, 7) {}
};

volatile Payload& get(Holder& holder) {
	return holder.member;
}

int main() {
	Holder holder;
	volatile Payload& ref = get(holder);
	return ref.wide == 3LL && ref.narrow == 7 ? 0 : 1;
}
