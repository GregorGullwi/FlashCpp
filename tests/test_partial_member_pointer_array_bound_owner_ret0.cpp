// Two partials differing only in a member-pointer array bound, and another
// pair differing only in the member-pointer owner, must select the partial
// whose declared shape matches. The value and the marker width make the
// selected partial observable, and the element types mix native widths. Each
// selected body also holds an interleaved pointer/array member built from the
// deduced element type, so the flat projection used by sizeof and subscript
// lowering is exercised alongside the partial selection.

struct SmallOwner {
	int value;
};

struct WideOwner {
	long long value;
};

template <class T>
struct BoundOwnerProbe {
	static constexpr int value = 0;
	long marker = 0;
};

template <class T>
struct BoundOwnerProbe<T (SmallOwner::*)[3]> {
	static_assert(sizeof(T) == sizeof(int));
	static constexpr int value = 3;
	char marker = 0;
	T (*cells[2])[4];
};

template <class T>
struct BoundOwnerProbe<T (SmallOwner::*)[5]> {
	static_assert(sizeof(T) == sizeof(long long));
	static constexpr int value = 5;
	short marker = 0;
	T (*cells[3])[5];
};

template <class T>
struct BoundOwnerProbe<T (WideOwner::*)[3]> {
	static_assert(sizeof(T) == sizeof(short));
	static constexpr int value = 7;
	int marker = 0;
	T (*cells[4])[2];
};

using NarrowBound = BoundOwnerProbe<int (SmallOwner::*)[3]>;
using WideBound = BoundOwnerProbe<long long (SmallOwner::*)[5]>;
using OtherOwner = BoundOwnerProbe<short (WideOwner::*)[3]>;
using Primary = BoundOwnerProbe<int>;

static_assert(NarrowBound::value == 3);
static_assert(WideBound::value == 5);
static_assert(OtherOwner::value == 7);
static_assert(Primary::value == 0);
static_assert(sizeof(NarrowBound::marker) == sizeof(char));
static_assert(sizeof(WideBound::marker) == sizeof(short));
static_assert(sizeof(OtherOwner::marker) == sizeof(int));

int main() {
	const NarrowBound narrow;
	const WideBound wide;
	const OtherOwner other;
	if (narrow.value != 3 || narrow.marker != 0 || sizeof(narrow.marker) != sizeof(char)) {
		return 1;
	}
	if (wide.value != 5 || wide.marker != 0 || sizeof(wide.marker) != sizeof(short)) {
		return 2;
	}
	if (other.value != 7 || other.marker != 0 || sizeof(other.marker) != sizeof(int)) {
		return 3;
	}
	if (Primary::value != 0) {
		return 4;
	}
	if (sizeof(narrow.cells) != 2 * sizeof(int*) || sizeof(*narrow.cells[0]) != 4 * sizeof(int)) {
		return 5;
	}
	if (sizeof(wide.cells) != 3 * sizeof(long long*) || sizeof(*wide.cells[0]) != 5 * sizeof(long long)) {
		return 6;
	}
	if (sizeof(other.cells) != 4 * sizeof(short*) || sizeof(*other.cells[0]) != 2 * sizeof(short)) {
		return 7;
	}
	return 0;
}
