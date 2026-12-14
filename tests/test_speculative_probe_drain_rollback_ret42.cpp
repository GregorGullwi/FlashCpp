// Repeated failed decltype default-template-argument probes materialize an alias
// through the pending-root drain. Their scratch transactions must restore the
// consumed roots on rollback without blocking the alias import, and committed
// declarations of different native widths must remain usable afterward.

struct Narrow {
	long long value;
	using type = long long;
};

struct Wide {
	char bytes[9];
	using type = char;
};

template<class T>
using Pick = typename T::type;

template<class T, class U = decltype(Pick<T>::first_missing)>
int select_first(T) { return 1; }
int select_first(Narrow) { return 7; }

template<class T, class U = decltype(Pick<T>::second_missing)>
int select_second(T) { return 2; }
int select_second(Wide) { return 11; }

template<class T, class U = decltype(Pick<T>{})>
int select_ok(T) { return static_cast<int>(sizeof(U)); }

int main() {
	Narrow narrow{42};
	Wide wide{};
	const int narrow_sum = static_cast<int>(select_first(narrow)) + static_cast<int>(sizeof(narrow.value));
	const int wide_sum = select_second(wide) + static_cast<int>(sizeof(wide.bytes));
	const int ok_size = select_ok(narrow);
	return narrow_sum == 15 && wide_sum == 20 && ok_size == 8 ? 42 : 1;
}
