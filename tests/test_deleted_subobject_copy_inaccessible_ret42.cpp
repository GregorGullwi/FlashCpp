// An inaccessible copy constructor is not callable from the enclosing class,
// so [class.copy.ctor]/6 deletes the enclosing implicit copy constructor.
struct PrivateCopy {
	unsigned long long wide;
	unsigned short narrow;
	PrivateCopy() : wide(0), narrow(0) {}
private:
	PrivateCopy(const PrivateCopy&);
};

struct HoldsPrivate {
	unsigned int head;
	PrivateCopy member;
};

int main() {
	return __is_constructible(HoldsPrivate, const HoldsPrivate&) ? 0 : 42;
}
