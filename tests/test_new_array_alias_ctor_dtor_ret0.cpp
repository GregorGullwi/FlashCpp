// [expr.new]: an array alias names the allocated element, so `new Alias[N]`
// creates N * alias_extent leaf objects. The constructor loop, the delete[]
// cookie count, the destructor loop and the sized delete must all use that
// leaf count with the leaf stride. A wrong count leaves most objects without
// construction and a wrong cookie under-destroys them on delete[].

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

int main() {
#if defined(_WIN32)
	g_track_heap = true;
#endif
	TrackedArray* tracked = new TrackedArray[2];
	if (g_ctor != 16) {
		return 1;
	}
	int ok = 1;
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 8; ++j) {
			Tracked& element = tracked[i][j];
			const int id = i * 8 + j + 1;
			if (element.id != id) {
				ok = 0;
			}
			if (element.c != static_cast<char>(id + 32)) {
				ok = 0;
			}
			if (element.s != static_cast<short>(id * 3)) {
				ok = 0;
			}
			if (element.big != 900000000000LL + id) {
				ok = 0;
			}
		}
	}
	if (ok != 1) {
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
	g_track_heap = false;
#endif

	Boxes* boxes = new Boxes[3];
	if (g_box_ctor != 12) {
		return 4;
	}
	ok = 1;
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

	// Brace-initialized aliases still construct only the supplied initializers.
	// Their cookie must not claim more constructed objects than the loop ran,
	// otherwise delete[] destroys objects that were never constructed.
	g_ctor = 0;
	g_dtor = 0;
	TrackedArray* initialized = new TrackedArray[2]{ {}, {} };
	const int constructed = g_ctor;
	delete[] initialized;
	if (constructed != 2 || g_dtor != constructed) {
		return 8;
	}
	return 0;
}
