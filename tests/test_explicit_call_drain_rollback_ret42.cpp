// Function-call substitution that instantiates an explicit template-argument
// call drains pending semantic roots. A failed nested substitution must not
// leave published results, syntax handles, slot projections, facts, or roots
// behind. Mixed native widths, structs, member templates, and two declaration
// orders exercise the same cleanup with different parse orders.

template<class T>
struct Cell {
	T value;
	using type = T;
	template<class U>
	U echo(U fallback) const { return fallback; }
};

template<class T>
T identity_call(T value) { return value; }

template<class T>
T wrapped_call(T value) { return identity_call<T>(value); }

template<class T>
T member_call(const Cell<T>& cell, T fallback) { return cell.template echo<T>(fallback); }

template<class T>
using Pick = typename T::type;

template<class T, class U = decltype(Pick<T>::missing)>
int reject_first(T) { return 1; }
int reject_first(Cell<short>) { return 7; }

template<class T, class U = decltype(Pick<T>::missing)>
int reject_second(T) { return 2; }
int reject_second(Cell<long long>) { return 11; }

int main() {
	Cell<int> mid{7};
	Cell<long long> wide{23};
	Cell<short> narrow{3};
	const int first = static_cast<int>(wrapped_call<short>(narrow.value)) + static_cast<int>(reject_first(narrow));
	const int second = static_cast<int>(member_call<long long>(wide, wide.value)) + reject_second(wide);
	const int third = wrapped_call<int>(mid.value);
	return first == 10 && second == 34 && third == 7 && narrow.value == 3 && mid.value == 7 && wide.value == 23 ? 42 : 1;
}
