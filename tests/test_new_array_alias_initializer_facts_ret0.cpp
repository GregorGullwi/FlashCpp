// [expr.new] initializer-plan facts: sema publishes an ExprId-keyed plan beside
// the allocation fact, mirroring the lowering-side [dcl.init.aggr] brace-elision
// mapping for brace/constructor-initialized new-expressions. Lowering still owns
// emission in this slice, so this regression can only assert the existing
// runtime behavior. The discriminator for the new fact is the --dump-sema-facts
// view of the fact table (per-leaf index, value/explicit flags, selected
// constructor and source token), not a runtime difference; no source form here
// can distinguish the two mappings yet. The too-many-initializers contract is
// covered by test_new_array_alias_too_many_initializers_e1510.cpp, which now
// also exercises sema's plan-time diagnostic.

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

using Pair = Tracked[4];

template <class T>
struct Box {
	T value;
	int tag;

	Box() : value(static_cast<T>(0)), tag(0) {
		++g_box_ctor;
		tag = g_box_ctor;
		value = static_cast<T>(tag + 100);
	}

	Box(T initial_value, int initial_tag) : value(initial_value), tag(initial_tag) {
		++g_box_ctor;
	}

	~Box() {
		++g_box_dtor;
	}
};

using Boxes = Box<long long>[3];

static bool checkTracked(Tracked* leaves, int count) {
	for (int i = 0; i < count; ++i) {
		const int expected = i + 1;
		if (leaves[i].id != expected || leaves[i].c != static_cast<char>(expected + 32) ||
			leaves[i].s != static_cast<short>(expected * 3) || leaves[i].big != 900000000000LL + expected) {
			return false;
		}
	}
	return true;
}

int main() {
#if defined(_WIN32)
	g_track_heap = true;
#endif

	// Native widths outside the alias path: each clause initializes one leaf.
	long long* wides = new long long[4]{ 11LL, 22LL, 33LL };
	if (wides[0] != 11LL || wides[1] != 22LL || wides[2] != 33LL) {
		return 1;
	}
	delete[] wides;

	char* narrows = new char[3]{ 65, 66 };
	if (narrows[0] != 65 || narrows[1] != 66) {
		return 2;
	}
	delete[] narrows;

	// Empty clauses: each braced clause value-initializes a full alias element.
	Pair* empty = new Pair[2]{ {}, {} };
	if (g_ctor != 8 || !checkTracked(&empty[0][0], 8)) {
		return 3;
	}
#if defined(_WIN32)
	if (g_requested != 2 * sizeof(Tracked) * 4 + sizeof(Size)) {
		return 4;
	}
#endif
	delete[] empty;
	if (g_dtor != 8) {
		return 5;
	}

	// Partial: one clause covers four leaves; the trailing four are value-initialized.
	g_ctor = 0;
	g_dtor = 0;
	Pair* partial = new Pair[2]{ {} };
	if (g_ctor != 8 || !checkTracked(&partial[0][0], 8)) {
		return 6;
	}
	delete[] partial;
	if (g_dtor != 8) {
		return 7;
	}

	// Explicit nested clause: leaf 0 uses Tracked(int), the rest use the default ctor.
	g_ctor = 0;
	g_dtor = 0;
	Pair* explicit_leaf = new Pair[1]{ { 42 } };
	if (g_ctor != 4 || explicit_leaf[0][0].id != 42 || explicit_leaf[0][0].big != 900000000042LL) {
		return 8;
	}
	if (explicit_leaf[0][1].id != 2 || explicit_leaf[0][3].id != 4) {
		return 9;
	}
	delete[] explicit_leaf;
	if (g_dtor != 4) {
		return 10;
	}

	// Elided bare clauses fill successive leaves of the first alias element.
	g_ctor = 0;
	g_dtor = 0;
	Pair* elided = new Pair[2]{ 7, 8, 9 };
	if (g_ctor != 8 || elided[0][0].id != 7 || elided[0][1].id != 8 || elided[0][2].id != 9) {
		return 11;
	}
	if (elided[0][3].id != 4 || elided[1][0].id != 5 || elided[1][3].id != 8) {
		return 12;
	}
	delete[] elided;
	if (g_dtor != 8) {
		return 13;
	}

	// Box<T> alias: an empty clause value-initializes one element, the next
	// clause supplies Box(T, int) for its first leaf and elides the others.
	g_box_ctor = 0;
	g_box_dtor = 0;
	Boxes* boxes = new Boxes[2]{ {}, { { 500LL, 600 } } };
	if (g_box_ctor != 6 || boxes[1][0].value != 500LL || boxes[1][0].tag != 600) {
		return 14;
	}
	if (boxes[0][0].tag != 1 || boxes[1][1].tag != 5 || boxes[1][2].tag != 6) {
		return 15;
	}
	delete[] boxes;
	if (g_box_dtor != 6) {
		return 16;
	}

#if defined(_WIN32)
	g_track_heap = false;
#endif
	return 0;
}
