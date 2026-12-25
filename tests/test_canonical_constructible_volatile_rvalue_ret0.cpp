// [dcl.init.ref]/5.2 forbids binding an lvalue reference to a volatile-qualified
// type to an rvalue. For `template<class U> P(const U&)`, a volatile-qualified
// rvalue P deduces U = volatile P, so the `const volatile P&` parameter is not
// viable and __is_constructible(P, const volatile P&&) is false. Non-volatile
// rvalues and any cv-qualified lvalue remain constructible.

template<class T> struct Box {
	T data;
	Box() : data{} {}
	template<class U> Box(const U&) : data{} {}
};

struct Payload {
	short narrow;
	long long wide;
};

static_assert(!__is_constructible(Box<short>, const volatile Box<short>&&));
static_assert(!__is_constructible(Box<short>, volatile Box<short>&&));
static_assert(!__is_constructible(Box<long long>, const volatile Box<long long>));
static_assert(!__is_constructible(Box<Payload>, const volatile Box<Payload>&&));
static_assert(__is_constructible(Box<short>, const Box<short>&&));
static_assert(__is_constructible(Box<short>, const volatile Box<short>&));
static_assert(__is_constructible(Box<long long>, Box<long long>));
static_assert(__is_constructible(Box<Payload>, volatile Box<Payload>&));

struct Plain {
	int value;
	Plain() : value(0) {}
	template<class U> Plain(const U&) : value(0) {}
};

static_assert(!__is_constructible(Plain, const volatile Plain&&));
static_assert(!__is_constructible(Plain, volatile Plain&&));
static_assert(!__is_constructible(Plain, const volatile Plain));
static_assert(__is_constructible(Plain, Plain));
static_assert(__is_constructible(Plain, Plain&&));
static_assert(__is_constructible(Plain, const Plain&&));
static_assert(__is_constructible(Plain, Plain&));
static_assert(__is_constructible(Plain, const Plain&));
static_assert(__is_constructible(Plain, volatile Plain&));
static_assert(__is_constructible(Plain, const volatile Plain&));

// Multi-parameter constructor templates must deduce the matched parameter's
// index rather than assuming it is the first template parameter.
template<class U, class V> struct Single {
	U first;
	V second;
	Single() : first{}, second{} {}
	template<class A = int, class B> Single(const B&) : first{}, second{} {}
};

template<class U, class V> struct Multi {
	U first;
	V second;
	Multi() : first{}, second{} {}
	template<class A, class B> Multi(const B&, const A&) : first{}, second{} {}
};

static_assert(!__is_constructible(Single<int, short>, const volatile Single<int, short>&&));
static_assert(!__is_constructible(Single<int, short>, volatile Single<int, short>&&));
static_assert(__is_constructible(Single<int, short>, const Single<int, short>&&));
static_assert(__is_constructible(Single<int, short>, const volatile Single<int, short>&));
static_assert(!__is_constructible(Multi<short, long long>, const volatile Multi<short, long long>&&, Multi<short, long long>&));
static_assert(!__is_constructible(Multi<short, long long>, Multi<short, long long>&, const volatile Multi<short, long long>&&));
static_assert(__is_constructible(Multi<short, long long>, const Multi<short, long long>&&, Multi<short, long long>&));

int main() {
	const int failures =
		(__is_constructible(Plain, const volatile Plain&&) ? 1 : 0) +
		(__is_constructible(Plain, volatile Plain&&) ? 1 : 0) +
		(__is_constructible(Plain, const volatile Plain) ? 1 : 0) +
		(__is_constructible(Plain, Plain) ? 0 : 1) +
		(__is_constructible(Plain, Plain&&) ? 0 : 1) +
		(__is_constructible(Plain, const Plain&&) ? 0 : 1) +
		(__is_constructible(Plain, Plain&) ? 0 : 1) +
		(__is_constructible(Plain, const Plain&) ? 0 : 1) +
		(__is_constructible(Plain, volatile Plain&) ? 0 : 1) +
		(__is_constructible(Plain, const volatile Plain&) ? 0 : 1) +
		(__is_constructible(Box<short>, const volatile Box<short>&&) ? 1 : 0) +
		(__is_constructible(Box<short>, volatile Box<short>&&) ? 1 : 0) +
		(__is_constructible(Box<long long>, const volatile Box<long long>) ? 1 : 0) +
		(__is_constructible(Box<Payload>, const volatile Box<Payload>&&) ? 1 : 0) +
		(__is_constructible(Box<short>, const Box<short>&&) ? 0 : 1) +
		(__is_constructible(Box<short>, const volatile Box<short>&) ? 0 : 1) +
		(__is_constructible(Box<long long>, Box<long long>) ? 0 : 1) +
		(__is_constructible(Box<Payload>, volatile Box<Payload>&) ? 0 : 1) +
		(__is_constructible(Single<int, short>, const volatile Single<int, short>&&) ? 1 : 0) +
		(__is_constructible(Single<int, short>, volatile Single<int, short>&&) ? 1 : 0) +
		(__is_constructible(Single<int, short>, const Single<int, short>&&) ? 0 : 1) +
		(__is_constructible(Single<int, short>, const volatile Single<int, short>&) ? 0 : 1) +
		(__is_constructible(Multi<short, long long>, const volatile Multi<short, long long>&&, Multi<short, long long>&) ? 1 : 0) +
		(__is_constructible(Multi<short, long long>, Multi<short, long long>&, const volatile Multi<short, long long>&&) ? 1 : 0) +
		(__is_constructible(Multi<short, long long>, const Multi<short, long long>&&, Multi<short, long long>&) ? 0 : 1);
	return failures;
}
