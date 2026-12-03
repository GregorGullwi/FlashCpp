// The valid non-type default requires(Check<T> c) requires Check<T> to be
// instantiated while the default is reparsed. The later pack deduction
// failure removes the enclosing candidate, but the committed Check<Good>
// instantiation and its hidden friend remain observable at run time.
int effect_count = 0;

struct Token {
	int value;
};

template <class T>
struct Check {
	static_assert(sizeof(T) > 0, "valid required instantiation");
	friend Token effect(Check) { ++effect_count; return Token{42}; }
};

struct Good { using member = int; };
struct Bad { };

template <class... T>
char consume(...);

template <class... Rest, class T = Good, int N = requires(Check<T> c) { c; } ? 1 : 2>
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
	return 0;
}
