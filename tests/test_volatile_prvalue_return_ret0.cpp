// A prvalue initializes the destination directly, even when its type is
// volatile-qualified ([dcl.init]/17.6.1). No copy constructor is needed.
struct Payload {
	short tag;
	char marker;

	Payload(short t, char m) : tag(t), marker(m) {}
};

volatile Payload make() {
	Payload value(static_cast<short>(3), 7);
	return value;
}

Payload get() {
	return make();
}

int main() {
	Payload value = get();
	return value.tag == 3 && value.marker == 7 ? 0 : 1;
}
