// An alias spelling of a non-copyable class must not hide the deleted copy
// constructor from the enclosing class's implicit copy.
struct DeletedViaAlias {
	unsigned long long wide;
	unsigned short narrow;
	DeletedViaAlias() : wide(0), narrow(0) {}
	DeletedViaAlias(const DeletedViaAlias&) = delete;
};

using Aliased = DeletedViaAlias;

struct HoldsAlias {
	unsigned int head;
	Aliased member;
};

int main() {
	const bool direct = !__is_constructible(DeletedViaAlias, const DeletedViaAlias&);
	const bool through_alias = !__is_constructible(Aliased, const Aliased&);
	const bool enclosing = !__is_constructible(HoldsAlias, const HoldsAlias&);
	return direct && through_alias && enclosing ? 42 : 0;
}
