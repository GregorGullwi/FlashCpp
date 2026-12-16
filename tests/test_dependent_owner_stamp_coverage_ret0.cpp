// Every class-template TypeInfo stamp site must publish the resolved primary,
// not just the dependent-placeholder path. A partial specialization stamps its
// pattern row in parse_template_declaration_impl, and its inherited member
// template is later resolved through a generated owner name. If that stamp
// leaves the published primary empty, use-time owner resolution fails closed
// and the member value cannot be read.
//
// NON-VACUITY: an architecture guard rejects replacing the partial-pattern
// stamp's `publishedPrimaryId(&primary)` argument with an empty id. A native
// regression likewise rejects a publishedOwnerClassTemplatePrimary that ignores
// the TypeInfo field. Keep the inherited-member shape and the reversed use
// order: two partial owners with the same declaration shape but distinct
// member values must not share one generated row.
struct WideStamp {
	long long big;
	unsigned short small;
};

template <class T>
struct StampBaseA {
	template <class U>
	struct Inner {
		static constexpr int tag = 10 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct StampHostA : StampBaseA<T> {};

template <class T>
struct StampHostA<T*> : StampBaseA<T*> {};

// First use before the second partial owner is declared.
constexpr int stamp_first = StampHostA<char*>::template Inner<int>::tag;
constexpr int stamp_first_wide = StampHostA<char*>::template Inner<WideStamp>::tag;
constexpr int stamp_first_pointer = StampHostA<char*>::template Inner<int*>::tag;

template <class T>
struct StampBaseB {
	template <class U>
	struct Inner {
		static constexpr int tag = 20 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct StampHostB : StampBaseB<T> {};

template <class T>
struct StampHostB<T*> : StampBaseB<T*> {};

constexpr int stamp_second = StampHostB<char*>::template Inner<int>::tag;
constexpr int stamp_repeat = StampHostA<char*>::template Inner<int>::tag;

// sizeof(WideStamp) is 16 and sizeof(int*) is 8 on the target ABIs.
static_assert(stamp_first == 14 && stamp_second == 24 && stamp_repeat == 14);
static_assert(stamp_first_wide == 26 && stamp_first_pointer == 18);

int main() {
	if (stamp_first != 14 || stamp_second != 24 || stamp_repeat != 14) {
		return 1;
	}
	if (stamp_first_wide != 26 || stamp_first_pointer != 18) {
		return 2;
	}
	return 0;
}
