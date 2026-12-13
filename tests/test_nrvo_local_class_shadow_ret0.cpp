// Same-spelled locals in a local class and a nested lambda are separate
// function bodies. Their returns cannot block NRVO for the enclosing function's
// named local, even though they use the same identifier spelling.

extern "C" int printf(const char*, ...);

static int copy_count = 0;
static int destructor_count = 0;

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

static Wide separateBodies() {
	struct Holder {
		Wide local;
		Holder() : local(7, 7, 7u, 7LL) {}
		Wide get() {
			return local;
		}
	};
	auto nested = []() {
		Wide local(9, 9, 9u, 9LL);
		return local;
	};
	Wide local(1, 2, 3u, 4LL);
	local.wide += nested().wide;
	return local;
}

int main() {
	{
		Wide result = separateBodies();
		if (result.inner.byte != 1 || result.inner.half != 2 || result.word != 3u || result.wide != 13LL) {
			printf("result=%u,%d,%u,%lld\n", result.inner.byte, result.inner.half, result.word, result.wide);
			return 1;
		}
		// The enclosing local and the lambda's named local both use their own
		// hidden return slots, so neither destructor runs here.
		if (copy_count != 0 || destructor_count != 0) {
			printf("counts=%d,%d\n", copy_count, destructor_count);
			return 2;
		}
	}
	if (destructor_count != 1) {
		return 3;
	}
	return 0;
}
