// [except.handle]: a catch parameter that is not a reference is
// copy-initialized from the exception object, so a deleted copy constructor is
// ill-formed at the handler parameter even when the handler's type cannot match
// the thrown expression.
struct NoCopy {
	NoCopy() = default;
	NoCopy(const NoCopy&) = delete;
	int value;
};

int main() {
	try {
		throw 1;
	} catch (NoCopy caught) {
		return caught.value;
	}
	return 0;
}
