// A partial pattern whose alias-template-id mixes a type argument and a
// non-type argument denotes its expanded target ([temp.alias]/2). Both the
// alias spelling and the expanded spelling must select the same published
// canonical environment, not fall back to a name-keyed pattern.

template <class T, int N>
struct W {
	static constexpr int value = 0;
	static constexpr int width = 0;
};

template <class T, int N>
using Arr = W<T, N>;

template <class T, int N>
using EquivalentArr = W<T, N>;

template <class T, class U>
struct Box {
	static constexpr int value = 0;
	static constexpr int width = 0;
};

template <class T>
struct Box<Arr<T, 4>, T> {
	static constexpr int value = 1;
	static constexpr int width = sizeof(T);
};

template <class T, class U>
struct Traits {
	Traits(int) {}
};

template <class T>
struct Traits<Arr<T, 4>, T> {
	Traits(int) = delete;
	Traits(char) {}
};

static_assert(Box<W<int, 4>, int>::value == 1);
static_assert(Box<Arr<int, 4>, int>::value == 1);
static_assert(Box<EquivalentArr<long, 4>, long>::value == 1);
static_assert(Box<W<char, 4>, char>::width == static_cast<int>(sizeof(char)));
static_assert(Box<W<int, 5>, int>::value == 0);
static_assert(Box<W<long, 4>, int>::value == 0);
static_assert(!__is_constructible(Traits<W<int, 4>, int>, int));
static_assert(__is_constructible(Traits<W<int, 4>, int>, char));
static_assert(__is_constructible(Traits<W<int, 5>, int>, int));

int main() {
	const Box<W<int, 4>, int> expanded;
	const Box<Arr<long, 4>, long> aliased;
	const Box<EquivalentArr<char, 4>, char> equivalent;
	const Box<W<int, 5>, int> other;
	const Traits<W<int, 4>, long> traits{'x'};
	if (expanded.value != 1 || expanded.width != static_cast<int>(sizeof(int))) {
		return 1;
	}
	if (aliased.value != 1 || aliased.width != static_cast<int>(sizeof(long))) {
		return 2;
	}
	if (equivalent.value != 1 || equivalent.width != static_cast<int>(sizeof(char))) {
		return 3;
	}
	if (other.value != 0 || Box<Arr<int, 4>, int>::value != 1) {
		return 4;
	}
	(void)traits;
	return 0;
}
