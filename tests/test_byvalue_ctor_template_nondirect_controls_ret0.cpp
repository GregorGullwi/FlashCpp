// [temp.deduct.call]/2, [dcl.init.ref]/5.2 and [class.copy.ctor]: non-direct
// initialization through deduced constructor-template parameters remains valid
// when the deduced by-value parameter is copy-initializable from the source,
// when the parameter is a reference or forwarding reference that binds the
// source, or when the deduced class provides a volatile-binding copy ctor.

struct Payload {
	short tag;
	long long weight;
	Payload() : tag(0), weight(0) {}
	Payload(short t, long long w) : tag(t), weight(w) {}
};

struct VolatileCopy {
	short tag;
	long long weight;
	VolatileCopy() : tag(0), weight(0) {}
	VolatileCopy(const volatile VolatileCopy& other) : tag(other.tag), weight(other.weight) {}
};

struct ByValue {
	long long value;
	ByValue() : value(0) {}
	template<class U> ByValue(U from) : value(static_cast<long long>(from.tag) + from.weight) {}
};

struct ConstRef {
	int value;
	ConstRef() : value(0) {}
	template<class U> ConstRef(const U& from) : value(from.tag + static_cast<int>(from.weight)) {}
};

struct Forwarding {
	int value;
	Forwarding() : value(0) {}
	template<class U> Forwarding(U&& from) : value(static_cast<int>(from.tag) + static_cast<int>(from.weight)) {}
};

struct VolatileSource {
	short tag;
	long long weight;
	VolatileSource() : tag(0), weight(0) {}
	VolatileSource(const volatile VolatileSource& other) : tag(other.tag), weight(other.weight) {}
	VolatileSource(volatile VolatileSource&& other) : tag(other.tag), weight(other.weight) {}
};

struct CopiesVolatile {
	long long value;
	CopiesVolatile() : value(0) {}
	template<class U> CopiesVolatile(U from) : value(static_cast<long long>(from.tag) + from.weight) {}
};

struct Holder {
	ByValue by_value;
	ConstRef const_ref;
	Forwarding forwarding;
	CopiesVolatile copies_volatile;
	Holder(Payload& p, const Payload& cp, volatile Payload& vp, volatile VolatileSource& vs)
		: by_value(p), const_ref(cp), forwarding(static_cast<volatile Payload&&>(vp)),
		  copies_volatile(static_cast<volatile VolatileSource&&>(vs)) {}
};

ByValue makeByValue(Payload& p) {
	return ByValue(p);
}

Forwarding makeForwarding(volatile Payload&& vp) {
	return Forwarding(static_cast<volatile Payload&&>(vp));
}

int main() {
	Payload p(static_cast<short>(3), 40LL);
	Payload cp(static_cast<short>(5), 60LL);
	volatile Payload vp(static_cast<short>(7), 80LL);
	volatile VolatileSource vs;
	vs.tag = static_cast<short>(9);
	vs.weight = 100LL;

	ByValue a = p;
	ByValue b = static_cast<Payload&&>(p);
	ConstRef c = static_cast<const Payload&&>(cp);
	Forwarding d = static_cast<volatile Payload&&>(vp);
	CopiesVolatile e = static_cast<volatile VolatileSource&&>(vs);
	Holder h(p, cp, vp, vs);
	ByValue* heap = new ByValue(static_cast<Payload&&>(p));
	Forwarding* heap_fwd = new Forwarding(static_cast<volatile Payload&&>(vp));
	ByValue ret = makeByValue(p);
	Forwarding ret_fwd = makeForwarding(static_cast<volatile Payload&&>(vp));

	const bool ok = a.value == 43 && b.value == 43 && c.value == 65 && d.value == 87 &&
		e.value == 109 && h.by_value.value == 43 && h.const_ref.value == 65 &&
		h.forwarding.value == 87 && h.copies_volatile.value == 109 &&
		heap->value == 43 && heap_fwd->value == 87 && ret.value == 43 && ret_fwd.value == 87;
	delete heap;
	delete heap_fwd;
	return ok ? 0 : 1;
}
