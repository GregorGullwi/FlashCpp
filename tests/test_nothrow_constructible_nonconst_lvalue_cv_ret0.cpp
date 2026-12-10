// The cv-qualification of a trait argument must reach the subobject walk. From
// a non-const lvalue a viable throwing M(M&) outranks a noexcept forwarding
// template taking const U&; hardcoding a const source inverts the trait.
template <typename T>
struct throwing_mutable_copy {
	T value;
	throwing_mutable_copy(T v) : value(v) {}
	throwing_mutable_copy(throwing_mutable_copy& other) : value(other.value) {}
	template <typename U> throwing_mutable_copy(const U& other) noexcept : value(other.value) {}
};

struct long_holder {
	throwing_mutable_copy<long long> member;
	long_holder(long long v) : member(v) {}
};

struct short_holder {
	throwing_mutable_copy<short> member;
	short_holder(short v) : member(v) {}
};

static_assert(!__is_nothrow_constructible(long_holder, long_holder&), "non-const lvalue selects the throwing long copy");
static_assert(!__is_nothrow_constructible(short_holder, short_holder&), "non-const lvalue selects the throwing short copy");

int main() {
	long_holder long_source(4294967301LL);
	long_holder long_copy = long_source;
	short_holder short_source(static_cast<short>(17));
	short_holder short_copy = short_source;
	return long_copy.member.value == 4294967301LL && short_copy.member.value == 17 ? 0 : 1;
}
