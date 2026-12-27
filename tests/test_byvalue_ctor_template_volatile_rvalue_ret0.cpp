// [temp.deduct.call]/2 and /4: a by-value constructor-template parameter `U`
// deduces U = Base from a cv-qualified Base argument (top-level cv is stripped).
// Initializing that Base parameter from a volatile source needs a copy
// constructor able to bind volatile, which `Base(const Base&)` cannot do.
// Non-volatile sources remain constructible.

struct Base {};

struct T {
	T() {}
	template<class U> T(U) {}
};

static_assert(!__is_constructible(T, volatile Base));
static_assert(!__is_constructible(T, volatile Base&&));
static_assert(!__is_constructible(T, volatile Base&));
static_assert(!__is_constructible(T, const volatile Base));
static_assert(!__is_constructible(T, const volatile Base&&));
static_assert(!__is_constructible(T, const volatile Base&));
static_assert(__is_constructible(T, Base));
static_assert(__is_constructible(T, Base&&));
static_assert(__is_constructible(T, Base&));
static_assert(__is_constructible(T, const Base));
static_assert(__is_constructible(T, const Base&&));
static_assert(__is_constructible(T, const Base&));

struct Payload {
	short narrow;
	long long wide;
};

template<class Field> struct ByValue {
	Field field;
	ByValue() : field{} {}
	template<class U> ByValue(U) : field{} {}
};

static_assert(!__is_constructible(ByValue<short>, volatile ByValue<short>&&));
static_assert(!__is_constructible(ByValue<short>, const volatile ByValue<short>&&));
static_assert(!__is_constructible(ByValue<long long>, volatile ByValue<long long>));
static_assert(!__is_constructible(ByValue<Payload>, const volatile ByValue<Payload>&&));
static_assert(!__is_constructible(ByValue<Payload>, volatile Payload&&));
static_assert(__is_constructible(ByValue<short>, ByValue<short>&&));
static_assert(__is_constructible(ByValue<short>, const ByValue<short>&&));
static_assert(__is_constructible(ByValue<short>, ByValue<short>&));
static_assert(__is_constructible(ByValue<long long>, const ByValue<long long>&));
static_assert(__is_constructible(ByValue<Payload>, Payload));
static_assert(__is_constructible(ByValue<Payload>, const Payload&));

int main() {
	const int failures =
		(__is_constructible(T, volatile Base) ? 1 : 0) +
		(__is_constructible(T, volatile Base&&) ? 1 : 0) +
		(__is_constructible(T, volatile Base&) ? 1 : 0) +
		(__is_constructible(T, const volatile Base) ? 1 : 0) +
		(__is_constructible(T, const volatile Base&&) ? 1 : 0) +
		(__is_constructible(T, const volatile Base&) ? 1 : 0) +
		(__is_constructible(T, Base) ? 0 : 1) +
		(__is_constructible(T, Base&&) ? 0 : 1) +
		(__is_constructible(T, Base&) ? 0 : 1) +
		(__is_constructible(T, const Base) ? 0 : 1) +
		(__is_constructible(T, const Base&&) ? 0 : 1) +
		(__is_constructible(T, const Base&) ? 0 : 1) +
		(__is_constructible(ByValue<short>, volatile ByValue<short>&&) ? 1 : 0) +
		(__is_constructible(ByValue<short>, const volatile ByValue<short>&&) ? 1 : 0) +
		(__is_constructible(ByValue<long long>, volatile ByValue<long long>) ? 1 : 0) +
		(__is_constructible(ByValue<Payload>, const volatile ByValue<Payload>&&) ? 1 : 0) +
		(__is_constructible(ByValue<Payload>, volatile Payload&&) ? 1 : 0) +
		(__is_constructible(ByValue<short>, ByValue<short>&&) ? 0 : 1) +
		(__is_constructible(ByValue<short>, const ByValue<short>&&) ? 0 : 1) +
		(__is_constructible(ByValue<short>, ByValue<short>&) ? 0 : 1) +
		(__is_constructible(ByValue<long long>, const ByValue<long long>&) ? 0 : 1) +
		(__is_constructible(ByValue<Payload>, Payload) ? 0 : 1) +
		(__is_constructible(ByValue<Payload>, const Payload&) ? 0 : 1);
	return failures;
}
