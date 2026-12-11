// Both copy constructors are deleted: a const lvalue must still diagnose the
// deleted const copy constructor. The mutable deleted overload is a worse
// match, and must not make the construction look viable. This is a guard
// against losing deletion diagnosis after removing the class-wide pre-check;
// the base revision also diagnosed it (at a different source location), so it
// is not a repro of a difference between base and this branch.
struct NoConstCopy {
	unsigned long long wide;
	unsigned short narrow;
	NoConstCopy() : wide(0), narrow(0) {}
	NoConstCopy(NoConstCopy&) = delete;
	NoConstCopy(const NoConstCopy&) = delete;
};

int main() {
	NoConstCopy source;
	const NoConstCopy& const_source = source;
	NoConstCopy copy(const_source);
	return static_cast<int>(copy.wide);
}
