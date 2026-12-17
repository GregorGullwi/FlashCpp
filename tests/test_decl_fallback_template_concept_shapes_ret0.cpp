// Template counts, concepts, and declaration order exercise expression shapes
// formerly read through the slot-type fallback without depending on a specific
// standard library implementation. Both narrow and wide native types are checked.
struct NarrowWide {
	short narrow;
	long long wide;
};

template <class T>
struct Holder {
	T value{};
	constexpr T get() const noexcept {
		return value;
	}
};

template <class T>
int traitExpression(T value) {
	return __is_same(T, int) + value;
}

template <class T>
constexpr int readMixed(T value) {
	Holder<T> holder{};
	holder.value = value;
	return static_cast<int>(holder.get()) + 1;
}

static_assert(readMixed<short>(7) == 8);
static_assert(readMixed<long long>(19) == 20);

struct LifetimeProbe {
	int value;
};

template <class T>
concept HasPseudoDestructor = requires(T value) {
	value.~T();
};

template <class T>
concept HasConstructExpression = requires(T value) {
	T(value);
};

static_assert(HasPseudoDestructor<LifetimeProbe>);
static_assert(HasConstructExpression<int>);
static_assert(HasConstructExpression<long long>);

long long wideAdd(long long value) {
	return value + 3;
}

int main() {
	NarrowWide pair{4, 50};
	int sum = readMixed<short>(pair.narrow) + readMixed<long long>(pair.wide) - 2;
	sum += static_cast<int>(wideAdd(pair.wide)) - 53;
	Holder<NarrowWide*> pointerHolder{&pair};
	sum += (pointerHolder.get()->narrow + pointerHolder.get()->wide == 54) ? 1 : 0;
	sum += traitExpression<int>(1) == 2 ? 1 : 0;
	sum += traitExpression<long long>(1) == 1 ? 1 : 0;
	auto lambda = [sum](int extra) { return sum + extra; };
	sum = lambda(0);
	return sum == 57 ? 0 : 1;
}
