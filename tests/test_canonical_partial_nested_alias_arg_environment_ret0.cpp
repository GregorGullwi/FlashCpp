// A partial whose pattern contains an alias declaration target that itself
// contains a nested alias-template-id below a template-specialization argument
// must reach the same canonical environment as the expanded target shape. Two
// aliases naming the same nested shape select the same specialization, a
// different shape stays on the primary, and the deleted constructor schema is
// copied from the pattern's environment-keyed record rather than a spelling.

template <class T>
using P = T*;

template <class T>
struct W {};

// Wrapped = W<P<T*>> == W<T**>. The nested alias P sits below W's ordered
// template-specialization argument.
template <class T>
using Wrapped = W<P<T*>>;

template <class T>
using EquivalentWrapped = W<P<T*>>;

template <class T>
struct Box {
	static constexpr int value = 0;
	static constexpr int width = 0;
};

template <class T>
struct Box<Wrapped<T>> {
	static constexpr int value = 1;
	static constexpr int width = sizeof(T);
};

template <class T, class U>
struct Traits {
	Traits(int) {}
};

template <class T>
struct Traits<Wrapped<T>, int> {
	Traits(int) = delete;
	Traits(char) {}
};

struct Payload {
	int member;
	char tag;
};

static_assert(Box<W<int**>>::value == 1);
static_assert(Box<W<int**>>::width == static_cast<int>(sizeof(int)));
static_assert(Box<Wrapped<int>>::value == 1);
static_assert(Box<EquivalentWrapped<int>>::value == 1);
static_assert(Box<Wrapped<Payload>>::value == 1);
static_assert(Box<Wrapped<int>>::width == static_cast<int>(sizeof(int)));
static_assert(Box<Wrapped<Payload>>::width == static_cast<int>(sizeof(Payload)));
static_assert(!__is_constructible(Traits<W<int**>, int>, int));
static_assert(__is_constructible(Traits<W<int**>, int>, char));
static_assert(__is_constructible(Traits<W<int**>, long>, int));

static_assert(Box<int>::value == 0);
static_assert(Box<long**>::width == 0);
static_assert(Box<W<int*>>::width == 0);

int main() {
	const Box<W<int**>> expanded;
	const Box<Wrapped<long>> chained;
	const Box<EquivalentWrapped<Payload>> equivalent;
	const Box<int> primary;
	const Traits<W<int**>, long> untouched{1};
	if (expanded.value != 1) {
		return 1;
	}
	if (chained.value != 1) {
		return 2;
	}
	if (equivalent.value != 1) {
		return 3;
	}
	if (primary.value != 0) {
		return 4;
	}
	const int& expanded_width = expanded.width;
	if (expanded_width != sizeof(int) || expanded_width != Box<Wrapped<int>>::width) {
		return 5;
	}
	(void)untouched;
	return 0;
}
