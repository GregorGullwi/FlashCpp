// [class.copy.ctor]/6: a member with a deleted copy constructor deletes the
// enclosing implicit copy constructor. Mixed native widths keep the layout
// from accidentally making the enclosing type trivially copyable.
struct NoCopyMember {
	unsigned long long wide;
	unsigned short narrow;
	NoCopyMember() : wide(0), narrow(0) {}
	NoCopyMember(const NoCopyMember&) = delete;
};

struct Enclosing {
	unsigned int head;
	NoCopyMember member;
};

int main() {
	return __is_constructible(Enclosing, const Enclosing&) ? 0 : 42;
}
