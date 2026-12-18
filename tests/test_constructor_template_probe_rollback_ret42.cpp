// Behavioral guard for constructor-template overload resolution probing every
// candidate signature: a candidate whose dependent parameter substitution fails
// must not displace the matching candidate or poison later construction, in
// either declaration order and with mixed integer widths. This test also runs
// on the base compiler; probe rollback/state-count evidence is pinned by the
// FrontendContextTests doctests.

struct NarrowBox {
	short value;
	template <class T>
	NarrowBox(T*, typename T::type) : value(1) {}
	template <class T, class U>
	NarrowBox(T*, U) : value(static_cast<short>(sizeof(U) + 10)) {}
};

struct WideBox {
	long long value;
	template <class T, class U>
	WideBox(T*, U) : value(static_cast<long long>(sizeof(U) + 20)) {}
	template <class T>
	WideBox(T*, typename T::type) : value(1) {}
};

struct DirectBox {
	long long value;
	explicit DirectBox(int) : value(7) {}
	template <class T>
	DirectBox(T*, typename T::type) : value(0) {}
};

int main() {
	int* pointer = nullptr;
	NarrowBox narrow(pointer, 1);
	WideBox wide(pointer, 1);
	DirectBox direct(9);
	for (int probe = 0; probe < 2; ++probe) {
		NarrowBox repeated_narrow(pointer, 1);
		WideBox repeated_wide(pointer, 1);
		if (repeated_narrow.value != narrow.value || repeated_wide.value != wide.value) {
			return 1;
		}
	}
	if (narrow.value != static_cast<short>(sizeof(int) + 10)) {
		return 2;
	}
	if (wide.value != static_cast<long long>(sizeof(int) + 20)) {
		return 3;
	}
	return direct.value == 7 ? 42 : 4;
}
