// Two translation units each declare their own `namespace { struct Anon; }` and
// instantiate the same function template with it. The anonymous namespace is a
// distinct namespace per translation unit, so the instantiation must be a
// translation-unit-local symbol: a shared external (or weak) symbol would let
// one unit's definition satisfy the other and the sizes would collapse to one.
// This case is Linux-only (`run_all_tests.ps1` excludes it): only the ELF writer
// gives an anonymous-namespace owner local binding, while COFF symbols stay
// external (see docs/KNOWN_ISSUES.md).
namespace {
struct Anon {
	int value;
};
}

template<class T>
int anonymousWidth() {
	return static_cast<int>(sizeof(T));
}

int firstTranslationUnitWidth() {
	return anonymousWidth<Anon>();
}
