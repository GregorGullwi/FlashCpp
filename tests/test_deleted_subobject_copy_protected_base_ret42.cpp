// A protected copy constructor in a base is accessible from the derived class,
// so it must not delete the derived implicit copy constructor. The return value
// is inverted so treating every non-public copy as inaccessible is caught.
struct ProtectedBase {
	unsigned long long wide;
	unsigned short narrow;
	ProtectedBase() : wide(0), narrow(0) {}
protected:
	ProtectedBase(const ProtectedBase&) {}
};

struct Derived : ProtectedBase {
	unsigned int tail;
};

int main() {
	return __is_constructible(Derived, const Derived&) ? 42 : 0;
}
