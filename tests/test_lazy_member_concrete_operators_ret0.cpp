// Concrete operator[] and operator+ members of a class template must materialize
// their lazy receiver targets before lowering so the emitted calls link and run.
struct LazyPayload {
	int small;
	long long wide;
};

template<class T>
struct LazyBox {
	T data[3];
	LazyBox(T a, T b, T c) {
		data[0] = a;
		data[1] = b;
		data[2] = c;
	}
	int operator[](int index) const {
		return static_cast<int>(data[index]);
	}
	LazyPayload operator+(int rhs) const {
		LazyPayload p{static_cast<int>(data[1]) + rhs, static_cast<long long>(data[2]) + rhs};
		return p;
	}
};

int main() {
	LazyBox<short> small(static_cast<short>(1), static_cast<short>(2), static_cast<short>(3));
	LazyBox<long long> wide(static_cast<long long>(4), static_cast<long long>(5), static_cast<long long>(6));
	unsigned char index = 2;
	int sum = small[index] + wide[1];
	LazyPayload p = wide + 7;
	return (sum == 3 + 5 && p.small == 12 && p.wide == 13) ? 0 : 1;
}
