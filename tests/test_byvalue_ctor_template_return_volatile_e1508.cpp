// [temp.deduct.call]/2, [class.copy.ctor] and [stmt.return]: a temporary
// constructed by `template<class U> Q(U)` from a volatile Base rvalue deduces
// U = Base, whose copy constructor cannot bind volatile. clang-cl and
// clang++ -std=c++20 reject this.

struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

Q make(volatile Base&& b) {
	return Q(static_cast<volatile Base&&>(b));
}

int main() {
	volatile Base vb;
	Q q = make(static_cast<volatile Base&&>(vb));
	(void)q;
	return 0;
}
