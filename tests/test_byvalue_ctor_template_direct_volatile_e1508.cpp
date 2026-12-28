// [temp.deduct.call]/2 and [class.copy.ctor]: direct initialization through a
// by-value constructor template still requires the deduced parameter type to be
// copy-initializable from the source. `template<class U> Q(U)` deduces U = Base
// from a volatile Base rvalue (top-level cv is stripped), but Base's
// `const Base&` copy constructor cannot bind volatile. Likewise U = Q for a
// const volatile Q rvalue cannot be initialized from the source.

struct Base {};
struct Q {
	Q() {}
	template<class U> Q(U) {}
};

int main() {
	Base b;
	Q ok(static_cast<Base&&>(b));
	Q ok2(ok);
	volatile Base vb;
	Q q(static_cast<volatile Base&&>(vb));
	Q r;
	Q q2(static_cast<const volatile Q&&>(r));
	(void)q;
	(void)q2;
	return 0;
}
