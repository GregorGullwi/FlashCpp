// A trailing cv-qualifier on a member alias name qualifies the aliased object:
// `Qualified = Pointer const` denotes `int* const`, not `const int*`.
using Pointer = int*;

struct Holder {
	using Qualified = Pointer const;
	using Leading = const Pointer;
	using VolatileQualified = Pointer volatile;
	using BothQualified = Pointer const volatile;
	using First = Pointer;
	using Chained = First const;

	// Unqualified lookup inside the class body.
	static_assert(__is_same(Qualified, int* const));
	static_assert(__is_same(Leading, int* const));
	static_assert(__is_same(VolatileQualified, int* volatile));
	static_assert(__is_same(BothQualified, int* const volatile));
	static_assert(__is_same(Chained, int* const));
	static_assert(!__is_same(Qualified, const int*));
	static_assert(!__is_same(Qualified, int*));
};

// Qualified lookup outside the class.
static_assert(__is_same(Holder::Qualified, int* const));
static_assert(__is_same(Holder::Leading, int* const));
static_assert(__is_same(Holder::VolatileQualified, int* volatile));
static_assert(__is_same(Holder::BothQualified, int* const volatile));
static_assert(__is_same(Holder::Chained, int* const));
static_assert(!__is_same(Holder::Qualified, const int*));
static_assert(!__is_same(Holder::Qualified, int*));

// A pointer object decays to an exact int* argument; a pointer to const
// selects the const int* overload instead.
int classify(int*) { return 0; }
int classify(const int*) { return 1; }

struct Record {
	long long value;
};
using RecordPointer = Record*;
struct RecordHolder {
	using Qualified = RecordPointer const;
};
static_assert(__is_same(RecordHolder::Qualified, Record* const));
static_assert(!__is_same(RecordHolder::Qualified, const Record*));

int classifyRecord(Record*) { return 0; }
int classifyRecord(const Record*) { return 1; }

int main() {
	int value = 7;
	Holder::Qualified pointer = &value;
	Record record{41};
	RecordHolder::Qualified record_pointer = &record;
	return classify(pointer) == 0 && classifyRecord(record_pointer) == 0 && record_pointer->value == 41 ? 0 : 1;
}
