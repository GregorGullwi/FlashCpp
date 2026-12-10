// The canonical constructor schema must carry the real first-parameter type of
// deleted copy/move constructors. A deleted same-type reference candidate binds
// exactly and must beat a viable derived-to-base constructor, including through
// a class-template instantiation and an alias spelling.
struct ShapeBase {
	int tag;
	ShapeBase() : tag(0) {}
};

struct WideDeletedCopy : ShapeBase {
	long long payload;
	WideDeletedCopy() : payload(0) {}
	WideDeletedCopy(WideDeletedCopy& other) = delete;
	WideDeletedCopy(ShapeBase& base) : payload(base.tag) {}
};

template<typename T> struct NarrowDeletedCopy : ShapeBase {
	T payload;
	NarrowDeletedCopy() : payload(T{}) {}
	NarrowDeletedCopy(ShapeBase& base) : payload(static_cast<T>(base.tag)) {}
	NarrowDeletedCopy(NarrowDeletedCopy& other) = delete;
};

struct AliasDeletedMove : ShapeBase {
	using Self = AliasDeletedMove;
	int payload;
	AliasDeletedMove() : payload(0) {}
	AliasDeletedMove(const ShapeBase& base) : payload(base.tag) {}
	AliasDeletedMove(Self&& other) = delete;
};

int main() {
	int failures = 0;
	if (__is_constructible(WideDeletedCopy, WideDeletedCopy&)) {
		failures |= 1;
	}
	if (!__is_constructible(WideDeletedCopy, ShapeBase&)) {
		failures |= 2;
	}
	if (__is_constructible(NarrowDeletedCopy<short>, NarrowDeletedCopy<short>)) {
		failures |= 4;
	}
	if (!__is_constructible(NarrowDeletedCopy<long long>, ShapeBase&)) {
		failures |= 8;
	}
	if (__is_constructible(AliasDeletedMove, AliasDeletedMove&&)) {
		failures |= 16;
	}
	return failures;
}
