// A member pointer is canonical depth zero with a member-pointer pointee, while
// the flat projection still carries one pointer level; a pointer to a member
// pointer is canonical depth one. Trait operands must classify both from the
// canonical shape, not from the flat depth or the owner spelling. Narrow and
// wide member types and an embedded record keep the shape check structural.

struct Cell {
	char narrow;
	long long wide;
};

using NarrowMember = char Cell::*;
using WideMember = long long Cell::*;
using NarrowMemberPointer = decltype(&Cell::narrow)*;
using WideMemberPointer = decltype(&Cell::wide)*;

static_assert(!__is_pointer(NarrowMember), "a member pointer is not an object pointer");
static_assert(__is_member_object_pointer(NarrowMember), "member object pointer identity");
static_assert(__is_member_object_pointer(WideMember), "wide member object pointer identity");
static_assert(__is_pointer(NarrowMemberPointer), "pointer to member pointer is a pointer");
static_assert(!__is_member_object_pointer(NarrowMemberPointer), "pointer to member pointer is not a member pointer");
static_assert(__is_scalar(NarrowMember), "member pointer is scalar");
static_assert(__is_scalar(WideMemberPointer), "pointer to member pointer is scalar");

static_assert(__is_constructible(NarrowMember, NarrowMember), "narrow member pointer copy construction");
static_assert(__is_constructible(WideMember, WideMember&), "wide member pointer construction from lvalue");
static_assert(__is_constructible(NarrowMemberPointer, NarrowMemberPointer), "pointer to narrow member pointer copy construction");
static_assert(__is_constructible(WideMemberPointer, WideMemberPointer&), "pointer to wide member pointer construction from lvalue");
static_assert(__is_assignable(NarrowMember&, NarrowMember), "narrow member pointer assignment");
static_assert(__is_assignable(WideMember&, WideMember), "wide member pointer assignment");
static_assert(__is_assignable(NarrowMemberPointer&, NarrowMemberPointer), "pointer to member pointer assignment");
static_assert(!__is_constructible(WideMember, NarrowMemberPointer), "no member pointer from pointer to member pointer");
static_assert(!__is_assignable(WideMember&, NarrowMember), "narrow member cannot be assigned to wide member pointer");

int main() {
	unsigned result = 0;
	if (__is_constructible(NarrowMember, NarrowMember)) {
		result += 1;
	}
	if (__is_constructible(WideMember, WideMember&)) {
		result += 2;
	}
	if (__is_constructible(NarrowMemberPointer, NarrowMemberPointer)) {
		result += 4;
	}
	if (__is_constructible(WideMemberPointer, WideMemberPointer&)) {
		result += 8;
	}
	if (__is_assignable(NarrowMember&, NarrowMember)) {
		result += 16;
	}
	if (__is_assignable(WideMember&, WideMember)) {
		result += 32;
	}
	if (__is_assignable(NarrowMemberPointer&, NarrowMemberPointer)) {
		result += 64;
	}
	return result == 127 ? 0 : 1;
}
