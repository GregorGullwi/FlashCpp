template <class Signature>
struct FixedLast {
	static constexpr int value = 0;
};

template <class R, class... T>
struct FixedLast<R (*)(T*...)> {
	static constexpr int value = 1;
};

template <class R, class... T>
struct FixedLast<R (*)(T&...)> {
	static constexpr int value = 2;
};

template <class R>
struct FixedLast<R (*)()> {
	static constexpr int value = 3;
};

template <class Signature>
struct FixedFirst {
	static constexpr int value = 0;
};

template <class R>
struct FixedFirst<R (*)()> {
	static constexpr int value = 3;
};

template <class R, class... T>
struct FixedFirst<R (*)(T&...)> {
	static constexpr int value = 2;
};

template <class R, class... T>
struct FixedFirst<R (*)(T*...)> {
	static constexpr int value = 1;
};

struct Record {};

using Empty = long long (*)();
using Pointers = short (*)(int*, Record*);
using References = short (*)(int&, Record&);
using Scalars = short (*)(int, Record);

int main() {
	return FixedLast<Empty>::value + FixedFirst<Empty>::value + FixedLast<Pointers>::value +
		FixedFirst<References>::value + FixedLast<Scalars>::value - 9;
}
