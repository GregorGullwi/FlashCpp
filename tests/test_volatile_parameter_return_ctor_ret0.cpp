// Returning a function parameter by value must run the selected constructor:
// a parameter is not an NRVO candidate ([class.copy.elision]). Before this
// regression the volatile source was byte-copied and the constructor body was
// skipped, so `marker` stayed 0.
struct Payload {
	long long wide;
	char marker;

	Payload(long long w) : wide(w), marker(0) {}
	Payload(volatile Payload& other) : wide(other.wide + 1), marker(1) {}
};

Payload make(volatile Payload& source) {
	return source;
}

Payload makeFromLocal() {
	Payload local(5LL);
	return local;
}

int main() {
	volatile Payload source(3LL);
	Payload returned = make(source);
	if (returned.wide != 4LL || returned.marker != 1) {
		return 1;
	}
	// A true local stays an elision candidate and must keep its original value.
	Payload elided = makeFromLocal();
	return elided.wide == 5LL && elided.marker == 0 ? 0 : 2;
}
