// A dependent non-type expression in an alias target is evaluated from the
// concrete alias use's parameter binding before the target specialization is
// published ([temp.alias]/2). Alias and expanded spellings must denote one
// specialization identity, including for expressions that are not plain
// parameter forwards.

template <int N>
struct W {
	static constexpr int n = N;
};

template <class T>
using Buf = W<sizeof(T)>;

template <class T>
using LongBuf = W<sizeof(long)>;

template <class T>
using NestedBuf = Buf<T>;

static_assert(__is_same(Buf<int>, W<4>));
static_assert(__is_same(Buf<char>, W<1>));
static_assert(__is_same(Buf<long long>, W<8>));
static_assert(__is_same(Buf<short>, W<2>));
static_assert(__is_same(NestedBuf<int>, W<4>));
static_assert(Buf<int>::n == 4);
static_assert(LongBuf<int>::n == static_cast<int>(sizeof(long)));

static_assert(!__is_same(Buf<int>, W<5>));

int main() {
	const W<4> expanded;
	const Buf<int> aliased;
	const Buf<char> small;
	const NestedBuf<long> nested;
	if (aliased.n != 4 || expanded.n != 4) {
		return 1;
	}
	if (small.n != 1 || nested.n != static_cast<int>(sizeof(long))) {
		return 2;
	}
	if (Buf<int>::n != expanded.n || NestedBuf<int>::n != aliased.n) {
		return 3;
	}
	return 0;
}
