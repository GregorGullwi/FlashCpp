#include "abi_coff/destructors.cpp"

int destruction_trace = 0;

template<class T>
struct Guard {
	T value;
	Guard(T input) : value(input) {}
	~Guard() { destruction_trace = destruction_trace * 10 + value; }
};

void raise() {
	Guard<short> first(2);
	Guard<long long> second(4);
	throw 1;
}

int main() {
	if (abi_dtor::use_virtual_destructor() != 7 || abi_dtor::use_destructors() != 42) {
		return 1;
	}
	try {
		raise();
	} catch (int) {
		return destruction_trace;
	}
	return 2;
}
