// A default template argument naming a dependent nested type is a required
// instantiation point: Writer<sizeof(T)> must be materialized before
// Writer<sizeof(T)>::type can resolve. An error in that separately instantiated
// class body is a hard error even when the enclosing function template
// candidate would later be discarded by deduction.
template <int N>
struct Writer {
	static_assert(N > 8, "required instantiation must remain a hard error");
	using type = int;
};

struct Good {
	char byte;
};

template <class T, class = typename Writer<sizeof(T)>::type>
char probe(T);

template <class T>
long probe(T, ...);

int main() {
	return sizeof(probe(Good{})) == sizeof(long) ? 0 : 1;
}
