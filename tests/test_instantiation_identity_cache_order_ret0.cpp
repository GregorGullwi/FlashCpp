// The class-template instantiation cache is keyed by the canonical
// specialization identity of the request: the published primary TemplateDeclId
// and its converted argument links, held in context-owned storage. Two
// same-spelled templates in different namespaces, mixed native widths and a
// struct argument must keep distinct cached results, and re-requesting a
// specialization after another namespace has populated it must return the same
// result. The second primary is published only after the first request so the
// flat name-stem disambiguator cannot rely on both primaries being visible at
// the first use. Pointer, reference and other structurally modified arguments
// fail closed to the flat compatibility key rather than trusting a flattened
// projection.
// This file varies the argument shape across the two namespaces, so it keeps
// broad cache coverage but cannot isolate the generated-name collision on its
// own. The load-bearing reversed-order case is
// test_specialization_generated_name_namespace_collision_ret0.cpp: identical
// spelling and arguments in two namespaces used to share the unqualified
// `Local$hash` type-map row, and its repeated reads change when canonical
// identity or the qualified declaration label is bypassed. See
// docs/KNOWN_ISSUES.md ("Specialization identity registry follow-ups").
struct Wide {
	long long big;
	unsigned short small;
};

namespace early {
template <class T>
struct Pick {
	static constexpr int tag = 0;
};

template <>
struct Pick<int> {
	static constexpr int tag = 11;
};

template <>
struct Pick<Wide> {
	static constexpr int tag = 13;
};

template <class T>
struct Pick<T*> {
	static constexpr int tag = 12;
};
}

constexpr int first_early = early::Pick<int>::tag;

namespace late {
template <class T>
struct Pick {
	static constexpr int tag = 0;
};

template <>
struct Pick<long long> {
	static constexpr int tag = 21;
};

template <class T>
struct Pick<T&> {
	static constexpr int tag = 22;
};
}

// First use order: early, then late; the repeat probes hit the cache after a
// different namespace has populated it.
constexpr int first_late = late::Pick<long long>::tag;
constexpr int repeat_early = early::Pick<int>::tag;
constexpr int repeat_late = late::Pick<long long>::tag;
constexpr int struct_argument = early::Pick<Wide>::tag;
constexpr int pointer_argument = early::Pick<Wide*>::tag;
constexpr int reference_argument = late::Pick<unsigned short&>::tag;

int main() {
	if (first_early != 11 || repeat_early != 11) {
		return 1;
	}
	if (first_late != 21 || repeat_late != 21) {
		return 2;
	}
	if (struct_argument != 13) {
		return 3;
	}
	if (pointer_argument != 12) {
		return 4;
	}
	if (reference_argument != 22) {
		return 5;
	}
	if (early::Pick<long long>::tag != 0 || late::Pick<int>::tag != 0) {
		return 6;
	}
	return 0;
}
