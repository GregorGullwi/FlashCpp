// Literal and qualified static-member expression queries read published
// semantic results instead of reconstructing parser syntax. Mixed native
// widths, structs, templates, ordered callable aliases, and declaration order
// keep scalar literal publication and static-member declarator shapes
// observable on the compiled path.
struct Pair {
	short narrow;
	long long wide;
};

int int_backing = 11;
long long wide_backing = 22;
Pair pair_backing{3, 4};

struct LiteralStaticQueries {
	static int& narrow_ref;
	static long long& wide_ref;
	static Pair& pair_ref;
	static inline Pair pair_object{5, 6};
	static inline const short* short_pointer = nullptr;
	static inline int (*(*callable)[3])[4] = nullptr;
};

int& LiteralStaticQueries::narrow_ref = int_backing;
long long& LiteralStaticQueries::wide_ref = wide_backing;
Pair& LiteralStaticQueries::pair_ref = pair_backing;

struct FirstOrder {
	static inline short small_value = 5;
};

int readFirstOrder() {
	return sizeof(FirstOrder::small_value);
}

struct SecondOrder {
	static inline long long wide_value = 7;
};

int readSecondOrder() {
	return sizeof(SecondOrder::wide_value);
}

template <class T>
struct WidthBox {
	short narrow;
	long long wide;
};


static_assert(sizeof("abc") == 4);
static_assert(sizeof(1) == sizeof(int));
static_assert(sizeof(1LL) == sizeof(long long));
static_assert(sizeof(true) == sizeof(bool));
static_assert(sizeof(LiteralStaticQueries::narrow_ref) == sizeof(int));
static_assert(sizeof(LiteralStaticQueries::wide_ref) == sizeof(long long));
static_assert(sizeof(LiteralStaticQueries::pair_ref) == sizeof(Pair));

int main() {
	bool ok = true;
	ok = ok && sizeof("literal") == 8;
	ok = ok && sizeof(180000000000LL) == sizeof(long long);
	ok = ok && sizeof(0x7fffffff) == sizeof(int);
	ok = ok && sizeof(true) == sizeof(bool);
	ok = ok && readFirstOrder() == sizeof(short);
	ok = ok && readSecondOrder() == sizeof(long long);
	WidthBox<short> narrow_box{2, 31};
	WidthBox<long long> wide_box{4, 37};
	ok = ok && sizeof(narrow_box.wide) == sizeof(long long);
	ok = ok && sizeof(wide_box.narrow) == sizeof(short);
	ok = ok && sizeof(LiteralStaticQueries::narrow_ref) == sizeof(int);
	ok = ok && sizeof(LiteralStaticQueries::wide_ref) == sizeof(long long);
	ok = ok && sizeof(LiteralStaticQueries::pair_ref) == sizeof(Pair);
	ok = ok && sizeof(LiteralStaticQueries::pair_object) == sizeof(Pair);
	ok = ok && LiteralStaticQueries::pair_object.narrow == 5;
	ok = ok && LiteralStaticQueries::pair_object.wide == 6;
	ok = ok && sizeof(LiteralStaticQueries::callable) == sizeof(void*);
	ok = ok && LiteralStaticQueries::short_pointer == nullptr;
	return ok && LiteralStaticQueries::narrow_ref == 11 &&
			LiteralStaticQueries::wide_ref == 22 &&
			LiteralStaticQueries::callable == nullptr
		? 42
		: 0;
}
