namespace left {
template<class T> struct Cell { short member; };
}
constexpr int first = sizeof(left::Cell<int>);

namespace right {
template<class T> struct Cell { long long member; };
}

int main() {
	if (first != 2 || sizeof(right::Cell<int>) != 8 || sizeof(left::Cell<int>) != 2) {
		return 1;
	}
	if (sizeof(right::Cell<char>) != 8 || sizeof(left::Cell<char>) != 2 || sizeof(right::Cell<char>) != 8) {
		return 2;
	}
	return 0;
}
