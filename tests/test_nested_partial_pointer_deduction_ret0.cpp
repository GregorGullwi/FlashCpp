template<class T>
struct Wrapper {};

template<class T>
struct Select {
	static constexpr int width = 0;
};

template<class T>
struct Select<Wrapper<T**>> {
	using Bound = T;
	static constexpr int width = sizeof(T);
	static constexpr bool bound_is_const_pointer = __is_same(T, short* const);
};

static_assert(__is_same(Select<Wrapper<int**>>::Bound, int));
static_assert(!__is_same(Wrapper<short* const**>, Wrapper<const short***>));
static_assert(Select<Wrapper<short* const**>>::bound_is_const_pointer);
static_assert(Select<Wrapper<short*>>::width == 0);
static_assert(Select<Wrapper<short* const*>>::width == 0);

int main() {
	const int& width = Select<Wrapper<int**>>::width;
	return width == sizeof(int) ? 0 : 1;
}
