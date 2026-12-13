// NRVO is tied to the declaration that the return expression actually names.
// A same-spelled local in an inner block shadows the outer candidate but is
// never returned, so the outer local still owns the hidden return slot. A
// source-position scan that only compares identifier spellings sees two
// candidates and gives up, forcing an observable copy.

extern "C" int printf(const char*, ...);

static int copy_count = 0;
static int destructor_count = 0;

template <typename T> struct Box {
	T value;
	long long padding;

	Box(T initial) : value(initial), padding(static_cast<long long>(initial)) {}
	Box(const Box&) = delete;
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

static Wide shadowedLocal(bool innerBranch) {
	Wide local(1, 2, 3u, 4LL);
	if (innerBranch) {
		Wide local(7, 8, 9u, 10LL);
		local.wide += 1;
	}
	local.wide += 16;
	return local;
}

static Box<unsigned long long> shadowedBox(bool innerBranch) {
	Box<unsigned long long> boxed(static_cast<unsigned long long>(21));
	if (innerBranch) {
		Box<unsigned long long> boxed(static_cast<unsigned long long>(99));
		boxed.value += 1;
	}
	boxed.value += 1;
	return boxed;
}

int main() {
	{
		Wide first = shadowedLocal(true);
		if (first.inner.byte != 1 || first.inner.half != 2 || first.word != 3u || first.wide != 20LL) {
			printf("first=%u,%d,%u,%lld\n", first.inner.byte, first.inner.half, first.word, first.wide);
			return 1;
		}
		// The inner shadowing local is destroyed normally; the returned outer
		// local uses the hidden slot and is not copied or destroyed here.
		if (copy_count != 0 || destructor_count != 1) {
			printf("first counts=%d,%d\n", copy_count, destructor_count);
			return 2;
		}
	}
	if (destructor_count != 2) {
		return 3;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Box<unsigned long long> boxed = shadowedBox(true);
		if (boxed.value != 22ULL || boxed.padding != 21LL) {
			printf("boxed=%llu,%lld\n", boxed.value, boxed.padding);
			return 4;
		}
		if (copy_count != 0 || destructor_count != 1) {
			printf("box counts=%d,%d\n", copy_count, destructor_count);
			return 5;
		}
	}
	if (destructor_count != 2) {
		return 6;
	}
	return 0;
}
