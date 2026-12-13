// A catch-clause parameter is a distinct object ([except.handle]). Sema
// registers it as a non-candidate binding in the handler scope, so returning
// that parameter cannot claim the hidden return slot of a same-spelled local
// in an enclosing scope: the fact is not Elidable and lowering must not elide.
// A genuine return of the named local is a published exit ExprId and still
// constructs directly in the hidden slot.

extern "C" int printf(const char*, ...);

static int copy_count = 0;
static int destructor_count = 0;

template <typename T> struct Box {
	T value;
	long long padding;

	Box(T initial) : value(initial), padding(static_cast<long long>(initial)) {}
	Box(const Box& other) : value(other.value), padding(other.padding) {
		++copy_count;
	}
	~Box() {
		++destructor_count;
	}
};

struct Inner {
	unsigned char byte;
	short half;

	Inner(unsigned char first, short second) : byte(first), half(second) {}
};

struct Wide {
	Inner inner;
	unsigned int word;
	long long wide;

	Wide(unsigned char first, short second, unsigned int third, long long fourth)
		: inner(first, second), word(third), wide(fourth) {}
	Wide(const Wide& other) : inner(other.inner), word(other.word), wide(other.wide) {
		++copy_count;
	}
	~Wide() {
		++destructor_count;
	}
};

static Wide wideCatchShadow() {
	Wide local(1, 2, 3u, 4LL);
	try {
		throw local;
	} catch (Wide& local) {
		return local;
	}
	return local;
}

static Box<unsigned long long> boxCatchShadow() {
	Box<unsigned long long> boxed(static_cast<unsigned long long>(21));
	try {
		throw boxed;
	} catch (Box<unsigned long long>& boxed) {
		return boxed;
	}
	return boxed;
}

static Wide widePublishedExit() {
	Wide local(1, 2, 3u, 4LL);
	try {
		throw 1;
	} catch (int caught) {
		(void)caught;
	}
	local.wide += 1;
	return local;
}

static Box<unsigned long long> boxPublishedExit() {
	Box<unsigned long long> boxed(static_cast<unsigned long long>(21));
	try {
		throw 1;
	} catch (int caught) {
		(void)caught;
	}
	return boxed;
}

int main() {
	copy_count = 0;
	destructor_count = 0;
	{
		Wide result = wideCatchShadow();
		if (result.inner.byte != 1 || result.inner.half != 2 || result.word != 3u || result.wide != 4LL) {
			printf("wide=%u,%d,%u,%lld\n", result.inner.byte, result.inner.half, result.word, result.wide);
			return 1;
		}
		// The handler parameter is returned as an ordinary object: one copy for
		// the throw, and both the named local and the exception object are
		// destroyed in the callee. No NRVO slot is claimed on either return.
		if (copy_count != 1 || destructor_count != 2) {
			printf("wide catch counts=%d,%d\n", copy_count, destructor_count);
			return 2;
		}
	}
	if (destructor_count != 3) {
		return 3;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Box<unsigned long long> result = boxCatchShadow();
		if (result.value != 21ULL || result.padding != 21LL) {
			printf("box=%llu,%lld\n", result.value, result.padding);
			return 4;
		}
		if (copy_count != 1 || destructor_count != 2) {
			printf("box catch counts=%d,%d\n", copy_count, destructor_count);
			return 5;
		}
	}
	if (destructor_count != 3) {
		return 6;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Wide result = widePublishedExit();
		if (result.inner.byte != 1 || result.inner.half != 2 || result.word != 3u || result.wide != 5LL) {
			printf("published wide=%u,%d,%u,%lld\n", result.inner.byte, result.inner.half, result.word, result.wide);
			return 7;
		}
		// The genuine named-local return is the fact's published exit: it
		// constructs in the hidden slot, so it is neither copied nor destroyed
		// in the callee.
		if (copy_count != 0 || destructor_count != 0) {
			printf("published wide counts=%d,%d\n", copy_count, destructor_count);
			return 8;
		}
	}
	if (destructor_count != 1) {
		return 9;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Box<unsigned long long> result = boxPublishedExit();
		if (result.value != 21ULL || result.padding != 21LL) {
			printf("published box=%llu,%lld\n", result.value, result.padding);
			return 10;
		}
		if (copy_count != 0 || destructor_count != 0) {
			printf("published box counts=%d,%d\n", copy_count, destructor_count);
			return 11;
		}
	}
	return destructor_count == 1 ? 0 : 12;
}
