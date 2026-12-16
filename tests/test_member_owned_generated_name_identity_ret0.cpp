// Member-owned generated names must not decide lookup. Two explicit full
// specializations that each declare the same member template with the same
// member arguments used to share one unqualified `Inner$hash` type-map row, so
// `Outer<1>::Inner<int>::tag` and `Outer<2>::Inner<int>::tag` collapsed. The
// generated label is now owner-qualified when the enclosing owner is a concrete
// class-template specialization. Canonical identity decides lookup, selection
// and equality where keyable; for identity-less member-owned requests this label
// only disambiguates the flat instantiation cache key.
//
// NON-VACUITY: in a temporary bypass build that removed only the concrete-owner
// early return in getClassTemplateInstanceKeyStem, `second_owner` resolved to 11
// (the first specialization's tag) instead of 22 and the first static_assert
// below failed; with the early return present `second_owner` is 22. Keep the
// same member spelling and argument shape in both specializations: varying them
// would hide the collision this regression protects.
struct Wide {
	long long big;
	unsigned short small;
};

template <int N>
struct Outer {
	template <class T>
	struct Inner {
		static constexpr int tag = -1;
	};
};

template <>
struct Outer<1> {
	template <class T>
	struct Inner {
		static constexpr int tag = 11;
	};

	template <class T>
	struct Inner<T*> {
		static constexpr int tag = 12;
	};
};

template <>
struct Outer<2> {
	template <class T>
	struct Inner {
		static constexpr int tag = 22;
	};

	template <class T>
	struct Inner<T*> {
		static constexpr int tag = 23;
	};
};

// First use is before the second specialization's member is requested.
constexpr int first_owner = Outer<1>::Inner<int>::tag;
constexpr int second_owner = Outer<2>::Inner<int>::tag;
constexpr int first_wide = Outer<1>::Inner<long long>::tag;
constexpr int second_wide = Outer<2>::Inner<long long>::tag;

// Namespace-distinct full specializations of the same unqualified name keep
// their own generated labels and canonical identities. Mixed native widths and
// a struct argument exercise distinct argument identities.
namespace one {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 71;
};

template <>
struct Local<Wide> {
	static constexpr int tag = 73;
};
}

namespace two {
template <class T>
struct Local {
	static constexpr int tag = 0;
};

template <>
struct Local<int> {
	static constexpr int tag = 72;
};

template <>
struct Local<Wide> {
	static constexpr int tag = 74;
};
}

constexpr int one_first = one::Local<int>::tag;
constexpr int two_first = two::Local<int>::tag;
constexpr int one_repeat = one::Local<int>::tag;
constexpr int one_struct = one::Local<Wide>::tag;
constexpr int two_struct = two::Local<Wide>::tag;

// A value argument exercises the converted-argument identity component.
template <class T, T Value>
struct Marked {
	template <class U>
	struct Inner {
		static constexpr int tag = -1;
	};
};

template <>
struct Marked<int, 7> {
	template <class U>
	struct Inner {
		static constexpr int tag = 31;
	};
};

template <>
struct Marked<long long, 7> {
	template <class U>
	struct Inner {
		static constexpr int tag = 32;
	};
};

constexpr int marked_int = Marked<int, 7>::Inner<int>::tag;
constexpr int marked_long = Marked<long long, 7>::Inner<int>::tag;

static_assert(first_owner == 11 && second_owner == 22);
static_assert(first_wide == 11 && second_wide == 22);
static_assert(Outer<1>::Inner<int*>::tag == 12 && Outer<2>::Inner<int*>::tag == 23);
static_assert(one_first == 71 && two_first == 72 && one_repeat == 71);
static_assert(one_struct == 73 && two_struct == 74);
static_assert(marked_int == 31 && marked_long == 32);

int main() {
	if (first_owner != 11 || second_owner != 22) {
		return 1;
	}
	if (first_wide != 11 || second_wide != 22) {
		return 2;
	}
	if (Outer<1>::Inner<int*>::tag != 12 || Outer<2>::Inner<int*>::tag != 23) {
		return 3;
	}
	if (one_first != 71 || two_first != 72 || one_repeat != 71) {
		return 4;
	}
	if (one_struct != 73 || two_struct != 74) {
		return 5;
	}
	if (marked_int != 31 || marked_long != 32) {
		return 6;
	}
	if (Outer<1>::Inner<Wide>::tag != 11 || Outer<2>::Inner<Wide>::tag != 22) {
		return 7;
	}
	return 0;
}
