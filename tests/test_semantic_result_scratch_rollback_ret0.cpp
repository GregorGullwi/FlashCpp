// Behavior guard: a rejected decltype default-template-argument probe parses
// through a frontend scratch transaction, and results published before the probe
// must stay usable. The source-level test also passes on the parent compiler;
// the baseline gap was observed with a temporary arena probe (21 records versus
// 3 without the failing default, 18 leaked). Structural assertions live in
// FrontendContextTests, which cannot compile against the unjournaled arena.

struct semantic_result_scratch_owner { long value; };

// The namespace-scope initializer publishes semantic results before the probe.
long semantic_result_scratch_published = 40 + 2;

template<class T, class U = int>
long semantic_result_scratch_expected(T value, U extra) { return value + extra; }

// Deduction fails while reparsing Probe::absent, so the transaction rolls back.
template<class Probe, class U = decltype(Probe::absent)>
int semantic_result_scratch_rejected(Probe) { return 1; }
int semantic_result_scratch_rejected(semantic_result_scratch_owner) { return 7; }

int main() {
	semantic_result_scratch_owner owner{40};
	const long still_published = semantic_result_scratch_expected(semantic_result_scratch_published, 0);
	const int selected_after_rollback = semantic_result_scratch_rejected(owner);
	return still_published == 42 && selected_after_rollback == 7 ? 0 : 1;
}
