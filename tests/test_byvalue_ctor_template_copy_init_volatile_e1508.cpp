// [temp.deduct.call]/2 and [class.copy.ctor]: copy-initialization through
// `template<class U> Q(U)` deduces U = Base from a volatile Base rvalue, but
// initializing the by-value Base parameter requires a copy constructor able
// to bind volatile. clang-cl and clang++ -std=c++20 reject this.

struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

int main() {
	volatile Base vb;
	Q q = static_cast<volatile Base&&>(vb);
	(void)q;
	return 0;
}
