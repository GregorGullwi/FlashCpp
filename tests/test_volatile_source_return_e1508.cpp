// Returning a volatile named object by value requires a copy constructor that
// can bind volatile. The implicit `const T&` overload cannot, so the return is
// ill-formed even for a function parameter.
struct Payload {
	short tag;
	char marker;
	long long wide;

	Payload(short t, long long w) : tag(t), marker(0), wide(w) {}
};

Payload make(volatile Payload& source) {
	return source;
}

int main() {
	volatile Payload source(3, 10LL);
	Payload copy = make(source);
	return copy.wide == 10LL ? 0 : 1;
}
