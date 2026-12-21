// Deleted special-member classification must use the canonical identity of the
// first parameter's referent versus the enclosing class, not the source spelling.
// A deleted copy/move suppresses the implicit twin and deletes the implicit copy
// of an enclosing class; an alias or namespace-qualified spelling of the owner
// must still trigger that rule. An alias to a different type is an ordinary
// constructor and must leave the implicit copy intact. Class-template owners add
// their specialization arguments to that identity, so different widths are
// distinct owners even when the constructor parameter is spelled through an alias.
namespace deleted_special_alias {

struct QualifiedDeletedCopy {
	int value;
	QualifiedDeletedCopy() : value(0) {}
	QualifiedDeletedCopy(const deleted_special_alias::QualifiedDeletedCopy&) = delete;
};

}

struct AliasSelfMove {
	using Self = AliasSelfMove;
	long long value;
	AliasSelfMove() : value(0) {}
	AliasSelfMove(Self&&) = delete;
};

template <class T> struct Box {
	using Self = Box;
	T value;
	Box() : value(T{}) {}
	Box(Self&&) = delete;
};

template <class T, class U> struct PartialHost {
	int unused;
};
template <class T> struct PartialHost<T, long long> {
	using Self = PartialHost;
	long long value;
	PartialHost() : value(0) {}
	PartialHost(const Self&) = delete;
};

struct OuterQualifiedCopy {
	deleted_special_alias::QualifiedDeletedCopy member;
	OuterQualifiedCopy() = default;
};

struct OuterAliasMove {
	AliasSelfMove member;
	OuterAliasMove() = default;
};

struct OuterBoxShort {
	Box<short> member;
	OuterBoxShort() = default;
};

struct OuterBoxWide {
	Box<long long> member;
	OuterBoxWide() = default;
};

struct OuterPartial {
	PartialHost<int, long long> member;
	OuterPartial() = default;
};

struct Other {
	int value;
};
using OtherAlias = Other;

struct ControlDifferentAlias {
	int value;
	ControlDifferentAlias() : value(0) {}
	ControlDifferentAlias(const OtherAlias&) = delete;
};

int main() {
	int failures = 0;
	if (__is_constructible(OuterQualifiedCopy, const OuterQualifiedCopy&)) {
		failures |= 1;
	}
	if (__is_constructible(OuterAliasMove, const OuterAliasMove&)) {
		failures |= 2;
	}
	if (!__is_constructible(ControlDifferentAlias, const ControlDifferentAlias&)) {
		failures |= 4;
	}
	if (__is_constructible(AliasSelfMove, AliasSelfMove&&)) {
		failures |= 8;
	}
	if (__is_constructible(OuterBoxShort, const OuterBoxShort&)) {
		failures |= 16;
	}
	if (__is_constructible(OuterBoxWide, const OuterBoxWide&)) {
		failures |= 32;
	}
	if (__is_constructible(OuterPartial, const OuterPartial&)) {
		failures |= 64;
	}
	return failures;
}
