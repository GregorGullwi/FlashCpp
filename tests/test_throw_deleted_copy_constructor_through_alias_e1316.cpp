// The deleted copy declaration is found by its real parameter type rather than
// by the spelling-based class-level deleted flag: `Self` is an alias for the
// class. A user-provided non-const copy keeps the implicit twin out of the
// candidate set, so the const lvalue operand selects the deleted declaration.
struct AliasDeletedCopy {
	using Self = AliasDeletedCopy;
	AliasDeletedCopy() = default;
	AliasDeletedCopy(Self& other) {}
	AliasDeletedCopy(const Self& other) = delete;
};

void raise(const AliasDeletedCopy& source) {
	throw source;
}

int main() {
	AliasDeletedCopy source;
	raise(source);
	return 0;
}
