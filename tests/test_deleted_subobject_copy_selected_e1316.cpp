// Selecting the implicit copy constructor of a class whose member has a
// deleted copy must diagnose the deleted copy at the copy expression, using
// the synthesized declaration rather than silently accepting the copy.
struct NoCopyMember {
	unsigned long long wide;
	NoCopyMember() : wide(0) {}
	NoCopyMember(const NoCopyMember&) = delete;
};

struct Enclosing {
	unsigned short head;
	NoCopyMember member;
};

int main() {
	Enclosing source;
	Enclosing copy(source);
	return static_cast<int>(copy.head);
}
