// Both overloads use constraints whose traits the evaluator cannot classify,
// so every candidate's associated constraint stays Unknown. An unproven
// constraint is not proof of satisfaction: neither body is viable and the call
// must be diagnosed instead of instantiating the first declaration.
struct Base {};
struct Derived : Base { long long payload; };
struct Wide { char data[32]; };

template <class T>
concept DerivedFromBase = __is_base_of(Base, T);

template <class T>
concept ConvertibleToBase = __is_convertible(T, Base);

template <class Owner>
struct Holder {
	template <class T>
	int pick(T) requires DerivedFromBase<T> { return 1; }

	template <class T>
	long long pick(T) requires ConvertibleToBase<T> { return 2; }
};

int main() {
	Holder<short> holder;
	Wide wide{};
	(void)wide;
	return static_cast<int>(holder.pick(Derived{}));
}
