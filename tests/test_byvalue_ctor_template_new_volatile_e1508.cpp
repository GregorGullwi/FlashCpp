// [temp.deduct.call]/2, [class.copy.ctor] and [expr.new]: a new-expression
// calling `template<class U> Q(U)` with a volatile Base rvalue deduces U = Base,
// whose copy constructor cannot bind volatile. clang-cl and clang++ -std=c++20
// reject this.

struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

int main() {
	volatile Base vb;
	Q* p = new Q(static_cast<volatile Base&&>(vb));
	(void)p;
	return 0;
}
