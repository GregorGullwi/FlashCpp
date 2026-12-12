namespace east {
template<class T, class U = T, int N = 2>
struct Storage { U values[N]; };
}

namespace west {
template<class T, class U = long long, int N = 3>
struct Storage { U values[N]; };
}

struct First : east::Storage<int> {};
struct Second : west::Storage<int> {};
struct Repeat : east::Storage<int> {};
struct Explicit : west::Storage<int, long long, 3> {};

template<class T> using EastAlias = east::Storage<T>;
template<class T> using Forward = EastAlias<T>;
struct ViaAlias : Forward<int> {};
template<class T> struct Replay : west::Storage<T> {};

int main() {
	if (sizeof(First) != 2 * sizeof(int) || sizeof(Repeat) != sizeof(First)) {
		return 1;
	}
	if (sizeof(Second) != 3 * sizeof(long long) || sizeof(Explicit) != sizeof(Second)) {
		return 2;
	}
	if (sizeof(ViaAlias) != sizeof(First) || sizeof(Replay<int>) != sizeof(Second)) {
		return 3;
	}
	return 42;
}
