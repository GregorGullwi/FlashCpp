// [class.copy.ctor]/8: a subobject with a user-declared move constructor,
// deleted move constructor, move assignment, or deleted move assignment still
// has an implicitly declared copy constructor, defined as deleted, whose
// referent cv is derived from its own subobjects. Scalar-only such subobjects
// therefore keep the enclosing implicit copy constructor const. The competing
// U& constructor template in each holder wins overload resolution for a
// non-const source only when the implicit copy constructor takes const Outer&;
// with the incorrect Outer& form the non-template copy constructor wins and
// the route marker stays 0. A mutable-copy subobject is a control that must
// still produce Outer&. Native widths, structs and class templates are mixed.

struct MoveOnlyWide {
	long long value;
	MoveOnlyWide() : value(0) {}
	MoveOnlyWide(long long v) : value(v) {}
	MoveOnlyWide(MoveOnlyWide&& other) : value(other.value) {}
};

struct WideHolder {
	MoveOnlyWide member;
	int route;
	WideHolder(long long v) : member(v), route(0) {}
	template <typename U> WideHolder(U&) : route(1) {}
};

struct DeletedMoveNarrow {
	short value;
	DeletedMoveNarrow() : value(0) {}
	DeletedMoveNarrow(short v) : value(v) {}
	DeletedMoveNarrow(DeletedMoveNarrow&&) = delete;
};

struct NarrowHolder {
	DeletedMoveNarrow member;
	int route;
	NarrowHolder(short v) : member(v), route(0) {}
	template <typename U> NarrowHolder(U&) : route(1) {}
};

struct MoveAssignOnly {
	char value;
	MoveAssignOnly() : value(0) {}
	MoveAssignOnly(char v) : value(v) {}
	MoveAssignOnly& operator=(MoveAssignOnly&& other) { value = other.value; return *this; }
};

template <typename T>
struct BoxHolder {
	T member;
	int route;
	BoxHolder(char v) : member(v), route(0) {}
	template <typename U> BoxHolder(U&) : route(1) {}
};

struct DeletedMoveAssign {
	long long value;
	DeletedMoveAssign() : value(0) {}
	DeletedMoveAssign(long long v) : value(v) {}
	DeletedMoveAssign& operator=(DeletedMoveAssign&&) = delete;
};

struct AssignHolder {
	DeletedMoveAssign member;
	int route;
	AssignHolder(long long v) : member(v), route(0) {}
	template <typename U> AssignHolder(U&) : route(1) {}
};

struct MutableCopy {
	short value;
	MutableCopy() : value(0) {}
	MutableCopy(short v) : value(v) {}
	MutableCopy(MutableCopy& other) : value(other.value) {}
};

struct MutableHolder {
	MutableCopy member;
	int route;
	MutableHolder(short v) : member(v), route(0) {}
	template <typename U> MutableHolder(U&) : route(1) {}
};

int main() {
	WideHolder wide(100000000007LL);
	WideHolder wide_copy = wide;
	if (wide_copy.route != 1 || wide_copy.member.value != 0) {
		return 1;
	}

	NarrowHolder narrow(static_cast<short>(7));
	NarrowHolder narrow_copy = narrow;
	if (narrow_copy.route != 1 || narrow_copy.member.value != 0) {
		return 2;
	}

	BoxHolder<MoveAssignOnly> boxed('k');
	BoxHolder<MoveAssignOnly> boxed_copy = boxed;
	if (boxed_copy.route != 1 || boxed_copy.member.value != 0) {
		return 3;
	}

	AssignHolder assigned(4294967301LL);
	AssignHolder assigned_copy = assigned;
	if (assigned_copy.route != 1 || assigned_copy.member.value != 0) {
		return 4;
	}

	MutableHolder mutable_source(static_cast<short>(13));
	MutableHolder mutable_copy = mutable_source;
	if (mutable_copy.route != 0 || mutable_copy.member.value != 13) {
		return 5;
	}
	return 0;
}
