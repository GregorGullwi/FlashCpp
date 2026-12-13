// [expr.new] allocation facts: sema publishes the leaf type, leaf size, alias
// extent product and constant leaf count for a new-expression; lowering consumes
// them instead of re-deriving extents from the legacy flat type specifier.
//
// This regression mixes native widths (char and long long), a tracked struct,
// and a template alias. For these source forms both the fact-derived path and a
// legacy-node-derived path compute the same extents, so no runtime difference
// can distinguish them. The authoritative discriminator is the removal of the
// flat `array_dimensions()` read from lowering, enforced by the flat-reader
// inventory and migration counter. This test characterizes the fact-derived
// sizing and leaf-count behavior that must stay stable across that migration.

#if defined(_WIN32)
using Size = decltype(sizeof(0));
extern "C" void* malloc(Size);
extern "C" void free(void*);
extern "C" void abort();

static bool g_track_heap = false;
static Size g_requested = 0;

void* operator new[](Size size) {
	void* pointer = malloc(size == 0 ? 1 : size);
	if (pointer == nullptr) {
		abort();
	}
	if (g_track_heap) {
		g_requested = size;
	}
	return pointer;
}

void operator delete[](void* pointer) noexcept {
	free(pointer);
}

void operator delete[](void* pointer, Size) noexcept {
	free(pointer);
}
#endif

static int g_mixed_ctor = 0;
static int g_mixed_dtor = 0;

struct Mixed {
	char c;
	short s;
	long long big;

	Mixed() : c(0), s(0), big(0) {
		++g_mixed_ctor;
		c = static_cast<char>(g_mixed_ctor + 32);
		s = static_cast<short>(g_mixed_ctor * 3);
		big = 7000000000LL + g_mixed_ctor;
	}
	~Mixed() {
		++g_mixed_dtor;
	}
};

template <class T>
using Triple = T[3];

template <class T>
struct Box {
	T value;
	char tag;
};

using WideTriple = Triple<long long>;
using ByteTriple = Triple<char>;
using MixedTriple = Triple<Mixed>;
// A template-specialization leaf has no canonical Record entity, so this alias
// exercises the fact's size bridge through the instantiated class's TypeInfo.
using BoxTriple = Triple<Box<long long>>;

static bool checkMixed(Mixed* leaves, int count) {
	for (int i = 0; i < count; ++i) {
		const int expected = i + 1;
		if (leaves[i].c != static_cast<char>(expected + 32) ||
			leaves[i].s != static_cast<short>(expected * 3) ||
			leaves[i].big != 7000000000LL + expected) {
			return false;
		}
	}
	return true;
}

int main() {
#if defined(_WIN32)
	g_track_heap = true;
#endif

	WideTriple* wides = new WideTriple[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 3; ++j) {
			wides[i][j] = 1000LL + i * 3 + j;
		}
	}
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 3; ++j) {
			if (wides[i][j] != 1000LL + i * 3 + j) {
				return 1;
			}
		}
	}
#if defined(_WIN32)
	if (g_requested != 2 * sizeof(long long) * 3) {
		return 2;
	}
#endif
	delete[] wides;

	ByteTriple* bytes = new ByteTriple[4];
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 3; ++j) {
			bytes[i][j] = static_cast<char>(i * 3 + j + 1);
		}
	}
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 3; ++j) {
			if (bytes[i][j] != static_cast<char>(i * 3 + j + 1)) {
				return 3;
			}
		}
	}
#if defined(_WIN32)
	if (g_requested != 4 * sizeof(char) * 3) {
		return 4;
	}
#endif
	delete[] bytes;

	MixedTriple* mixed = new MixedTriple[2];
	if (g_mixed_ctor != 6 || !checkMixed(&mixed[0][0], 6)) {
		return 5;
	}
#if defined(_WIN32)
	if (g_requested != 2 * sizeof(Mixed) * 3 + sizeof(Size)) {
		return 6;
	}
#endif
	delete[] mixed;
	if (g_mixed_dtor != 6) {
		return 7;
	}

	BoxTriple* boxes = new BoxTriple[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 3; ++j) {
			boxes[i][j].value = 2000LL + i * 3 + j;
			boxes[i][j].tag = static_cast<char>('a' + i * 3 + j);
		}
	}
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 3; ++j) {
			if (boxes[i][j].value != 2000LL + i * 3 + j || boxes[i][j].tag != static_cast<char>('a' + i * 3 + j)) {
				return 8;
			}
		}
	}
#if defined(_WIN32)
	if (g_requested != 2 * sizeof(Box<long long>) * 3) {
		return 9;
	}
#endif
	delete[] boxes;

#if defined(_WIN32)
	g_track_heap = false;
#endif
	return 0;
}
