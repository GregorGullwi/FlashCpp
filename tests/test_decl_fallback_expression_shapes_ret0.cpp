// Expression shapes that previously read a slot's stored type when no
// published semantic result was available now consume normalized published
// results. Mixed native widths, a struct, a template, and declaration order
// keep each shape observable on the compiled path.
#include <typeinfo>

struct Pair {
	int narrow = 2;
	long wide = 40;
};

template <class T>
struct Box {
	T value{};
	constexpr int read() const noexcept {
		return static_cast<int>(value);
	}
};

int addOne(int value) noexcept {
	return value + 1;
}

int chooseOrThrow(bool take, int value) {
	return take ? value : throw 9;
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunevaluated-expression"
#endif
constexpr int constexprNewValue() {
	int* value = new int(6);
	int result = *value;
	delete value;
	return result + (sizeof(new int(1)) == sizeof(int*) ? 1 : 0);
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
static_assert(constexprNewValue() == 7);

int main() {
	bool ok = true;
	Pair pair{};
	Box<int> small{5};
	Box<long> wide{37};
	ok = ok && (addOne(pair.narrow) + 1 == 4);
	ok = ok && (pair.narrow + 1 == 3);
	ok = ok && (small.read() + wide.read() + 1 == 43);
	int values[3] = {1, 2, 3};
	int* pointer = values;
	ok = ok && (pointer[1] + (2)[values] == 5);
	Pair* pairPointer = &pair;
	ok = ok && (pairPointer->*(&Pair::narrow) + 1 == 3);
	int sizedValue = sizeof(pair) + sizeof(pair.wide) + 1;
	int alignedValue = alignof(Pair) + 1;
	ok = ok && (sizedValue == sizeof(Pair) + sizeof(long) + 1);
	ok = ok && (alignedValue == sizeof(long) + 1);
	ok = ok && (noexcept(addOne(pair.narrow)) + 1 == 2);
	int mutableValue = 3;
	const int& constRef = mutableValue;
	ok = ok && (const_cast<int&>(constRef) + 1 == 4);
	ok = ok && (static_cast<int>(pair.wide) + 1 == 41);
	ok = ok && (reinterpret_cast<long>(&mutableValue) != 0);
	ok = ok && (__is_same(int, int) + 1 == 2);
	ok = ok && (typeid(int) == typeid(int));
	int* allocated = new int(4);
	ok = ok && (*allocated + 4 == 8);
	delete allocated;
	auto lambda = [mutableValue](int add) { return mutableValue + add; };
	ok = ok && (lambda(1) + 1 == 5);
	ok = ok && ([mutableValue](int add) { return mutableValue + add; }(1) + 1 == 5);
	ok = ok && ([](int value) { return value + 2; }(2) + 1 == 5);
	ok = ok && (chooseOrThrow(true, 5) + 1 == 6);
	ok = ok && (Box<int>(3).read() + 1 == 4);
	ok = ok && (int{3} + 2 == 5);
	ok = ok && ((mutableValue = 7, mutableValue + 1) + 1 == 9);
	ok = ok && ((small.read() > 0 ? pair.narrow : static_cast<int>(wide.value)) + 1 == 3);
	return ok ? 0 : 1;
}
