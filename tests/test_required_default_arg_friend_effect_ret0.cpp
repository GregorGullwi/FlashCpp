// The default template argument typename Writer<sizeof(T)>::type makes the
// owner specialization a required instantiation. Here sizeof(Check<T>) inside
// that default instantiates Check<Good>, whose hidden friend is observable at
// run time. A later pack deduction failure removes the enclosing candidate
// without rolling back the already published Check<Good> instantiation.
int effect_count = 0;

template <int N>
struct Writer {
	using type = char[N > 4 ? 8 : 4];
};

struct Token {
	int value;
};

template <class T>
struct Check {
	friend Token effect(Check) { ++effect_count; return Token{42}; }
};

struct Good { using member = int; };
struct Bad { };

template <class... T>
char consume(...);

template <class... Rest, class T = Good, class = typename Writer<sizeof(Check<T>)>::type>
auto detect(int) -> decltype(consume<Rest...>(static_cast<typename Rest::member>(0)...), char());

template <class... T>
long detect(...);

int main() {
	if (sizeof(detect<Bad>(0)) != sizeof(long)) {
		return 1;
	}
	Check<Good> check;
	Token token = effect(check);
	if (token.value != 42) {
		return 2;
	}
	if (effect_count != 1) {
		return 3;
	}
	if (sizeof(typename Writer<sizeof(Good)>::type) != 4) {
		return 4;
	}
	return 0;
}
