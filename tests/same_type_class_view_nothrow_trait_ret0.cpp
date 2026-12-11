// Trait evaluation has no initializer expression: the nothrow walk must use the
// same ranked class-level view as a published copy-initialization fact, with the
// referent cv of the enclosing implicit copy constructor taken from its
// subobjects. A const volatile member copy constructor lets a noexcept template
// win from a const source; a plain const member copy constructor wins the tie
// and is throwing; a mutable-reference member forces the enclosing copy ctor to
// be non-const, so a const source is not constructible at all.
template <typename T>
struct cv_box {
	T value;
	cv_box(T v) : value(v) {}
	cv_box(const volatile cv_box& other) : value(other.value) {}
	template <typename U> cv_box(const U& other) noexcept : value(other.value) {}
};

template <typename T>
struct plain_box {
	T value;
	plain_box(T v) : value(v) {}
	plain_box(const plain_box& other) : value(other.value) {}
	template <typename U> plain_box(const U& other) noexcept : value(other.value) {}
};

template <typename T>
struct mutable_box {
	T value;
	mutable_box(T v) : value(v) {}
	mutable_box(mutable_box& other) : value(other.value) {}
	template <typename U> mutable_box(const U& other) noexcept : value(other.value) {}
};

struct wide_holder {
	cv_box<long long> wide;
	cv_box<short> narrow;
	wide_holder(long long w, short n) : wide(w), narrow(n) {}
};

struct narrow_holder {
	cv_box<int> value;
	narrow_holder(int v) : value(v) {}
};

struct plain_holder {
	plain_box<long long> value;
	plain_holder(long long v) : value(v) {}
};

struct mutable_holder {
	mutable_box<char> value;
	mutable_holder(char v) : value(v) {}
};

static_assert(__is_nothrow_constructible(wide_holder, const wide_holder&), "const volatile member lvalues select the noexcept template");
static_assert(__is_nothrow_constructible(narrow_holder, const narrow_holder&), "int member selects the noexcept template");
static_assert(!__is_nothrow_constructible(plain_holder, const plain_holder&), "const member lvalue selects the throwing const copy ctor");
static_assert(!__is_nothrow_constructible(mutable_holder, mutable_holder&), "non-const member lvalue selects the throwing M(M&)");
static_assert(!__is_constructible(mutable_holder, const mutable_holder&), "mutable member makes the implicit copy ctor non-const");

int main() {
	wide_holder source(4294967301LL, static_cast<short>(9));
	wide_holder copy = source;
	if (copy.wide.value != 4294967301LL || copy.narrow.value != 9) {
		return 1;
	}
	narrow_holder small(31);
	const narrow_holder const_small(37);
	narrow_holder small_copy = const_small;
	plain_holder plain_source(4294967303LL);
	const plain_holder const_plain(4294967305LL);
	plain_holder plain_copy = const_plain;
	mutable_holder mutable_source(static_cast<char>(41));
	mutable_holder mutable_copy = mutable_source;
	if (small_copy.value.value != 37 || small.value.value != 31 || plain_copy.value.value != 4294967305LL ||
		mutable_copy.value.value != 41) {
		return 2;
	}
	return __is_constructible(mutable_holder, const mutable_holder&) || plain_source.value.value != 4294967303LL ? 3 : 0;
}
