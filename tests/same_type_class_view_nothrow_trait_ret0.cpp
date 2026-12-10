// Trait evaluation has no initializer expression: the nothrow walk must use the
// same ranked class-level view as a published copy-initialization fact. A const
// member lvalue cannot bind a mutable-reference copy constructor, so a noexcept
// forwarding template wins. A non-const member lvalue can: its throwing
// M(M&) must be selected instead of the noexcept template, and the cv of the
// trait argument has to reach the subobject walk for that to be visible.
template <typename T>
struct cv_box {
	T value;
	cv_box(T v) : value(v) {}
	cv_box(const volatile cv_box& other) : value(other.value) {}
	template <typename U> cv_box(const U& other) noexcept : value(other.value) {}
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

struct mutable_holder {
	mutable_box<char> value;
	mutable_holder(char v) : value(v) {}
};

static_assert(__is_nothrow_constructible(wide_holder, const wide_holder&), "const member lvalues select the noexcept template");
static_assert(__is_nothrow_constructible(narrow_holder, const narrow_holder&), "int member selects the noexcept template");
static_assert(!__is_nothrow_constructible(mutable_holder, mutable_holder&), "non-const member lvalue selects the throwing M(M&)");

int main() {
	wide_holder source(4294967301LL, static_cast<short>(9));
	wide_holder copy = source;
	if (copy.wide.value != 4294967301LL || copy.narrow.value != 9) {
		return 1;
	}
	narrow_holder small(31);
	const narrow_holder const_small(37);
	narrow_holder small_copy = const_small;
	mutable_holder mutable_source(static_cast<char>(41));
	mutable_holder mutable_copy = mutable_source;
	return small_copy.value.value == 37 && small.value.value == 31 && mutable_copy.value.value == 41 ? 0 : 2;
}
