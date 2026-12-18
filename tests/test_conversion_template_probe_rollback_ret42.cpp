// Behavioral guard for conversion function template candidate probes: a
// constrained conversion template candidate that is probed but not selected,
// and the selected specialization, leave the conversion result independent of
// declaration order across mixed native widths and a struct target. This test
// also passes on the base compiler; probe rollback, selected signature reuse,
// and ambiguous-candidate state counts are pinned by the FrontendContextTests
// doctests.

template <class T>
concept AtLeastTwoBytes = sizeof(T) >= 2;

template <class T>
concept FourBytes = sizeof(T) == 4;

struct ValueTarget {
	int value;
};

struct ExactFirstConversion {
	template <AtLeastTwoBytes T>
	operator T() const {
		return static_cast<T>(17 + sizeof(T));
	}
	template <AtLeastTwoBytes T>
	requires FourBytes<T>
	operator T() const {
		return static_cast<T>(31 + sizeof(T));
	}
};

struct WideFirstConversion {
	template <AtLeastTwoBytes T>
	requires FourBytes<T>
	operator T() const {
		return static_cast<T>(31 + sizeof(T));
	}
	template <AtLeastTwoBytes T>
	operator T() const {
		return static_cast<T>(17 + sizeof(T));
	}
};

struct StructConversion {
	template <AtLeastTwoBytes T>
	operator T() const {
		return T{25};
	}
};

int read_short(short value) { return value; }
int read_int(int value) { return value; }
long long read_long(long long value) { return value; }
int read_target(ValueTarget value) { return value.value; }

int main() {
	short narrow = ExactFirstConversion{};
	short wide_narrow = WideFirstConversion{};
	int exact = ExactFirstConversion{};
	int wide_exact = WideFirstConversion{};
	long long wide = ExactFirstConversion{};
	long long wide_wide = WideFirstConversion{};
	ValueTarget target = StructConversion{};
	if (narrow != static_cast<short>(17 + sizeof(short)) || wide_narrow != narrow) return 1;
	if (exact != 31 + static_cast<int>(sizeof(int)) || wide_exact != exact) return 2;
	if (wide != 17 + static_cast<long long>(sizeof(long long)) || wide_wide != wide) return 3;
	if (read_short(narrow) != narrow || read_int(exact) != exact || read_long(wide) != wide || read_target(target) != 25) return 4;
	return 42;
}
