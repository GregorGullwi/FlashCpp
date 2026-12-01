// Explicit template arguments do not make an unclassified constraint proven.
// Neither member template has a satisfiable associated constraint, so the
// explicit call has no viable body and cannot fall back to the first overload.
struct Base {};
struct Derived : Base { long long payload; };

template <class T>
concept DerivedFromBase = __is_base_of(Base, T);

template <class T>
concept ConvertibleToBase = __is_convertible(T, Base);

template <class Owner>
struct Holder {
	template <class T>
	int pick(T) requires DerivedFromBase<T> { return 1; }

	template <class T>
	unsigned long long pick(T) requires ConvertibleToBase<T> { return 2; }
};

int main() {
	Holder<char> holder;
	Derived value{};
	return static_cast<int>(holder.pick<Derived>(value));
}
