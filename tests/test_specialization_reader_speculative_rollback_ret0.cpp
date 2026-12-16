// A rejected speculative probe can publish NTTP value bindings that its scratch
// transaction rolls back. A later spelling-only read of the same specialization
// must rebuild the key from the argument's published facts, not from a stale
// binding, and must still select the exact specialization's initializer. The
// probe uses an alias-shaped converted argument and two native widths, then the
// direct and unqualified spellings reread the same declarations.
template <unsigned N>
struct Converted {
	static constexpr int tag = 0;
};

template <>
struct Converted<4294967295u> {
	static constexpr int tag = 71;
};

template <class T, T Value>
struct Marked {
	static constexpr int tag = 0;
};

template <>
struct Marked<int, 7> {
	static constexpr int tag = 21;
};

template <>
struct Marked<long long, 7> {
	static constexpr int tag = 22;
};

struct Wide {
	long long value;
};

template <int N>
struct Forwarded {
	using type = Converted<N>;
};

template <class T>
concept HasMissing = requires(T value) { value.definitely_missing_member(); };

template <class T>
concept RejectedAliasProbe = requires { typename Forwarded<-1>::type; } && HasMissing<T>;

template <class T>
concept RejectedValueProbe = requires { Marked<int, 7>::tag; } && HasMissing<T>;

static_assert(!RejectedAliasProbe<int>);
static_assert(!RejectedAliasProbe<Wide>);
static_assert(!RejectedValueProbe<long long>);

// Spelling-only reads after the rolled-back speculative passes.
constexpr int from_alias = Forwarded<-1>::type::tag;
constexpr int from_direct = Converted<4294967295u>::tag;
constexpr int marked_int = Marked<int, 7>::tag;
constexpr int marked_wide = Marked<long long, 7>::tag;

static_assert(from_alias == 71 && from_direct == 71);
static_assert(marked_int == 21 && marked_wide == 22);

int main() {
	if (from_alias != 71 || from_direct != 71) {
		return 1;
	}
	if (marked_int != 21 || marked_wide != 22) {
		return 2;
	}
	if (Converted<1u>::tag != 0 || Marked<short, 7>::tag != 0) {
		return 3;
	}
	return 0;
}
