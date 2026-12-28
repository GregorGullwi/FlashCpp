// [temp.deduct.call]/2 and [class.copy.ctor]: a deep chain of distinct by-value
// constructor-template classes stays within bounded native recursion and rejects
// volatile sources at each link. Mixed native widths and a struct payload exercise
// both the trait and direct-construction paths under the normal OS stack limit.

struct Payload {
	short narrow;
	long long wide;
};

#define DEFINE_BYVALUE_LINK(Name) \
	struct Name { \
		Payload state; \
		Name() : state{0, 0} {} \
		template<class U> Name(U from) : state{static_cast<short>(from.state.narrow + 1), from.state.wide + 1} {} \
	};

struct L0 {
	Payload state;
	L0() : state{0, 0} {}
};
DEFINE_BYVALUE_LINK(L1)
DEFINE_BYVALUE_LINK(L2)
DEFINE_BYVALUE_LINK(L3)
DEFINE_BYVALUE_LINK(L4)
DEFINE_BYVALUE_LINK(L5)
DEFINE_BYVALUE_LINK(L6)
DEFINE_BYVALUE_LINK(L7)
DEFINE_BYVALUE_LINK(L8)
DEFINE_BYVALUE_LINK(L9)
DEFINE_BYVALUE_LINK(L10)
DEFINE_BYVALUE_LINK(L11)
DEFINE_BYVALUE_LINK(L12)
DEFINE_BYVALUE_LINK(L13)
DEFINE_BYVALUE_LINK(L14)
DEFINE_BYVALUE_LINK(L15)
DEFINE_BYVALUE_LINK(L16)
DEFINE_BYVALUE_LINK(L17)
DEFINE_BYVALUE_LINK(L18)
DEFINE_BYVALUE_LINK(L19)
DEFINE_BYVALUE_LINK(L20)
DEFINE_BYVALUE_LINK(L21)
DEFINE_BYVALUE_LINK(L22)
DEFINE_BYVALUE_LINK(L23)
DEFINE_BYVALUE_LINK(L24)
DEFINE_BYVALUE_LINK(L25)
DEFINE_BYVALUE_LINK(L26)
DEFINE_BYVALUE_LINK(L27)
DEFINE_BYVALUE_LINK(L28)
DEFINE_BYVALUE_LINK(L29)
DEFINE_BYVALUE_LINK(L30)
DEFINE_BYVALUE_LINK(L31)
DEFINE_BYVALUE_LINK(L32)

static_assert(!__is_constructible(L0, volatile L0&&));
static_assert(__is_constructible(L0, L0&&));
static_assert(!__is_constructible(L8, volatile L8&&));
static_assert(__is_constructible(L8, L8&&));
static_assert(!__is_constructible(L16, volatile L16&&));
static_assert(__is_constructible(L16, L16&&));
static_assert(!__is_constructible(L32, volatile L32&&));
static_assert(__is_constructible(L32, L32&&));
static_assert(!__is_constructible(L32, volatile Payload&&));
static_assert(__is_constructible(L32, Payload));

int main() {
	const L16 half = L16(L15(L14(L13(L12(L11(L10(L9(L8(L7(L6(L5(L4(L3(L2(L1(L0()))))))))))))))));
	const L32 deep = L32(L31(L30(L29(L28(L27(L26(L25(L24(L23(L22(L21(L20(L19(L18(L17(half))))))))))))))));
	if (deep.state.narrow != 32 || deep.state.wide != 32) {
		return 1;
	}
	L32 copied(deep);
	if (copied.state.narrow != 32 || copied.state.wide != 32) {
		return 2;
	}
	return 0;
}
