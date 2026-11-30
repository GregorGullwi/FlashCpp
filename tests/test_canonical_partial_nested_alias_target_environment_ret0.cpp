// A partial pattern whose alias declaration target is another alias-template-id
// must reach the same canonical environment as the expanded target. Distinct
// aliases naming the same shape must select the same specialization, and a
// different shape must stay on the primary. The deleted constructor schema is
// copied from the pattern's environment-keyed record, not from a spelling.

template <class T>
using Ptr = T*;

template <class T>
using Q = Ptr<T>;

template <class T>
using EquivalentQ = Ptr<T>;

template <class T>
struct Box {
	static constexpr int value = 0;
	static constexpr int width = 0;
};

template <class T>
struct Box<Q<T>> {
	static constexpr int value = 1;
	static constexpr int width = sizeof(T);
};

template <class T, class U>
struct Traits {
	Traits(int) {}
};

template <class T>
struct Traits<Q<T>, int> {
	Traits(int) = delete;
	Traits(char) {}
};

struct Payload {
	int member;
	char tag;
};

static_assert(__is_same(Q<int>, int*));
static_assert(__is_same(Q<int>, EquivalentQ<int>));

static_assert(Box<int*>::value == 1);
static_assert(Box<int*>::width == static_cast<int>(sizeof(int)));
static_assert(Box<Q<int>>::value == 1);
static_assert(Box<EquivalentQ<int>>::value == 1);
static_assert(Box<Payload*>::value == 1);
static_assert(Box<Q<Payload>>::width == static_cast<int>(sizeof(Payload)));
static_assert(!__is_constructible(Traits<int*, int>, int));
static_assert(__is_constructible(Traits<int*, int>, char));
static_assert(__is_constructible(Traits<int*, long>, int));

static_assert(Box<int>::value == 0);
static_assert(Box<char&>::value == 0);
static_assert(Box<long*>::width == static_cast<int>(sizeof(long)));

int main() {
	const Box<int*> pointer;
	const Box<Q<long>> chained;
	const Box<EquivalentQ<Payload>> equivalent;
	const Box<int> primary;
	const Traits<int*, long> untouched{1};
	if (pointer.value != 1 || pointer.width != static_cast<int>(sizeof(int))) {
		return 1;
	}
	if (chained.value != 1 || chained.width != static_cast<int>(sizeof(long))) {
		return 2;
	}
	if (equivalent.value != 1 || equivalent.width != static_cast<int>(sizeof(Payload))) {
		return 3;
	}
	if (primary.value != 0 || primary.width != 0) {
		return 4;
	}
	(void)untouched;
	return 0;
}
