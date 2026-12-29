// [dcl.init]/17.6.1 and [temp.deduct.call]/2: a prvalue of the same
// cv-unqualified class directly initializes a deduced by-value parameter
// (guaranteed copy elision), even when its copy and move constructors are
// deleted. Glvalues and xvalues still need a usable copy/move constructor, so
// constructibility traits with declval<NoCopy>() xvalues remain false.

struct Payload {
	short narrow;
	long long wide;
};

struct NoCopy {
	Payload payload;
	NoCopy() : payload{static_cast<short>(3), 40LL} {}
	NoCopy(const NoCopy&) = delete;
	NoCopy(NoCopy&&) = delete;
};

NoCopy makeNoCopy() {
	return NoCopy();
}

struct Q {
	short narrow;
	long long wide;
	Q() : narrow(0), wide(0) {}
	template<class U> Q(U from) : narrow(from.payload.narrow), wide(from.payload.wide) {}
};

struct Holder {
	Q q;
	Holder() : q(makeNoCopy()) {}
};

static_assert(!__is_constructible(Q, NoCopy)); // declval<NoCopy>() is an xvalue, not a prvalue
static_assert(!__is_constructible(Q, NoCopy&));
static_assert(!__is_constructible(Q, NoCopy&&));
static_assert(!__is_constructible(Q, const NoCopy&));

Q makeQ() {
	return Q(makeNoCopy());
}

int main() {
	Q copy_init = makeNoCopy();
	Q direct_init(makeNoCopy());
	Holder holder;
	Q* heap = new Q(makeNoCopy());
	Q from_return = makeQ();

	const bool ok = copy_init.narrow == 3 && copy_init.wide == 40LL &&
		direct_init.narrow == 3 && direct_init.wide == 40LL &&
		holder.q.narrow == 3 && holder.q.wide == 40LL &&
		heap->narrow == 3 && heap->wide == 40LL &&
		from_return.narrow == 3 && from_return.wide == 40LL &&
		!__is_constructible(Q, NoCopy&) && !__is_constructible(Q, NoCopy&&) && !__is_constructible(Q, const NoCopy&);
	delete heap;
	return ok ? 0 : 1;
}
