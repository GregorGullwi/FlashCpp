template<class Pointee>
using Pointer = Pointee*;

template<class T>
struct Wrapper {
	T value;
};

template<class Element>
using Wrapped = Wrapper<Pointer<Element*>>;

static_assert(__is_same(Wrapped<int>, Wrapper<int**>));
static_assert(__is_same(Wrapped<const short>, Wrapper<const short**>));
static_assert(!__is_same(Wrapped<int>, Wrapper<int>));
static_assert(!__is_same(Wrapped<int>, Wrapper<int*>));
static_assert(!__is_same(Wrapped<const short>, Wrapped<short>));

int readValue(const Wrapper<int**>& wrapped) {
	return **wrapped.value;
}

int main() {
	int value = 7;
	int* pointer = &value;
	Wrapped<int> wrapped;
	wrapped.value = &pointer;
	return readValue(wrapped) == 7 ? 0 : 1;
}
