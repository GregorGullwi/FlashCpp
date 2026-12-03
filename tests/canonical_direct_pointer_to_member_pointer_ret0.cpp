namespace sample {
	struct Holder {
		char narrow;
		long long wide;
		int call(short) const;
	};

	template <class T>
	struct Box {
		T value;
	};
}

using sample::Holder;
using DataMember = char Holder::*;
using ConstDataMember = char Holder::* const;
using ConstThroughAlias = DataMember const;
using DirectPointer = char Holder::**;
using ConstDirectPointer = DirectPointer const;
using MemberOfPointer = long long* Holder::*;
using FunctionMember = int (Holder::*)(short) const;
using Row = double[3];
using RowMember = double (Holder::*)[3];

static_assert(__is_same(char Holder::* const, ConstDataMember));
static_assert(__is_same(ConstThroughAlias, ConstDataMember));
static_assert(!__is_same(const char Holder::*, ConstDataMember));
static_assert(__is_same(char Holder::**, DataMember*));
static_assert(__is_same(DirectPointer, DataMember*));
static_assert(__is_same(ConstDirectPointer, DataMember* const));
static_assert(__is_same(char Holder::* const*, ConstDataMember*));
static_assert(__is_same(char ::sample::Holder::* const* volatile*&, ConstDataMember* volatile*&));
static_assert(!__is_same(char Holder::* const*, DataMember* const));
static_assert(!__is_same(long long Holder::**, MemberOfPointer));
static_assert(__is_same(long long* Holder::*, MemberOfPointer));
static_assert(__is_same(long long* Holder::**, MemberOfPointer*));
static_assert(!__is_pointer(MemberOfPointer));
static_assert(__is_member_object_pointer(MemberOfPointer));
static_assert(__is_same(int (Holder::**)(short) const, FunctionMember*));
static_assert(__is_same(Row Holder::**, double (Holder::**)[3]));
static_assert(__is_same(Row Holder::**, RowMember*));
static_assert(__is_same(long long sample::Box<long long>::**, decltype(&sample::Box<long long>::value)*));
static_assert(!__is_same(long long sample::Box<long long>::**, long long sample::Box<short>::**));

DataMember narrow_member = &Holder::narrow;
char Holder::** global_pointer = &narrow_member;
static_assert(__is_same(decltype(global_pointer), DataMember*));

int main() {
	if (!__is_pointer(char Holder::**) || __is_member_object_pointer(char Holder::**)) {
		return 1;
	}
	if (!__is_constructible(char Holder::**, DataMember*) || !__is_assignable(char Holder::**&, DataMember*)) {
		return 2;
	}
	if (!__is_pointer(int (Holder::**)(short) const) || __is_member_function_pointer(int (Holder::**)(short) const)) {
		return 3;
	}
	char Holder::** local_pointer = &narrow_member;
	static_assert(__is_same(decltype(local_pointer), DataMember*));
	Holder object{'a', 13};
	object.*(*local_pointer) = 'b';
	if (object.*(*global_pointer) != 'b' || object.wide != 13) {
		return 4;
	}
	return 0;
}
