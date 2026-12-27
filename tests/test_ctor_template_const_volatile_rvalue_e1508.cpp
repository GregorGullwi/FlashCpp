// [dcl.init.ref]/5.2 forbids binding an lvalue reference to a volatile-qualified
// type to an rvalue. `template<class U> P(const U&)` deduces U = volatile P,
// so the `const volatile P&` parameter cannot bind a const volatile P rvalue.

struct P {
	P() {}
	template<class U> P(const U&) {}
};

int main() {
	P r;
	P p(static_cast<const volatile P&&>(r));
	(void)p;
	return 0;
}
