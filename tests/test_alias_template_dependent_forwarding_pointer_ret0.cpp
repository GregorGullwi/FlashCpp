template<class T>
using Ptr = T*;

template<class T>
using DoublePtr = Ptr<T>*;

template<class T>
using ConstDoublePtr = Ptr<T>* const;

using ForwardedDouble = DoublePtr<short>;
using QualifiedForwardedDouble = ConstDoublePtr<const short>;

static_assert(__is_same(DoublePtr<short>, short**));
static_assert(__is_same(ForwardedDouble, short**));
static_assert(__is_same(Ptr<short>, short*));
static_assert(__is_same(ConstDoublePtr<const short>, const short** const));
static_assert(__is_same(QualifiedForwardedDouble, const short** const));
static_assert(!__is_same(DoublePtr<short>, short*));

struct Record {
	long long value;
};

int read(Ptr<Record> pointer) { return pointer->value == 41 ? 2 : 3; }
int read(DoublePtr<Record> pointer) { return (*pointer)->value == 41 ? 0 : 1; }

int main() {
	Record record{41};
	Ptr<Record> pointer = &record;
	DoublePtr<Record> outer = &pointer;
	return read(pointer) == 2 && read(outer) == 0 ? 0 : 1;
}
