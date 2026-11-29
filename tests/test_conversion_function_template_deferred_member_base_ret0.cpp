// A dependent member base that resolves to a concrete record during class
// instantiation must contribute its inherited conversion operators. Leaving
// the base deferred hides those operators from dependent conversions.

struct ConversionRoot {
	template<class U>
	operator U() const { return U{}; }
};

struct ConversionHolder {
	using Base = ConversionRoot;
};

template<class T>
struct Derived : T::Base {};

template<class T>
int read_dependent(T value) { return value; }

template<class T>
int cast_dependent(T value) { return static_cast<int>(value); }

int main() {
	Derived<ConversionHolder> derived;
	int direct = static_cast<int>(derived);
	int implicit = derived;
	int dependent = read_dependent(derived);
	int explicit_dependent = cast_dependent(derived);
	return direct + implicit + dependent + explicit_dependent == 0 ? 0 : 1;
}
