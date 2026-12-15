// A user-declared move constructor suppresses the subobject's implicit copy
// constructor, which in turn deletes the enclosing class's implicit copy.
struct MoveOnly {
	unsigned long long wide;
	MoveOnly() : wide(0) {}
	MoveOnly(MoveOnly&&) {}
};

struct HoldsMoveOnly {
	unsigned short head;
	MoveOnly member;
};

int main() {
	const bool member_uncopyable = !__is_constructible(MoveOnly, const MoveOnly&);
	const bool enclosing_uncopyable = !__is_constructible(HoldsMoveOnly, const HoldsMoveOnly&);
	return member_uncopyable && enclosing_uncopyable ? 42 : 0;
}
