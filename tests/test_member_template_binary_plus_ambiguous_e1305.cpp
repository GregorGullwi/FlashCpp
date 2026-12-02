// Two inherited member template operator+ candidates with equally good
// conversions must be diagnosed as ambiguous rather than binding the first body.
template<class T>
struct LeftAdd {
	template<class V>
	int operator+(V rhs) const {
		return static_cast<int>(rhs) + 1;
	}
};

template<class T>
struct RightAdd {
	template<class V>
	int operator+(V rhs) const {
		return static_cast<int>(rhs) + 2;
	}
};

template<class T>
struct BothAdd : LeftAdd<T>, RightAdd<T> {};

int main() {
	BothAdd<long long> box;
	unsigned char value = 2;
	int result = box + value;
	return result;
}
