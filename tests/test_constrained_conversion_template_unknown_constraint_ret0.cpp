// A conversion function template whose constraint cannot be classified must
// not be viable. Without the unproven candidate, the non-template conversion
// to short supplies the promotion to int and the call returns the first body.
struct Base {};
struct Derived : Base { long long payload; };

template <class T>
concept DerivedFromBase = __is_base_of(Base, T);

struct Convertible {
	operator short() const { return 1; }

	template <class T>
	requires DerivedFromBase<T>
	operator T() const { return 2; }
};

int main() {
	Convertible value;
	int result = value;
	Derived derived{};
	(void)derived;
	return result == 1 ? 0 : 1;
}
