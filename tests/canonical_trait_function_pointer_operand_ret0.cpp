// Function-pointer aliases carry their pointer in the canonical shape, not in
// the flat pointer-level list. Trait operand classification must use that shape:
// a callable pointer is a scalar pointer target for constructibility and
// assignability even though the legacy FunctionPointer category has flat depth 0.
// Mix narrow and wide return/parameter types so a category-only shortcut cannot
// stand in for the canonical pointer shape.

using NarrowFn = char(*)(signed char);
using WideFn = long long(*)(unsigned long long);
using ArrayFn = int(*)(long[3]);

struct Receiver {
	char narrow;
	long long wide;
};

static_assert(__is_pointer(NarrowFn), "a function pointer is a pointer");
static_assert(__is_pointer(WideFn), "a wide function pointer is a pointer");
static_assert(__is_scalar(NarrowFn), "a function pointer is scalar");
static_assert(!__is_pointer(Receiver), "a record is not a pointer");

static_assert(__is_constructible(NarrowFn, NarrowFn), "narrow function pointer copy construction");
static_assert(__is_constructible(NarrowFn, NarrowFn&), "narrow function pointer from lvalue");
static_assert(__is_constructible(WideFn, WideFn), "wide function pointer copy construction");
static_assert(__is_constructible(ArrayFn, ArrayFn), "function pointer with array parameter copy construction");
static_assert(__is_constructible(NarrowFn, decltype(nullptr)), "null pointer constant to function pointer");
static_assert(__is_assignable(NarrowFn&, NarrowFn), "narrow function pointer assignment");
static_assert(__is_assignable(WideFn&, WideFn), "wide function pointer assignment");
static_assert(__is_assignable(NarrowFn&, decltype(nullptr)), "null pointer constant assignment");
static_assert(!__is_constructible(NarrowFn, int), "no function pointer from an integer");
static_assert(!__is_assignable(Receiver&, NarrowFn), "no record assignment from a function pointer");

int main() {
	unsigned result = 0;
	if (__is_constructible(NarrowFn, NarrowFn)) {
		result += 1;
	}
	if (__is_constructible(NarrowFn, NarrowFn&)) {
		result += 2;
	}
	if (__is_constructible(WideFn, WideFn)) {
		result += 4;
	}
	if (__is_constructible(ArrayFn, ArrayFn)) {
		result += 8;
	}
	if (__is_constructible(NarrowFn, decltype(nullptr))) {
		result += 16;
	}
	if (__is_assignable(NarrowFn&, NarrowFn)) {
		result += 32;
	}
	if (__is_assignable(WideFn&, WideFn)) {
		result += 64;
	}
	if (__is_assignable(NarrowFn&, decltype(nullptr))) {
		result += 128;
	}
	if (!__is_constructible(NarrowFn, int)) {
		result += 256;
	}
	return result == 511 ? 0 : 1;
}
