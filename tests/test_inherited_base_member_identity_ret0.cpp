// Inherited member templates must resolve through the owner's published primary
// identity, not an unqualified base spelling. Three same-named `Base`/`Derived`/
// `Inner` template families live in different namespaces; a spelling-based
// recovery of `Base::Inner` selects the first namespace's member for all three.
//
// NON-VACUITY: the companion native regression checks the published-primary ->
// OwnerId -> member TemplateDeclId decision directly, including an unstamped
// base that fails closed. This source test covers the observable behavior of the
// same rule across namespaces with mixed native widths, a struct and a pointer,
// a dependent owner, and reversed declaration/use order. Keep the three
// families' spellings equal so a spelling lookup keeps colliding.
struct WideInheritedMember {
	long long big;
	unsigned short small;
};

namespace left_base {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 100 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
	static constexpr int wide = Derived<T>::template Inner<WideInheritedMember>::tag;
	static constexpr int pointer = Derived<T>::template Inner<int*>::tag;
};

}

constexpr int left_value = left_base::Derived<char>::value;
constexpr int left_wide = left_base::Derived<char>::wide;
constexpr int left_pointer = left_base::Derived<char>::pointer;

namespace right_base {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 200 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
	static constexpr int wide = Derived<T>::template Inner<WideInheritedMember>::tag;
	static constexpr int pointer = Derived<T>::template Inner<int*>::tag;
};

}

constexpr int right_value = right_base::Derived<char>::value;
constexpr int right_wide = right_base::Derived<char>::wide;
constexpr int right_pointer = right_base::Derived<char>::pointer;

// Reversed declaration/use order: this family is declared only after all
// earlier owners were used and must not borrow an earlier owner's member.
namespace late_base {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 300 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int*>::tag;
};

}

constexpr int late_value = late_base::Derived<long long>::value;

static_assert(left_value == 104 && left_wide == 116 && left_pointer == 108);
static_assert(right_value == 204 && right_wide == 216 && right_pointer == 208);
static_assert(late_value == 308);

int main() {
	if (left_value != 104 || left_wide != 116 || left_pointer != 108) {
		return 1;
	}
	if (right_value != 204 || right_wide != 216 || right_pointer != 208) {
		return 2;
	}
	if (late_value != 308) {
		return 3;
	}
	return 0;
}
