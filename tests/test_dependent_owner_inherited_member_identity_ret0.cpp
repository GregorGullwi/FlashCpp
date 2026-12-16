// A dependent class-template owner must publish its resolved primary through
// canonical declaration identity so a use-time generated name such as
// `Derived$hash::Inner` resolves the inherited member template without stripping
// a `$hash` suffix or falling back to an unqualified spelling. Both owners below
// have the same unqualified spelling and the same member spelling, so a
// spelling- or hash-based recovery selects the first namespace's primary and one
// of the static_asserts fails.
//
// NON-VACUITY: on the compatibility bridge `right::Derived<char>::value` and
// `late::Derived<char>::value` resolved to the first namespace's inherited
// member (114) instead of their own (214 / 314). The identity path below yields
// the distinct values. Keep the owners' spellings and member-argument shapes
// equal so a spelling recovery keeps colliding.
struct Wide {
	long long big;
	unsigned short small;
};

namespace left {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 100 + static_cast<int>(sizeof(T)) * 10 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
	static constexpr int wide_value = Derived<T>::template Inner<Wide>::tag;
	static constexpr int pointer_value = Derived<T>::template Inner<int*>::tag;
};

}

namespace right {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 200 + static_cast<int>(sizeof(T)) * 10 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
	static constexpr int wide_value = Derived<T>::template Inner<Wide>::tag;
	static constexpr int pointer_value = Derived<T>::template Inner<int*>::tag;
};

}

// First use is before the second namespace's Derived is requested.
constexpr int left_value = left::Derived<char>::value;
constexpr int left_long_value = left::Derived<long long>::value;
constexpr int right_value = right::Derived<char>::value;

// A concrete class-template specialization owner keeps its own member template
// identity rather than borrowing the same member name from another owner.
template <int N>
struct Marked {
	template <class U>
	struct Inner {
		static constexpr int tag = -1;
	};
};

template <>
struct Marked<4> {
	template <class U>
	struct Inner {
		static constexpr int tag = 4000 + static_cast<int>(sizeof(U));
	};
};

constexpr int marked_value = Marked<4>::Inner<long long>::tag;

// Reversed declaration/use order: a third same-spelled primary is declared only
// after both earlier owners were used. Its generated label must not reuse either
// earlier owner's inherited member.
namespace late {

template <class T>
struct Base {
	template <class U>
	struct Inner {
		static constexpr int tag = 300 + static_cast<int>(sizeof(T)) * 10 + static_cast<int>(sizeof(U));
	};
};

template <class T>
struct Derived : Base<T> {
	static constexpr int value = Derived<T>::template Inner<int>::tag;
};

}

constexpr int late_value = late::Derived<char>::value;
constexpr int left_wide = left::Derived<char>::wide_value;
constexpr int left_pointer = left::Derived<char>::pointer_value;
constexpr int right_wide = right::Derived<char>::wide_value;
constexpr int right_pointer = right::Derived<char>::pointer_value;

// sizeof(Wide) is 16 and sizeof(int*) is 8 on the target ABIs.
static_assert(left_value == 114 && left_long_value == 184);
static_assert(right_value == 214 && late_value == 314);
static_assert(left_wide == 126 && left_pointer == 118);
static_assert(right_wide == 226 && right_pointer == 218);
static_assert(marked_value == 4008);

int main() {
	if (left_value != 114 || left_long_value != 184) {
		return 1;
	}
	if (right_value != 214 || late_value != 314) {
		return 2;
	}
	if (left_wide != 126 || left_pointer != 118) {
		return 3;
	}
	if (right_wide != 226 || right_pointer != 218) {
		return 4;
	}
	if (marked_value != 4008) {
		return 5;
	}
	return 0;
}
