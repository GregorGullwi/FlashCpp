// A deleted const copy constructor wins the const-referent copy that the
// enclosing class derives from this subobject; the usable mutable overload
// cannot rescue it. This guards the interaction between [class.copy.ctor]/8
// cv derivation and /6 deleted propagation.
struct MixedCopy {
	unsigned long long wide;
	unsigned short narrow;
	MixedCopy() : wide(0), narrow(0) {}
	MixedCopy(MixedCopy&) {}
	MixedCopy(const MixedCopy&) = delete;
};

struct HoldsMixed {
	unsigned int head;
	MixedCopy member;
};

int main() {
	const bool mixed_deleted = !__is_constructible(MixedCopy, const MixedCopy&);
	const bool enclosing_deleted = !__is_constructible(HoldsMixed, const HoldsMixed&);
	return mixed_deleted && enclosing_deleted ? 42 : 0;
}
