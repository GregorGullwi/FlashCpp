struct Base {
	int value;
};

struct Prefix {
	long long padding;
};

template<class T>
struct Derived : Prefix, Base {
	T tag;
};

using Pointer = const Derived<short>*;
using ConstPointer = const Pointer;
using DeepPointer = Derived<unsigned short>************************************************;

static bool truth(bool value) {
	return value;
}

int select(const Base* base) {
	if (base == nullptr) {
		return 3;
	}
	return base->value == 37 ? 1 : 0;
}

int select(bool) {
	return 2;
}

int main() {
	Derived<short> value{};
	value.value = 37;
	Pointer pointer = &value;
	Pointer null = nullptr;
	ConstPointer constant = pointer;
	if (!truth(pointer) || truth(null) || !truth(constant) || !truth(static_cast<Pointer>(pointer))) {
		return 1;
	}
	Pointer& reference = pointer;
	Pointer& null_reference = null;
	if (!truth(reference) || truth(null_reference)) {
		return 2;
	}
	if (select(pointer) != 1 || select(null) != 3) {
		return 3;
	}
	DeepPointer deep = nullptr;
	if (truth(deep)) {
		return 4;
	}
	return 0;
}
