// A named local declared in a nested block can still use the hidden return slot.
// The declaration's source position, not its nesting level, decides which exits
// may construct over it. An earlier exit in a different branch is non-blocking.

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

static Wide nestedWithEarlierExit(bool alternate) {
	if (alternate) {
		return Wide(9, 9, 9u, 9LL);
	}
	{
		Wide local(1, 2, 3u, 4LL);
		local.wide += 16;
		return local;
	}
}

static Wide nestedWithLaterExit(bool alternate) {
	{
		Wide local(1, 2, 3u, 4LL);
		if (alternate) {
			return Wide(5, 5, 5u, 5LL);
		}
		return local;
	}
}

static Box<unsigned short> nestedBox() {
	{
		Box<unsigned short> local(static_cast<unsigned short>(21));
		return local;
	}
}

int main() {
	{
		Wide first = nestedWithEarlierExit(false);
		if (first.inner.byte != 1 || first.inner.half != 2 || first.word != 3u || first.wide != 20LL) {
			printf("first=%u,%d,%u,%lld\n", first.inner.byte, first.inner.half, first.word, first.wide);
			return 1;
		}
		if (copy_count != 0 || destructor_count != 0) {
			printf("first counts=%d,%d\n", copy_count, destructor_count);
			return 2;
		}
	}
	if (destructor_count != 1) {
		return 3;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Wide other = nestedWithEarlierExit(true);
		if (other.inner.byte != 9 || other.inner.half != 9 || other.word != 9u || other.wide != 9LL) {
			return 4;
		}
		if (copy_count != 0 || destructor_count != 0) {
			printf("other counts=%d,%d\n", copy_count, destructor_count);
			return 5;
		}
	}
	if (destructor_count != 1) {
		return 6;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Box<unsigned short> boxed = nestedBox();
		if (boxed.value != 21 || boxed.padding != 21LL) {
			return 7;
		}
		if (copy_count != 0 || destructor_count != 0) {
			printf("box counts=%d,%d\n", copy_count, destructor_count);
			return 8;
		}
	}
	if (destructor_count != 1) {
		return 9;
	}

	copy_count = 0;
	destructor_count = 0;
	{
		Wide guarded = nestedWithLaterExit(true);
		if (guarded.inner.byte != 5 || guarded.inner.half != 5 || guarded.word != 5u || guarded.wide != 5LL) {
			return 10;
		}
		// The later exit keeps the live local separate from the caller destination.
		if (copy_count != 0 || destructor_count != 1) {
			printf("guarded counts=%d,%d\n", copy_count, destructor_count);
			return 11;
		}
	}
	return destructor_count == 2 ? 0 : 12;
}
