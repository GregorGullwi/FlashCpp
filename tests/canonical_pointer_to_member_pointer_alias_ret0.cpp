// Applying `*` to a member-pointer alias or a decltype member pointer builds a
// pointer-to-member-pointer, not another member pointer. The canonical shape
// must carry one object-pointer level whose pointee is a member pointer, so
// __is_pointer and the member-pointer traits disagree on the two shapes.
// Narrow and wide data members and a member function cover both pointer kinds.

struct Holder {
	char narrow;
	long long wide;
	void touch();
};

using NarrowMember = char Holder::*;
using WideMember = long long Holder::*;
using FunctionMember = void (Holder::*)();
using NarrowMemberPointer = NarrowMember*;
using WideMemberPointer = decltype(&Holder::wide)*;

static_assert(!__is_pointer(NarrowMember), "a member pointer is not an object pointer");
static_assert(!__is_pointer(WideMember), "a wide member pointer is not an object pointer");
static_assert(__is_pointer(NarrowMember*), "pointer to an aliased member pointer is a pointer");
static_assert(__is_pointer(NarrowMemberPointer), "alias of pointer to member pointer is a pointer");
static_assert(__is_pointer(WideMemberPointer), "alias of pointer to decltype member pointer is a pointer");
static_assert(__is_pointer(decltype(&Holder::narrow)*), "pointer to decltype member pointer is a pointer");

static_assert(__is_member_object_pointer(NarrowMember), "narrow member object pointer");
static_assert(__is_member_object_pointer(WideMember), "wide member object pointer");
static_assert(__is_member_object_pointer(long long* Holder::*), "member pointer to pointer keeps its shape");
static_assert(!__is_pointer(long long* Holder::*), "member pointer to pointer is not an object pointer");
static_assert(!__is_member_object_pointer(NarrowMember*), "pointer to member pointer is not a member pointer");
static_assert(!__is_member_object_pointer(WideMemberPointer), "pointer to decltype member pointer is not a member pointer");
static_assert(__is_member_function_pointer(FunctionMember), "member function pointer");
static_assert(!__is_member_function_pointer(FunctionMember*), "pointer to member function pointer is not a member function pointer");
static_assert(__is_pointer(FunctionMember*), "pointer to member function pointer is a pointer");

static_assert(__is_scalar(NarrowMember), "member pointer is scalar");
static_assert(__is_scalar(WideMemberPointer), "pointer to member pointer is scalar");
static_assert(__is_constructible(NarrowMemberPointer, NarrowMemberPointer), "pointer to narrow member pointer copy");
static_assert(__is_constructible(WideMemberPointer, WideMemberPointer&), "pointer to wide member pointer from lvalue");
static_assert(__is_assignable(NarrowMemberPointer&, NarrowMemberPointer), "pointer to narrow member pointer assignment");
static_assert(!__is_constructible(WideMember, NarrowMemberPointer), "member pointer cannot come from pointer to member pointer");
static_assert(!__is_assignable(WideMember&, NarrowMemberPointer), "member pointer cannot take pointer to member pointer");

int main() {
	unsigned result = 0;
	if (__is_pointer(NarrowMember*)) {
		result += 1;
	}
	if (__is_pointer(WideMemberPointer)) {
		result += 2;
	}
	if (__is_pointer(decltype(&Holder::narrow)*)) {
		result += 4;
	}
	if (__is_member_object_pointer(NarrowMember) && !__is_member_object_pointer(NarrowMember*)) {
		result += 8;
	}
	if (__is_member_function_pointer(FunctionMember) && !__is_member_function_pointer(FunctionMember*) && __is_pointer(FunctionMember*)) {
		result += 16;
	}
	if (__is_constructible(NarrowMemberPointer, NarrowMemberPointer) && __is_assignable(WideMemberPointer&, WideMemberPointer)) {
		result += 32;
	}
	return result == 63 ? 0 : 1;
}
