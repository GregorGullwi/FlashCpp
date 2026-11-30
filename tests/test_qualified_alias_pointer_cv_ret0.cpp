// A globally qualified namespace alias must keep the pointer-level cv carried by
// its ordered declarator: `::Trailing` denotes `int* const`, not `int*`.
using Pointer = int*;
using Trailing = Pointer const;
using Leading = const Pointer;
using VolatileQualified = Pointer volatile;
using BothQualified = Pointer const volatile;
using First = Pointer;
using Chained = First const;
using ChainedAgain = Chained;

static_assert(__is_same(Trailing, int* const));
static_assert(__is_same(::Trailing, int* const));
static_assert(__is_same(::Trailing, Trailing));
static_assert(__is_same(Leading, int* const));
static_assert(__is_same(::Leading, int* const));
static_assert(__is_same(::VolatileQualified, int* volatile));
static_assert(__is_same(::BothQualified, int* const volatile));
static_assert(__is_same(::Chained, int* const));
static_assert(__is_same(::ChainedAgain, int* const));
static_assert(!__is_same(::Trailing, int*));
static_assert(!__is_same(::Trailing, const int*));

// Pointee cv must remain distinct from pointer cv in both spellings.
using PointeeConst = const int*;
static_assert(__is_same(::PointeeConst, const int*));
static_assert(!__is_same(::Trailing, ::PointeeConst));
static_assert(!__is_same(::PointeeConst, int* const));

struct Record {
	long long value;
};
using RecordPointer = Record*;
using RecordQualified = RecordPointer const;

static_assert(__is_same(RecordQualified, Record* const));
static_assert(__is_same(::RecordQualified, Record* const));
static_assert(!__is_same(::RecordQualified, const Record*));

int classify(int*) { return 0; }
int classify(const int*) { return 1; }
int classifyRecord(Record*) { return 0; }
int classifyRecord(const Record*) { return 1; }

int readQualified(::Trailing pointer, ::RecordQualified record_pointer) {
	return classify(pointer) == 0 && classifyRecord(record_pointer) == 0 && record_pointer->value == 41 ? 0 : 1;
}

int main() {
	int value = 7;
	Trailing pointer = &value;
	Record record{41};
	RecordQualified record_pointer = &record;
	return readQualified(pointer, record_pointer);
}
