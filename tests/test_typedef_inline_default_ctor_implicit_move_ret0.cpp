// A user-declared default constructor does not suppress the implicit move
// constructor or move assignment operator. Only a copy/move ctor, copy/move
// assignment or destructor declaration does that ([class.copy.ctor],
// [class.copy.assign]). A move-only subobject with mixed native widths makes
// the missing implicit move observable.
struct MoveOnlyWide {
	unsigned long long wide;
	unsigned short narrow;
	MoveOnlyWide() : wide(0), narrow(0) {}
	MoveOnlyWide(const MoveOnlyWide&) = delete;
	MoveOnlyWide& operator=(const MoveOnlyWide&) = delete;
	MoveOnlyWide(MoveOnlyWide&& other) : wide(other.wide), narrow(other.narrow) {}
	MoveOnlyWide& operator=(MoveOnlyWide&& other) {
		wide = other.wide;
		narrow = other.narrow;
		return *this;
	}
};

typedef struct MoveWithDefaultCtor {
	unsigned int head;
	MoveOnlyWide value;
	MoveWithDefaultCtor() : head(11), value() {}
} MoveWithDefaultCtor;

int main() {
	const bool move_constructible = __is_constructible(MoveWithDefaultCtor, MoveWithDefaultCtor&&);
	const bool move_assignable = __is_assignable(MoveWithDefaultCtor&, MoveWithDefaultCtor&&);
	MoveWithDefaultCtor source;
	source.value.wide = 1234567ULL;
	source.value.narrow = 13;
	MoveWithDefaultCtor moved(static_cast<MoveWithDefaultCtor&&>(source));
	MoveWithDefaultCtor target;
	target = static_cast<MoveWithDefaultCtor&&>(moved);
	return move_constructible && move_assignable && target.head == 11 &&
		target.value.wide == 1234567ULL && target.value.narrow == 13 ? 0 : 1;
}
