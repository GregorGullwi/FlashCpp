// [temp.deduct.call]/2 and [class.copy.ctor]: a member initializer calling
// `template<class U> Q(U)` with a volatile Base rvalue deduces U = Base, whose
// copy constructor cannot bind volatile. clang-cl and clang++ -std=c++20
// reject this.

struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

struct Holder {
	Q q;
	Holder(volatile Base&& b) : q(static_cast<volatile Base&&>(b)) {}
};

int main() {
	volatile Base vb;
	Holder h(static_cast<volatile Base&&>(vb));
	(void)h;
	return 0;
}
