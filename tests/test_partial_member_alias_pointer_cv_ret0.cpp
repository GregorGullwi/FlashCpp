template<class Tag, class T>
struct Select;

template<class T>
struct Select<int, T> {
	using Bound = T;
	using Forwarded = Bound;
};

static_assert(__is_same(Select<int, short* const>::Bound, short* const));
static_assert(__is_same(Select<int, short* volatile>::Forwarded, short* volatile));
static_assert(__is_same(Select<int, short* const volatile>::Bound, short* const volatile));
static_assert(__is_same(Select<int, short* const*>::Bound, short* const*));
static_assert(__is_same(Select<int, short* const&>::Bound, short* const&));
static_assert(__is_same(Select<int, const short*>::Bound, const short*));
static_assert(!__is_same(Select<int, short* const>::Bound, short*));
static_assert(!__is_same(Select<int, short* const>::Bound, const short*));

int read(short* pointer) {
	return *pointer;
}

int main() {
	short value = 19;
	Select<int, short* const>::Forwarded pointer = &value;
	return read(pointer) == 19 ? 0 : 1;
}
