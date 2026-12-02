// A member-pointer spine with a non-pointer component (an array bound here)
// publishes a canonical pattern environment. The returned value and the marker
// schema come from the selected partial's environment-keyed record.

struct Owner {
	int field;
};

template <class T>
struct MemberArrayProbe {
	static constexpr int value = 0;
	long marker = 0;
};

template <class T>
struct MemberArrayProbe<T (Owner::*)[3]> {
	static constexpr int value = 1;
	char marker = 0;
};

using IntegerArray = MemberArrayProbe<int (Owner::*)[3]>;
using WideArray = MemberArrayProbe<long long (Owner::*)[3]>;

static_assert(IntegerArray::value == 1);
static_assert(WideArray::value == 1);
static_assert(sizeof(IntegerArray::marker) == sizeof(char));

int main() {
	const IntegerArray integer;
	const WideArray wide;
	if (integer.value != 1 || integer.marker != 0) {
		return 1;
	}
	if (wide.value != 1 || wide.marker != 0) {
		return 2;
	}
	return 0;
}
