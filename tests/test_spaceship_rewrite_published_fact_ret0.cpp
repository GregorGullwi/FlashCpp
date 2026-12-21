// Rewritten comparisons select one concrete <=> in sema and publish the rewrite
// on the expression's ExprId. The category is a reduced non-std type: lowering
// must call its operators against literal 0 instead of assuming an int result.
struct Ord {
	int v;
	constexpr explicit Ord(int x) : v(x) {}
};

constexpr bool operator==(Ord a, int b) { return a.v == b; }
constexpr bool operator!=(Ord a, int b) { return a.v != b; }
constexpr bool operator<(Ord a, int b) { return a.v < b; }
constexpr bool operator>(Ord a, int b) { return a.v > b; }
constexpr bool operator<=(Ord a, int b) { return a.v <= b; }
constexpr bool operator>=(Ord a, int b) { return a.v >= b; }

// The standard comparison-category contract also supplies the reversed forms
// used when a synthesized candidate reads 0 @ (y <=> x) ([over.match.oper]/8).
constexpr bool operator==(int a, Ord b) { return a == b.v; }
constexpr bool operator!=(int a, Ord b) { return a != b.v; }
constexpr bool operator<(int a, Ord b) { return a < b.v; }
constexpr bool operator>(int a, Ord b) { return a > b.v; }
constexpr bool operator<=(int a, Ord b) { return a <= b.v; }
constexpr bool operator>=(int a, Ord b) { return a >= b.v; }

template <typename T, typename U> struct IsSameType { static constexpr bool value = false; };
template <typename T> struct IsSameType<T, T> { static constexpr bool value = true; };

struct MemberKey {
	short small;
	int wide;

	int tag() const { return 7; }

	constexpr Ord operator<=>(const MemberKey& other) const {
		if (small != other.small)
			return Ord(small < other.small ? -1 : 1);
		return Ord(wide < other.wide ? -1 : (wide > other.wide ? 1 : 0));
	}
};

struct FreeKey {
	char letter;
	long long count;
};

constexpr Ord operator<=>(const FreeKey& lhs, const FreeKey& rhs) {
	if (lhs.letter != rhs.letter)
		return Ord(lhs.letter < rhs.letter ? -1 : 1);
	return Ord(lhs.count < rhs.count ? -1 : (lhs.count > rhs.count ? 1 : 0));
}

// A non-rewritten operator< must beat the <=>-based rewrite ([over.match.best]/2.8).
struct ExactWins {
	int value;
	constexpr Ord operator<=>(const ExactWins& other) const { return Ord(value - other.value); }
	constexpr bool operator<(const ExactWins&) const { return false; }
};

// Rewritten candidates with reversed operand order: 1 < MixedMember selects
// MixedMember::operator<=>(int) as a synthesized candidate, then reads 0 < (m <=> 1).
struct MixedMember {
	int value;
	constexpr Ord operator<=>(int rhs) const { return Ord(value - rhs); }
};

struct MixedFree { int value; };
constexpr Ord operator<=>(const MixedFree& lhs, int rhs) { return Ord(lhs.value - rhs); }

int main() {
	const MemberKey a{1, 2};
	const MemberKey b{1, 3};
	const MemberKey equal{1, 2};
	const FreeKey fa{'a', 10};
	const FreeKey fb{'b', 10};
	const FreeKey fequal{'a', 10};

	static_assert(IsSameType<decltype(a < b), bool>::value, "rewritten comparison result must be bool");
	static_assert(IsSameType<decltype(a <=> b), Ord>::value, "direct <=> keeps its category type");

	bool ok = true;
	ok = ok && (a < b) && (b > a) && (a <= equal) && (a >= equal);
	// Legacy over-permission: user-provided <=> does not implicitly declare == in C++20.
	ok = ok && (a == equal) && (a != b);
	ok = ok && (fa < fb) && (fb > fa) && (fa <= fequal) && (fa >= fequal);
	// Same legacy deviation for the free operator<=> case.
	ok = ok && (fa == fequal) && (fa != fb);

	auto category = a <=> b;
	Ord kept_category = category;
	bool typed_result = a < b;
	ok = ok && (kept_category.v == -1) && typed_result;

	const ExactWins x{1};
	const ExactWins y{2};
	// != from user-provided <=> is also legacy, not conformant C++20 equality rewriting.
	ok = ok && !(x < y) && (x != y);

	const MixedMember m{5};
	const MixedFree f{5};
	ok = ok && (1 < m) && (1 < f);
	ok = ok && !(9 < m) && !(9 < f);

	return ok ? 0 : 42;
}
