// Volatile-only and deleted/move-only subobjects also determine the implicit
// copy constructor's referent cv: neither is a const M& copy constructor.
struct VolMember {
	int value;
	VolMember(int v) : value(v) {}
	VolMember(volatile VolMember& other) : value(other.value) {}
};
struct VolOuter {
	VolMember member;
	VolOuter(int v) : member(v) {}
};
struct DeletedConst {
	long long value;
	DeletedConst(long long v) : value(v) {}
	DeletedConst(const DeletedConst&) = delete;
};
struct DeletedConstOuter {
	DeletedConst member;
	DeletedConstOuter(long long v) : member(v) {}
};
struct DeletedMutable {
	short value;
	DeletedMutable(short v) : value(v) {}
	DeletedMutable(DeletedMutable&) = delete;
};
struct DeletedMutableOuter {
	DeletedMutable member;
	DeletedMutableOuter(short v) : member(v) {}
};
struct MoveOnly {
	char value;
	MoveOnly(char v) : value(v) {}
	MoveOnly(MoveOnly&& other) : value(other.value) {}
};
struct MoveOnlyOuter {
	MoveOnly member;
	MoveOnlyOuter(char v) : member(v) {}
};
struct MoveAssignOnly {
	int value;
	MoveAssignOnly(int v) : value(v) {}
	MoveAssignOnly& operator=(MoveAssignOnly&& other) { value = other.value; return *this; }
};
struct MoveAssignOuter {
	MoveAssignOnly member;
	MoveAssignOuter(int v) : member(v) {}
};

static_assert(!__is_constructible(VolOuter, const VolOuter&), "volatile M& is not a const M& copy constructor");
static_assert(__is_constructible(VolOuter, VolOuter&), "non-const source still copies");
static_assert(!__is_constructible(VolOuter, volatile VolOuter&), "mutable referent rejects volatile source");
static_assert(!__is_constructible(DeletedMutableOuter, const DeletedMutableOuter&), "deleted mutable copy member forces a mutable referent");
static_assert(!__is_constructible(MoveOnlyOuter, const MoveOnlyOuter&), "move-only member suppresses the implicit copy");
static_assert(!__is_constructible(MoveAssignOuter, const MoveAssignOuter&), "move assignment suppresses the implicit copy");

int main() {
	VolOuter source(37);
	VolOuter copy = source;
	if (copy.member.value != 37) {
		return 1;
	}
	if (__is_constructible(VolOuter, const VolOuter&) || __is_constructible(VolOuter, volatile VolOuter&)) {
		return 2;
	}
	return 0;
}
