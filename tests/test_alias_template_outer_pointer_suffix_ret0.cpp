template<class T>
using Ptr = T*;

using IntChain = Ptr<int>*;
using QualifiedChain = Ptr<const short>* const;

static_assert(__is_same(IntChain, int**));
static_assert(__is_same(QualifiedChain, const short** const));

// Add 95 pointer levels to a specialization that already denotes one.
using DeepChain = Ptr<int>***********************************************************************************************;
static_assert(__is_same(DeepChain, int************************************************************************************************));

struct Record {
	long long value;
};

int read(Ptr<Record>* pointer) { return (*pointer)->value == 41 ? 0 : 1; }
int read(Ptr<Record>) { return 2; }

int main() {
	Record record{41};
	Ptr<Record> pointer = &record;
	Ptr<Record>* outer = &pointer;
	return read(pointer) == 2 && read(outer) == 0 ? 0 : 1;
}
