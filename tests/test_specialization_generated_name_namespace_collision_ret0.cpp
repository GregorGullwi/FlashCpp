// Same-spelled class templates in different namespaces with identical template
// arguments must stay distinct specializations. A generated `$hash` label built
// from the unqualified instance-key stem used to give `one::Local<int>` and
// `two::Local<int>` one type-map row and one static-member symbol, so a request
// after the second namespace was declared read the later namespace's value.
// The full-specialization declaration sites now derive the label from the
// resolved primary's qualified spelling when a same-name primary conflict
// exists, while canonical identity (primary TemplateDeclId plus converted
// argument links) still decides every lookup, selection and cache decision.
//
// NON-VACUITY: this test is load-bearing, not coverage-only. Before the
// namespace-qualified label, `one_repeat_int` resolved to 21 (two's tag) and
// the `static_assert`s below failed. Bypassing the canonical identity authority
// or restoring the unqualified stem for a conflicting namespace-owned primary
// makes the repeated/unqualified reads collapse again and this test fails.
// Keep the two namespaces at the same spelling AND the same argument shapes:
// varying the argument or the spelling would hide the collision the guard
// protects. Mixed native widths, a struct argument, a pointer partial and a
// value argument exercise the identity components that must stay distinct.
struct Wide {
	long long big;
	unsigned short small;
};

namespace one {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 11;
};

template <>
struct Local<Wide> {
	static constexpr int tag = 13;
};

template <class T>
struct Local<T*> {
	static constexpr int tag = 12;
};
}

// First use is before the second primary is declared.
constexpr int one_first_int = one::Local<int>::tag;

namespace two {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 21;
};

template <>
struct Local<Wide> {
	static constexpr int tag = 23;
};

template <class T>
struct Local<T*> {
	static constexpr int tag = 22;
};
}

// Reversed use order: the second namespace is requested first, then the first
// namespace is repeated after both primaries are visible.
constexpr int two_first_int = two::Local<int>::tag;
constexpr int one_repeat_int = one::Local<int>::tag;
constexpr int two_repeat_int = two::Local<int>::tag;
constexpr int one_wide = one::Local<Wide>::tag;
constexpr int two_wide = two::Local<Wide>::tag;
constexpr int one_pointer = one::Local<Wide*>::tag;
constexpr int two_pointer = two::Local<Wide*>::tag;

template <class T, T Value>
struct Marked {
	static constexpr int tag = 0;
};

template <>
struct Marked<int, 7> {
	static constexpr int tag = 31;
};

template <>
struct Marked<long long, 7> {
	static constexpr int tag = 32;
};

constexpr int marked_int = Marked<int, 7>::tag;
constexpr int marked_long = Marked<long long, 7>::tag;

static_assert(one_first_int == 11 && one_repeat_int == 11);
static_assert(two_first_int == 21 && two_repeat_int == 21);
static_assert(one_wide == 13 && two_wide == 23);
static_assert(one_pointer == 12 && two_pointer == 22);
static_assert(marked_int == 31 && marked_long == 32);

int main() {
	if (one_first_int != 11 || one_repeat_int != 11) {
		return 1;
	}
	if (two_first_int != 21 || two_repeat_int != 21) {
		return 2;
	}
	if (one_wide != 13 || two_wide != 23) {
		return 3;
	}
	if (one_pointer != 12 || two_pointer != 22) {
		return 4;
	}
	if (marked_int != 31 || marked_long != 32) {
		return 5;
	}
	if (one::Local<long long>::tag != 0 || two::Local<long long>::tag != 0) {
		return 6;
	}
	return 0;
}
