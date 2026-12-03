// A nested anonymous union cluster keeps one active variant per declared group.
// Two values that differ only in whether the inner group or the outer group owns
// the active variant must stay distinct structural NTTP identities, even when
// the selected variants have the same declared type and the same stored bytes.
// Scalar variants already keep their group key; struct variants must compose the
// outer group's selection with the initialization of the struct variant's fields.
struct Wide {
	long long wide;
	short tag;
};

struct Carrier {
	unsigned char before;
	union {
		union {
			int inner_int;
			long long inner_wide;
			Wide inner_record;
		};
		int outer_int;
		long long outer_wide;
		Wide outer_record;
	};
	unsigned short after;
};

constexpr Carrier make_inner_int() {
	Carrier value{};
	value.before = 0x11;
	value.inner_int = 1234567;
	value.after = 0x3333;
	return value;
}

constexpr Carrier make_outer_int() {
	Carrier value{};
	value.before = 0x11;
	value.outer_int = 1234567;
	value.after = 0x3333;
	return value;
}

constexpr Carrier make_inner_wide() {
	Carrier value{};
	value.before = 0x11;
	value.inner_wide = 1234567890123LL;
	value.after = 0x3333;
	return value;
}

constexpr Carrier make_outer_wide() {
	Carrier value{};
	value.before = 0x11;
	value.outer_wide = 1234567890123LL;
	value.after = 0x3333;
	return value;
}

constexpr Carrier make_inner_record() {
	Carrier value{};
	value.before = 0x11;
	value.inner_record.wide = 1234567890123LL;
	value.inner_record.tag = 0x4444;
	value.after = 0x3333;
	return value;
}

constexpr Carrier make_outer_record() {
	Carrier value{};
	value.before = 0x11;
	value.outer_record.wide = 1234567890123LL;
	value.outer_record.tag = 0x4444;
	value.after = 0x3333;
	return value;
}

constexpr Carrier inner_int = make_inner_int();
constexpr Carrier outer_int = make_outer_int();
constexpr Carrier inner_wide = make_inner_wide();
constexpr Carrier outer_wide = make_outer_wide();
constexpr Carrier inner_record = make_inner_record();
constexpr Carrier outer_record = make_outer_record();

template<Carrier Value>
struct Tag {
	static constexpr int value = 0;
};

template<>
struct Tag<inner_int> {
	static constexpr int value = 1;
};

template<>
struct Tag<outer_int> {
	static constexpr int value = 2;
};

template<>
struct Tag<inner_wide> {
	static constexpr int value = 3;
};

template<>
struct Tag<outer_wide> {
	static constexpr int value = 4;
};

template<>
struct Tag<inner_record> {
	static constexpr int value = 5;
};

template<>
struct Tag<outer_record> {
	static constexpr int value = 6;
};

static_assert(Tag<inner_int>::value == 1);
static_assert(Tag<outer_int>::value == 2);
static_assert(Tag<inner_wide>::value == 3);
static_assert(Tag<outer_wide>::value == 4);
static_assert(Tag<inner_record>::value == 5);
static_assert(Tag<outer_record>::value == 6);
static_assert(!__is_same(Tag<inner_int>, Tag<outer_int>));
static_assert(!__is_same(Tag<inner_wide>, Tag<outer_wide>));
static_assert(!__is_same(Tag<inner_record>, Tag<outer_record>));
static_assert(!__is_same(Tag<inner_record>, Tag<inner_int>));
static_assert(!__is_same(Tag<outer_record>, Tag<outer_int>));

template<class A, class B>
struct Same {
	static constexpr bool value = false;
};

template<class A>
struct Same<A, A> {
	static constexpr bool value = true;
};

static_assert(!Same<Tag<inner_record>, Tag<outer_record>>::value);
static_assert(!__is_same(Tag<Carrier{}>, Tag<inner_record>));
static_assert(!__is_same(Tag<Carrier{}>, Tag<outer_record>));

int main() {
	if (inner_int.before != 0x11 || inner_int.after != 0x3333 || inner_int.inner_int != 1234567) {
		return 1;
	}
	if (outer_int.before != 0x11 || outer_int.after != 0x3333 || outer_int.outer_int != 1234567) {
		return 2;
	}
	return Tag<inner_record>::value == 5 && Tag<outer_record>::value == 6 ? 0 : 3;
}
