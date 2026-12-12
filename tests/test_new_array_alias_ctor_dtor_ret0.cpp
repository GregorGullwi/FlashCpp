// [expr.new]: an array alias names the allocated element, so `new Alias[N]`
// creates N * alias_extent leaf objects. The constructor loop, the delete[]
// cookie count, the destructor loop and the sized delete must all use that
// leaf count with the leaf stride. A wrong count leaves most objects without
// construction and a wrong cookie under-destroys them on delete[].
// A braced new-initializer supplies one clause per alias element; an empty
// clause value-initializes every leaf of that element and clauses may be
// omitted, in which case the missing alias elements are value-initialized.

#if defined(_WIN32)
using Size = decltype(sizeof(0));
extern "C" void* malloc(Size);
extern "C" void free(void*);
extern "C" void abort();

static bool g_track_heap = false;
static void* g_last_allocation = nullptr;
static Size g_allocated_size = 0;
static Size g_deallocated_size = 0;

void* operator new[](Size size) {
	void* pointer = malloc(size == 0 ? 1 : size);
	if (pointer == nullptr) {
		abort();
	}
	if (g_track_heap) {
		g_last_allocation = pointer;
		g_allocated_size = size;
	}
	return pointer;
}

void operator delete[](void* pointer) noexcept {
	free(pointer);
}

void operator delete[](void* pointer, Size size) noexcept {
	if (g_track_heap) {
		if (pointer != g_last_allocation) {
			abort();
		}
		g_deallocated_size = size;
	}
	free(pointer);
}
#endif

static int g_ctor = 0;
static int g_dtor = 0;
static int g_box_ctor = 0;
static int g_box_dtor = 0;

struct Tracked {
	char c;
	short s;
	long long big;
	int id;

	Tracked() : c(0), s(0), big(0), id(0) {
		++g_ctor;
		id = g_ctor;
		c = static_cast<char>(id + 32);
		s = static_cast<short>(id * 3);
		big = 900000000000LL + id;
	}

	Tracked(int value) : c(0), s(0), big(0), id(value) {
		++g_ctor;
		c = static_cast<char>(id + 32);
		s = static_cast<short>(id * 3);
		big = 900000000000LL + id;
	}

	~Tracked() {
		++g_dtor;
	}
};

using TrackedArray = Tracked[8];

template <class T>
struct Box {
	T value;
	int tag;

	Box() : value(static_cast<T>(0)), tag(0) {
		++g_box_ctor;
		tag = g_box_ctor;
		value = static_cast<T>(tag + 100);
	}

	~Box() {
		++g_box_dtor;
	}
};

using Boxes = Box<short>[4];

static int checkTracked(Tracked* array, int count) {
	int ok = 1;
	for (int i = 0; i < count; ++i) {
		Tracked& element = array[i];
		const int expected = i + 1;
		if (element.id != expected || element.c != static_cast<char>(expected + 32) ||
			element.s != static_cast<short>(expected * 3) || element.big != 900000000000LL + expected) {
			ok = 0;
		}
	}
	return ok;
}

int main() {
#if defined(_WIN32)
	g_track_heap = true;
#endif
	TrackedArray* tracked = new TrackedArray[2];
	if (g_ctor != 16) {
		return 1;
	}
	if (checkTracked(&tracked[0][0], 16) != 1) {
		return 2;
	}
	delete[] tracked;
	if (g_dtor != 16) {
		return 3;
	}
#if defined(_WIN32)
	const Size expected_bytes = 2 * sizeof(Tracked) * 8 + sizeof(Size);
	if (g_allocated_size != expected_bytes || g_deallocated_size != expected_bytes) {
		return 7;
	}
#endif

	// Two empty clauses initialize two full alias elements: all 16 leaves must be
	// constructed, carry consecutive ids, and be destroyed on delete[].
	g_ctor = 0;
	g_dtor = 0;
	TrackedArray* initialized = new TrackedArray[2]{ {}, {} };
	if (g_ctor != 16) {
		return 8;
	}
	if (checkTracked(&initialized[0][0], 16) != 1) {
		return 9;
	}
#if defined(_WIN32)
	if (g_allocated_size != expected_bytes || g_deallocated_size != expected_bytes) {
		return 10;
	}
#endif
	delete[] initialized;
	if (g_dtor != 16) {
		return 11;
	}

	// Only one clause is supplied for two alias elements: its 8 leaves are
	// value-initialized and the remaining 8 leaves are value-initialized by the
	// compiler-generated tail loop with the same leaf stride.
	g_ctor = 0;
	g_dtor = 0;
	TrackedArray* partial = new TrackedArray[2]{ {} };
	if (g_ctor != 16) {
		return 12;
	}
	if (checkTracked(&partial[0][0], 16) != 1) {
		return 13;
	}
	delete[] partial;
	if (g_dtor != 16) {
		return 14;
	}

	// An explicit leaf initializer inside a nested clause initializes one leaf of
	// that alias element; the other leaves in the element are value-initialized.
	g_ctor = 0;
	g_dtor = 0;
	TrackedArray* explicit_leaf = new TrackedArray[1]{ { 50 } };
	if (g_ctor != 8) {
		return 15;
	}
	if (explicit_leaf[0][0].id != 50 || explicit_leaf[0][0].c != static_cast<char>(82) ||
		explicit_leaf[0][0].s != static_cast<short>(150) || explicit_leaf[0][0].big != 900000000050LL) {
		return 16;
	}
	if (explicit_leaf[0][1].id != 2 || explicit_leaf[0][7].id != 8) {
		return 17;
	}
	delete[] explicit_leaf;
	if (g_dtor != 8) {
		return 18;
	}

	// Bare-expression clauses use brace elision: the two int clauses fill leaves
	// 0 and 1 of the first alias element, not leaves 0 and 8. The other leaves
	// are value-initialized with consecutive default-constructor ids.
	g_ctor = 0;
	g_dtor = 0;
	TrackedArray* elided = new TrackedArray[2]{ 70, 71 };
	if (g_ctor != 16) {
		return 22;
	}
	if (elided[0][0].id != 70 || elided[0][1].id != 71 || elided[0][0].s != 210 || elided[0][1].big != 900000000071LL) {
		return 23;
	}
	// The two explicit clauses already consumed counter values 1 and 2, so the
	// default-constructed leaves carry ids 3..16 in leaf order.
	if (elided[0][2].id != 3 || elided[0][7].id != 8 || elided[1][0].id != 9 || elided[1][7].id != 16) {
		return 24;
	}
	delete[] elided;
	if (g_dtor != 16) {
		return 25;
	}
#if defined(_WIN32)
	g_track_heap = false;
#endif

	Boxes* boxes = new Boxes[3];
	if (g_box_ctor != 12) {
		return 4;
	}
	int ok = 1;
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 4; ++j) {
			Box<short>& element = boxes[i][j];
			const int tag = i * 4 + j + 1;
			if (element.tag != tag) {
				ok = 0;
			}
			if (element.value != static_cast<short>(tag + 100)) {
				ok = 0;
			}
		}
	}
	if (ok != 1) {
		return 5;
	}
	delete[] boxes;
	if (g_box_dtor != 12) {
		return 6;
	}

	// Brace-initialized Box<T> alias: each clause covers four leaves.
	g_box_ctor = 0;
	g_box_dtor = 0;
	Boxes* initialized_boxes = new Boxes[2]{ {}, {} };
	if (g_box_ctor != 8) {
		return 19;
	}
	ok = 1;
	for (int i = 0; i < 8; ++i) {
		Box<short>& element = (&initialized_boxes[0][0])[i];
		const int tag = i + 1;
		if (element.tag != tag || element.value != static_cast<short>(tag + 100)) {
			ok = 0;
		}
	}
	if (ok != 1) {
		return 20;
	}
	delete[] initialized_boxes;
	if (g_box_dtor != 8) {
		return 21;
	}
	return 0;
}
