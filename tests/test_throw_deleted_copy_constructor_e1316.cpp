// [except.throw]/3: a throw-expression copy-initializes the exception object
// from a glvalue operand, so a class with a deleted copy constructor is
// ill-formed at the throw expression. The operand is a reference here so the
// diagnostic cannot depend on the operand being spelled as an object type.
struct NoCopy {
	NoCopy() = default;
	NoCopy(const NoCopy&) = delete;
};

void raise(const NoCopy& value) {
	throw value;
}

int main() {
	NoCopy source;
	raise(source);
	return 0;
}
