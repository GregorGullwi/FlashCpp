// A C variadic ellipsis in a template argument callable type is part of the
// signature identity. A scalar parameter followed by `...` must not match a
// plain fixed-arity callable with the same named parameter type.

template<class Signature>
struct Select {
	static constexpr int value = 0;
};

template<class R, class T>
struct Select<R (*)(T*...)> {
	static constexpr int value = 1;
};

static_assert(Select<int (*)(char*...)>::value == 1);
static_assert(Select<int (*)(char*)>::value == 0);
static_assert(Select<int (*)(char*, int)>::value == 0);

int main() {
	return 0;
}
