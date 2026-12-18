// Conversion-function template targets that are pointers to members must keep
// distinct owner identities across mixed owner template arguments, record
// owners, member-function pointers and alternate conversion-probe order.
// This behavior guard passes on base 0de42c94 and branch; the transactional
// probe rollback and cache collision protections are pinned by the
// FrontendContextTests doctests and the member-pointer mangling fixtures.

struct PairOwnerTarget {
	int first;
};

template <class T>
struct OwnerRecord {
	T value;
};

struct ForwardOrderSource {
	template <class T>
	operator T() const {
		return T{};
	}
};

struct ReverseOrderSource {
	template <class T>
	operator T() const {
		return T{};
	}
};

using ShortMemberPtr = int OwnerRecord<short>::*;
using IntMemberPtr = int OwnerRecord<int>::*;
using WideMemberPtr = int OwnerRecord<long long>::*;
using PairMemberPtr = int OwnerRecord<PairOwnerTarget>::*;
using IntMemberFunctionPtr = int (OwnerRecord<int>::*)();

struct ShortMemberSelection {
	char value;
};

struct IntMemberSelection {
	short value;
};

struct WideMemberSelection {
	int value;
};

struct PairMemberSelection {
	long long value;
};

struct IntMemberFunctionSelection {
	char value[7];
};

struct EllipsisSelection {
	long long value;
};

ShortMemberSelection select_short_member(ShortMemberPtr);
EllipsisSelection select_short_member(...);
IntMemberSelection select_int_member(IntMemberPtr);
EllipsisSelection select_int_member(...);
WideMemberSelection select_wide_member(WideMemberPtr);
EllipsisSelection select_wide_member(...);
PairMemberSelection select_pair_member(PairMemberPtr);
EllipsisSelection select_pair_member(...);
IntMemberFunctionSelection select_int_member_function(IntMemberFunctionPtr);
EllipsisSelection select_int_member_function(...);

static_assert(__is_same(decltype(select_short_member(ForwardOrderSource{})), ShortMemberSelection));
static_assert(__is_same(decltype(select_int_member(ForwardOrderSource{})), IntMemberSelection));
static_assert(__is_same(decltype(select_wide_member(ForwardOrderSource{})), WideMemberSelection));
static_assert(__is_same(decltype(select_pair_member(ForwardOrderSource{})), PairMemberSelection));
static_assert(__is_same(decltype(select_int_member_function(ForwardOrderSource{})), IntMemberFunctionSelection));
static_assert(__is_same(decltype(select_int_member_function(ReverseOrderSource{})), IntMemberFunctionSelection));
static_assert(__is_same(decltype(select_pair_member(ReverseOrderSource{})), PairMemberSelection));
static_assert(__is_same(decltype(select_wide_member(ReverseOrderSource{})), WideMemberSelection));
static_assert(__is_same(decltype(select_int_member(ReverseOrderSource{})), IntMemberSelection));
static_assert(__is_same(decltype(select_short_member(ReverseOrderSource{})), ShortMemberSelection));

int main() {
	ForwardOrderSource forward;
	ShortMemberPtr short_member = forward;
	IntMemberPtr int_member = forward;
	WideMemberPtr wide_member = forward;
	PairMemberPtr pair_member = forward;
	IntMemberFunctionPtr member_function = forward;
	if (short_member != nullptr || int_member != nullptr || wide_member != nullptr || pair_member != nullptr || member_function != nullptr) {
		return 1;
	}
	ReverseOrderSource reverse;
	IntMemberFunctionPtr reversed_member_function = reverse;
	PairMemberPtr reversed_pair_member = reverse;
	WideMemberPtr reversed_wide_member = reverse;
	IntMemberPtr reversed_int_member = reverse;
	ShortMemberPtr reversed_short_member = reverse;
	if (reversed_member_function != nullptr || reversed_pair_member != nullptr || reversed_wide_member != nullptr ||
		reversed_int_member != nullptr || reversed_short_member != nullptr) {
		return 2;
	}
	if (sizeof(select_short_member(forward)) != sizeof(ShortMemberSelection) ||
		sizeof(select_int_member(forward)) != sizeof(IntMemberSelection) ||
		sizeof(select_wide_member(forward)) != sizeof(WideMemberSelection) ||
		sizeof(select_pair_member(forward)) != sizeof(PairMemberSelection) ||
		sizeof(select_int_member_function(forward)) != sizeof(IntMemberFunctionSelection) ||
		sizeof(select_short_member(reverse)) != sizeof(ShortMemberSelection) ||
		sizeof(select_int_member(reverse)) != sizeof(IntMemberSelection) ||
		sizeof(select_wide_member(reverse)) != sizeof(WideMemberSelection) ||
		sizeof(select_pair_member(reverse)) != sizeof(PairMemberSelection) ||
		sizeof(select_int_member_function(reverse)) != sizeof(IntMemberFunctionSelection)) {
		return 3;
	}
	return 42;
}
