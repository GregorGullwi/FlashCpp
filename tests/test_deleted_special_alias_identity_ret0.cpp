// Deleted special-member classification must use the canonical identity of the
// first parameter's referent versus the enclosing class, not the source spelling.
// A deleted copy/move suppresses the implicit twin and deletes the implicit copy
// of an enclosing class; an alias or namespace-qualified spelling of the owner
// must still trigger that rule. An alias to a different type is an ordinary
// constructor and must leave the implicit copy intact.
//
// Class-template patterns and explicit specializations still fail closed here:
// neither the owner nor an alias parameter publishes a canonical identity while
// the pattern is parsed. That residual is tracked separately in KNOWN_ISSUES.md.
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

struct OuterQualifiedCopy {
	deleted_special_alias::QualifiedDeletedCopy member;
	OuterQualifiedCopy() = default;
};

struct OuterAliasMove {
	AliasSelfMove member;
	OuterAliasMove() = default;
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
	return failures;
}
