// A member-pointer callable pattern must publish a canonical environment and
// key its record through that identity. Two parameter lists with the same
// deduced return type are distinct partials, and a constrained member-pointer
// callable keeps its own environment rather than the synthesized `$pattern`
// name. The values below depend on which partial was selected.

struct Owner {
	int field;
	long wide;
};

template <class T>
concept Narrow = sizeof(T) <= sizeof(int);

template <class T>
struct CallableProbe {
	static constexpr int value = 0;
	long marker = 0;
};

template <class T>
struct CallableProbe<T (Owner::*)(int)> {
	static constexpr int value = sizeof(T);
	char marker = 0;
};

template <class T>
struct CallableProbe<T (Owner::*)(long)> {
	static constexpr int value = sizeof(T) + 1;
	short marker = 0;
};

template <Narrow T>
struct NarrowProbe {
	static constexpr int value = 0;
};

template <Narrow T>
struct NarrowProbe<T (Owner::*)(int)> {
	static constexpr int value = 9;
};

static_assert(CallableProbe<short (Owner::*)(int)>::value == sizeof(short));
static_assert(CallableProbe<long (Owner::*)(long)>::value == sizeof(long) + 1);
static_assert(CallableProbe<int>::value == 0);
static_assert(sizeof(CallableProbe<short (Owner::*)(int)>::marker) == sizeof(char));
static_assert(sizeof(CallableProbe<long (Owner::*)(long)>::marker) == sizeof(short));
static_assert(NarrowProbe<short (Owner::*)(int)>::value == 9);
// long long is eight bytes on both LP64 and LLP64, unlike long.
static_assert(NarrowProbe<long long (Owner::*)(int)>::value == 0);

int main() {
	const CallableProbe<short (Owner::*)(int)> narrow;
	const CallableProbe<long (Owner::*)(long)> wide;
	const CallableProbe<int> primary;
	if (narrow.value != sizeof(short) || narrow.marker != 0) {
		return 1;
	}
	if (wide.value != static_cast<int>(sizeof(long)) + 1 || wide.marker != 0) {
		return 2;
	}
	if (primary.value != 0) {
		return 3;
	}
	if (NarrowProbe<short (Owner::*)(int)>::value != 9 || NarrowProbe<long long (Owner::*)(int)>::value != 0) {
		return 4;
	}
	return 0;
}
