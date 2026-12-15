// A protected copy constructor on a data member is not accessible from the
// enclosing class, so [class.copy.ctor]/6 deletes the enclosing implicit copy.
struct ProtectedMember {
	unsigned long long wide;
	unsigned short narrow;
	ProtectedMember() : wide(0), narrow(0) {}
protected:
	ProtectedMember(const ProtectedMember&) {}
};

struct HoldsProtected {
	unsigned int head;
	ProtectedMember member;
};

int main() {
	return __is_constructible(HoldsProtected, const HoldsProtected&) ? 0 : 42;
}
