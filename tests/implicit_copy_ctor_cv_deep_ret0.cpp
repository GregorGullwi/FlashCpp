// Deep targeted regression: the referent cv derivation walks nested class
// subobjects without native recursion, so Chain<14> must still expose the
// mutable-reference copy constructor declared at the bottom of the chain.
struct Tail {
	long long value;
	Tail(long long v) : value(v) {}
	Tail(Tail& other) : value(other.value) {}
};
template <int N>
struct Chain {
	long long value;
	Chain<N - 1> next;
	Chain(long long v) : value(v), next(v) {}
};
template <>
struct Chain<0> {
	long long value;
	Tail tail;
	Chain(long long v) : value(v), tail(v) {}
};

static_assert(!__is_constructible(Chain<14>, const Chain<14>&), "deep mutable subobject rejects a const source");
static_assert(__is_constructible(Chain<14>, Chain<14>&), "deep mutable subobject accepts a non-const source");

int main() {
	Chain<14> source(1234567890123LL);
	Chain<14> copy = source;
	if (copy.value != 1234567890123LL) {
		return 1;
	}
	return __is_constructible(Chain<14>, const Chain<14>&) ? 2 : 0;
}
