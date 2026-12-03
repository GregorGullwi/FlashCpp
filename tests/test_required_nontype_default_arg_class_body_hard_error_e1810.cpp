// A non-type default template argument containing a dependent class type in a
// requires-expression parameter list is reparsed with the concrete T. The owner
// specialization Guard<sizeof(T)> is required before that parameter list can
// form, so an error in its separately instantiated class body is a hard error
// even when the enclosing overload would later lose deduction.
template <int N>
struct Guard {
	static_assert(N > 8, "required instantiation must remain a hard error");
	static constexpr int value = N;
};

struct Good {
	char byte;
};

template <class T, int = requires(Guard<sizeof(T)> g) { g.value; } ? 1 : 2>
char probe(T);

template <class T>
long probe(T, ...);

int main() {
	return sizeof(probe(Good{})) == sizeof(long) ? 0 : 1;
}
