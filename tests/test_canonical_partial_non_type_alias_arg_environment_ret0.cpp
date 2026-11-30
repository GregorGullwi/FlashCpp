// A partial pattern whose alias-template-id takes a non-type argument denotes
// its expanded target ([temp.alias]/2). The structural matcher and the canonical
// importer must consume the same value-carrying shape, so an alias spelling and
// its expanded form reach one published environment and one record.

template <int N>
struct W {
	static constexpr int n = N;
};

template <int N>
using Buf = W<N>;

template <int N>
using EquivalentBuf = W<N>;

template <class T, class U>
struct Box {
	static constexpr int value = 0;
	static constexpr int width = 0;
};

template <class T>
struct Box<Buf<4>, T> {
	static constexpr int value = 1;
	static constexpr int width = sizeof(T);
};

template <class T, class U>
struct Traits {
	Traits(int) {}
};

template <class T>
struct Traits<Buf<4>, T> {
	Traits(int) = delete;
	Traits(char) {}
};

static_assert(Buf<4>::n == 4);
static_assert(__is_same(Buf<4>, W<4>));
static_assert(Box<W<4>, int>::value == 1);
static_assert(Box<W<4>, int>::width == static_cast<int>(sizeof(int)));
static_assert(Box<Buf<4>, long>::value == 1);
static_assert(Box<EquivalentBuf<4>, char>::value == 1);
static_assert(Box<W<5>, int>::value == 0);
static_assert(Box<int, int>::value == 0);
static_assert(!__is_constructible(Traits<W<4>, int>, int));
static_assert(__is_constructible(Traits<W<4>, int>, char));
static_assert(__is_constructible(Traits<W<5>, int>, int));

int main() {
	const Box<W<4>, int> expanded;
	const Box<EquivalentBuf<4>, long> equivalent;
	const Box<W<5>, int> other;
	const Box<int, int> primary;
	const Traits<W<4>, long> traits{'x'};
	if (expanded.value != 1 || expanded.width != static_cast<int>(sizeof(int))) {
		return 1;
	}
	if (equivalent.value != 1 || equivalent.width != static_cast<int>(sizeof(long))) {
		return 2;
	}
	if (other.value != 0 || primary.value != 0) {
		return 3;
	}
	if (expanded.value != Box<Buf<4>, int>::value) {
		return 4;
	}
	(void)traits;
	return 0;
}
