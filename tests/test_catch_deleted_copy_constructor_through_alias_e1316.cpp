// A by-value handler parameter copies the non-const exception object, so a copy
// constructor declared through the class alias binds exactly and beats the
// viable const overload while its real declaration stays deleted.
struct AliasDeletedCopy {
	using Self = AliasDeletedCopy;
	AliasDeletedCopy() = default;
	AliasDeletedCopy(Self& other) = delete;
	AliasDeletedCopy(const Self& other) : value(other.value) {}
	int value;
};

int main() {
	try {
		throw 1;
	} catch (AliasDeletedCopy caught) {
		return caught.value;
	}
	return 0;
}
