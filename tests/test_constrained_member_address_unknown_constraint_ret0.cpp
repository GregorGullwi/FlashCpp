// Address-of selection must not treat an Unknown constraint as satisfaction.
// The unclassified constraint would otherwise make the member template viable
// for the int signature and replace the ordinary non-template overload.
struct Base {};
struct Derived : Base { long long payload; };

template <class T>
concept DerivedFromBase = __is_base_of(Base, T);

template <class Owner>
struct Holder {
	int pick(int value) { return 1; }

	template <class T>
	int pick(T value) requires DerivedFromBase<T> { return 2; }
};

using PickPointer = int (Holder<int>::*)(int);
using RawPick = int (*)(Holder<int>*, int);

int main() {
	Holder<int> holder;
	PickPointer selected = static_cast<PickPointer>(&Holder<int>::pick);
	RawPick raw = reinterpret_cast<RawPick>(selected);
	Derived derived{};
	(void)derived;
	return raw(&holder, 7) == 1 ? 0 : 1;
}
