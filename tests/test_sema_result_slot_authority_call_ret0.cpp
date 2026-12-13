// The ExprId result arena is the authority for converted operator results. A
// by-value call annotates an already-normalized operator expression; the fresh
// slot must reuse the published handle instead of orphaning its record. This
// mixes a narrow native type, a wide native type, a nested struct, and a Box<T>
// instantiation so a stale handle or a width-specific cast cannot hide.

struct Tag {
	unsigned long long id;
	short weight;
};

template <class T>
struct Box {
	T value;
	Tag tag;

	constexpr Box operator+(const Box& other) const {
		return {static_cast<T>(value + other.value), {tag.id + other.tag.id, static_cast<short>(tag.weight + other.tag.weight)}};
	}

	constexpr operator unsigned long long() const {
		return static_cast<unsigned long long>(value) + tag.id;
	}
};

static unsigned long long accumulate(unsigned long long first, unsigned long long second) {
	return first + second;
}

template <class T>
unsigned long long publishedCallResult(const Box<T>& lhs, const Box<T>& rhs) {
	// Normalization publishes the member operator result before the call argument
	// annotation converts it to the by-value parameter type.
	const unsigned long long converted = accumulate(lhs + rhs, 1ULL);
	static_assert(__is_same(decltype(lhs + rhs), Box<T>));
	return converted;
}

int main() {
	const Box<unsigned char> small{7, {2ULL, 3}};
	const Box<unsigned char> other{5, {4ULL, 1}};
	static_assert(__is_same(decltype(small + other), Box<unsigned char>));
	static_assert(sizeof(Box<unsigned char>) > sizeof(unsigned char));

	if (publishedCallResult(small, other) != 19ULL) {
		return 1;
	}
	// A second instantiation replays the same normalization and annotation path;
	// a leaked arena record would not change the answer, but a stale published
	// result would.
	const Box<long long> wide{11LL, {1ULL, 2}};
	const Box<long long> partner{9LL, {3ULL, 4}};
	if (publishedCallResult(wide, partner) != 25ULL) {
		return 2;
	}
	return 0;
}
