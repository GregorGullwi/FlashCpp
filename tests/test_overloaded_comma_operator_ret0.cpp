// A member operator, is a real overload: parsing it as a conversion operator
// used to drop both its call and its xvalue result category. C++20 [expr.comma]
// gives an overloaded comma the return type/category of the selected operator,
// so decltype is int&& and forwarding deduction sees a non-reference T.
struct Comma {
	int&& operator,(int) {
		static int storage = 42;
		return static_cast<int&&>(storage);
	}
};

namespace fwd {
template <class T>
int category(T&&) {
	if (__is_same(T, int&)) {
		return 1;
	}
	if (__is_same(T, int)) {
		return 2;
	}
	return 9;
}
}

int main() {
	Comma cr;
	static_assert(__is_same(decltype((cr, 7)), int&&));
	if ((cr, 7) != 42) {
		return 1;
	}
	if (fwd::category((cr, 7)) != 2) {
		return 2;
	}
	return 0;
}
