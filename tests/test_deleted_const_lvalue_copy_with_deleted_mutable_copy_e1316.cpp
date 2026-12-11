// Both copy constructors are deleted: a const lvalue must still diagnose the
// deleted const copy constructor. The mutable deleted overload is a worse
// match, and must not make the construction look viable.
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
