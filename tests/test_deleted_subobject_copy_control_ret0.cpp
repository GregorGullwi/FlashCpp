// Control: a member with a usable copy constructor must not delete the
// enclosing implicit copy constructor. The return value is inverted relative to
// the regressions so a false positive in either direction is caught.
struct Copyable {
	unsigned long long wide;
	unsigned short narrow;
	Copyable() : wide(0), narrow(0) {}
	Copyable(const Copyable&) {}
};

struct HoldsCopyable {
	unsigned int head;
	Copyable member;
};

int main() {
	const bool member_ok = __is_constructible(Copyable, const Copyable&);
	const bool enclosing_ok = __is_constructible(HoldsCopyable, const HoldsCopyable&);
	return member_ok && enclosing_ok ? 0 : 42;
}
