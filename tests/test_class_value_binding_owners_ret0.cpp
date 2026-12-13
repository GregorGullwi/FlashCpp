// The same flat zero has different destinations in the two member primaries.
struct PointerOwner {
	template<const short* P> struct Slot {
		short value;
	};
};

struct IntegerOwner {
	template<int N> struct Slot {
		long long value;
	};
};

template<class T, int* P> struct Select {
	char value;
};

template<class T, int* P> struct Select<T*, P> {
	T value;
};

template<int* P> using Selected = Select<long long*, P>;

template<int* P> struct Explicit;
template<> struct Explicit<nullptr> {
	short value;
};

int main() {
	PointerOwner::Slot<nullptr> pointer{3};
	IntegerOwner::Slot<0> integer{7};
	Selected<nullptr> alias{11};
	Select<long long*, nullptr> direct{13};
	Explicit<nullptr> exact{8};
	if (sizeof(alias) != sizeof(long long) || sizeof(direct) != sizeof(alias)) {
		return 1;
	}
	return pointer.value + integer.value + alias.value + direct.value + exact.value == 42 ? 0 : 1;
}
