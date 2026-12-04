// A rejected decltype default-template-argument probe allocates candidate-local
// declaration and type state. The committed declarations below precede the
// probe and must remain observable and usable after it is rejected.

struct Committed { long value; };
using CommittedAlias = Committed;
struct Wide { char bytes[9]; };

template<class T, class U = int>
int stableTypeSize(T, U) { return static_cast<int>(sizeof(T)) + static_cast<int>(sizeof(U)); }

// Deduction of this overload fails while reparsing ProbeAlias::missing.
template<class ProbeAlias, class U = decltype(ProbeAlias::missing)>
int ambiguous(ProbeAlias) { return 1; }
int ambiguous(Committed) { return 7; }

int main() {
	Committed committed{42};
	Wide wide{};
	CommittedAlias alias_copy = committed;
	const long committed_sum = static_cast<long>(stableTypeSize(committed, 2)) + static_cast<long>(stableTypeSize(wide, 3)) + alias_copy.value;
	const int after_failed_probe = ambiguous(committed);
	return committed_sum > 0 && after_failed_probe == 7 ? 42 : 1;
}
