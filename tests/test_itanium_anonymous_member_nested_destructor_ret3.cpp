// Two nested classes with the same simple name in one anonymous namespace must
// keep distinct destructor symbols. The legacy compatibility encoder receives
// the declaration namespace separately, so rewriting the owner to the bare
// simple name would collapse both `Inner` destructors into one symbol and
// silently skip one body at run time. Each enclosing class contributes its own
// increment, so a collapsed destructor drops the second one.
int sink;

namespace {
struct NestA {
	struct Inner {
		int value;
		Inner() : value(0) {}
		~Inner() { sink += 1; }
	};
};

struct NestB {
	struct Inner {
		int value;
		Inner() : value(0) {}
		~Inner() { sink += 2; }
	};
};
}

int main() {
	{
		NestA::Inner first;
		(void)first;
	}
	{
		NestB::Inner second;
		(void)second;
	}
	return sink;
}
