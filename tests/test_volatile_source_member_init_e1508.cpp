// A volatile lvalue cannot bind to the implicit `const T&` copy constructor:
// [dcl.init.ref] forbids dropping volatile. Member initializers must diagnose it
// instead of silently copying the bytes.
struct Payload {
	long long wide;
	unsigned short narrow;

	Payload(long long w, unsigned short n) : wide(w), narrow(n) {}
};

struct Holder {
	Payload member;

	Holder(volatile Payload& source) : member(source) {}
};

int main() {
	volatile Payload source(3LL, 7);
	Holder holder(source);
	return holder.member.wide == 3LL ? 0 : 1;
}
