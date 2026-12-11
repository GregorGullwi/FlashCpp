// A user-declared `T(volatile T&)` is a valid copy constructor and must keep
// working in every path that binds a volatile lvalue.
template <typename T>
struct VolatileCopy {
	T value;
	char marker;

	VolatileCopy(T v) : value(v), marker(0) {}
	VolatileCopy(volatile VolatileCopy& other) : value(other.value), marker(1) {}
};

struct Holder {
	VolatileCopy<long long> member;

	Holder(volatile VolatileCopy<long long>& source) : member(source) {}
};

VolatileCopy<short> make(volatile VolatileCopy<short>& source) {
	return source;
}

void take(VolatileCopy<unsigned short> value) {
	(void)value;
}

int main() {
	volatile VolatileCopy<long long> source(9LL);
	VolatileCopy<long long> local = source;
	Holder holder(source);
	if (local.value != 9LL || local.marker != 1 || holder.member.marker != 1) {
		return 1;
	}
	// A parameter is never an NRVO candidate, so the return must run the
	// selected constructor body rather than byte-copying the source.
	volatile VolatileCopy<short> short_source(static_cast<short>(4));
	VolatileCopy<short> returned = make(short_source);
	if (returned.value != 4 || returned.marker != 1) {
		return 2;
	}
	volatile VolatileCopy<unsigned short> narrow_source(5);
	take(narrow_source);
	return 0;
}
