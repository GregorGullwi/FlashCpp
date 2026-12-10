// Trait evaluation has no initializer expression: the nothrow walk must use the
// same ranked class-level view as a published copy-initialization fact. From a
// const member lvalue the noexcept forwarding template outranks a throwing
// mutable-reference copy constructor declared before it. The old first-match
// helper picked the throwing constructor, so the trait answer inverted.
template <typename T>
struct noexcept_guarded_box {
	T value;
	noexcept_guarded_box(T v) : value(v) {}
	noexcept_guarded_box(noexcept_guarded_box& other) : value(other.value) {}
	template <typename U> noexcept_guarded_box(const U& other) noexcept : value(other.value) {}
};

struct wide_holder {
	noexcept_guarded_box<long long> wide;
	noexcept_guarded_box<short> narrow;
	wide_holder(long long w, short n) : wide(w), narrow(n) {}
};

struct narrow_holder {
	noexcept_guarded_box<int> value;
	narrow_holder(int v) : value(v) {}
};

static_assert(__is_nothrow_constructible(wide_holder, const wide_holder&), "const member lvalues select the noexcept template");
static_assert(__is_nothrow_constructible(narrow_holder, const narrow_holder&), "int member selects the noexcept template");

int main() {
	wide_holder source(4294967301LL, static_cast<short>(9));
	wide_holder copy = source;
	if (copy.wide.value != 4294967301LL || copy.narrow.value != 9) {
		return 1;
	}
	narrow_holder small(31);
	const narrow_holder const_small(37);
	narrow_holder small_copy = const_small;
	return small_copy.value.value == 37 && small.value.value == 31 ? 0 : 2;
}
