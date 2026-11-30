// A trailing cv-qualifier on an alias name qualifies the aliased object:
// `Pointer const` is `int* const`, not `const int*`.
using Pointer = int*;
using TrailingConst = Pointer const;
using LeadingConst = const Pointer;
using TrailingVolatile = Pointer volatile;
using TrailingConstVolatile = Pointer const volatile;
using First = Pointer;
using Chained = First const;
using ChainedAgain = Chained;

static_assert(__is_same(TrailingConst, int* const));
static_assert(__is_same(LeadingConst, int* const));
static_assert(__is_same(TrailingVolatile, int* volatile));
static_assert(__is_same(TrailingConstVolatile, int* const volatile));
static_assert(__is_same(Chained, int* const));
static_assert(__is_same(ChainedAgain, int* const));
static_assert(!__is_same(TrailingConst, const int*));
static_assert(!__is_same(LeadingConst, const int*));
static_assert(!__is_same(Chained, const int*));
static_assert(!__is_same(TrailingConst, int*));

struct Record {
	long long value;
};

using RecordPointer = Record*;
using RecordQualified = RecordPointer const;

static_assert(__is_same(RecordQualified, Record* const));
static_assert(!__is_same(RecordQualified, const Record*));

int read(RecordQualified pointer) { return pointer->value == 41 ? 0 : 1; }

int main() {
	Record record{41};
	RecordPointer mutable_pointer = &record;
	RecordQualified fixed_pointer = &record;
	RecordQualified chained_pointer = fixed_pointer;
	return read(mutable_pointer) == 0 && read(fixed_pointer) == 0 && read(chained_pointer) == 0 && fixed_pointer == chained_pointer ? 0 : 1;
}
