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

// An explicitly defaulted copy constructor is a real overload that a deleted
// move does not suppress; const- and non-const lvalue arguments are both viable.
struct DefaultedCopyDeletedMoveWide {
	long long payload;
	DefaultedCopyDeletedMoveWide() : payload(0) {}
	DefaultedCopyDeletedMoveWide(const DefaultedCopyDeletedMoveWide&) = default;
	DefaultedCopyDeletedMoveWide(DefaultedCopyDeletedMoveWide&&) = delete;
};

// Requiring a second argument makes this deleted declaration a non-special
// constructor, so the implicit copy constructor remains viable.
struct DeletedNonSpecialCopyShape {
	char tag;
	DeletedNonSpecialCopyShape() : tag(0) {}
	DeletedNonSpecialCopyShape(DeletedNonSpecialCopyShape&, int) = delete;
};

// A deleted non-const copy constructor does not suppress an explicitly
// defaulted const copy constructor.
struct DeletedLvalueCopyDefaultedConstCopy {
	short payload;
	DeletedLvalueCopyDefaultedConstCopy() : payload(0) {}
	DeletedLvalueCopyDefaultedConstCopy(DeletedLvalueCopyDefaultedConstCopy&) = delete;
	DeletedLvalueCopyDefaultedConstCopy(const DeletedLvalueCopyDefaultedConstCopy&) = default;
};

struct DefaultedCopyDeletedMoveNarrow {
	char payload;
	DefaultedCopyDeletedMoveNarrow() : payload(0) {}
	DefaultedCopyDeletedMoveNarrow(const DefaultedCopyDeletedMoveNarrow&) = default;
	DefaultedCopyDeletedMoveNarrow(DefaultedCopyDeletedMoveNarrow&&) = delete;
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
	if (!__is_constructible(DefaultedCopyDeletedMoveWide, const DefaultedCopyDeletedMoveWide&)) {
		failures |= 32;
	}
	if (!__is_constructible(DeletedNonSpecialCopyShape, DeletedNonSpecialCopyShape&)) {
		failures |= 64;
	}
	if (!__is_constructible(DeletedLvalueCopyDefaultedConstCopy, const DeletedLvalueCopyDefaultedConstCopy&)) {
		failures |= 128;
	}
	if (!__is_constructible(DefaultedCopyDeletedMoveNarrow, DefaultedCopyDeletedMoveNarrow&)) {
		failures |= 256;
	}
	return failures;
}
