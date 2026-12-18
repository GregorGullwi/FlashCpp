// Focused member-template candidate-probe behavior guard. A rejected pointer
// overload's body must never be instantiated while ranking explicit member
// template candidates, while the selected value overload still materializes and
// runs across mixed native widths, struct arguments, template owners, default
// template arguments, repeated calls, and reversed declaration order. This test
// fails on base fd39024d, where candidate body materialization aborts the
// compilation, and passes on the branch.

struct PayloadRecord {
	short narrow;
	long long wide;
};

struct ForwardSelector {
	template <class U, class V = int>
	long long pick(U* pointer) {
		static_assert(sizeof(U) == 0, "rejected pointer overload body must not instantiate");
		return 1;
	}
	template <class U, class V = int>
	long long pick(U value) {
		return static_cast<long long>(sizeof(U)) + static_cast<long long>(sizeof(V)) + 10;
	}
	template <class U>
	long long deduce(U value) {
		return static_cast<long long>(sizeof(U)) + 30;
	}
};

struct ReverseSelector {
	template <class U, class V = int>
	long long pick(U value) {
		return static_cast<long long>(sizeof(U)) + static_cast<long long>(sizeof(V)) + 20;
	}
	template <class U, class V = int>
	long long pick(U* pointer) {
		static_assert(sizeof(U) == 0, "rejected pointer overload body must not instantiate");
		return 1;
	}
};

template <class T>
struct TemplatedSelector {
	long long bias;
	template <class U, class V = T>
	long long pick(U* pointer) {
		static_assert(sizeof(U) == 0, "rejected pointer overload body must not instantiate");
		return 1;
	}
	template <class U, class V = T>
	long long pick(U value) {
		return static_cast<long long>(sizeof(U)) + static_cast<long long>(sizeof(V)) +
			static_cast<long long>(sizeof(T)) + bias;
	}
};

int main() {
	ForwardSelector forward{};
	ReverseSelector reverse{};
	TemplatedSelector<short> narrow_selector{1};
	TemplatedSelector<int> int_selector{2};
	TemplatedSelector<long long> wide_selector{3};
	TemplatedSelector<PayloadRecord> payload_selector{4};
	PayloadRecord record{2, 9};

	long long total = 0;
	for (int probe = 0; probe < 2; ++probe) {
		total += forward.pick<short>(static_cast<short>(probe));
		total += forward.pick<int>(probe);
		total += forward.pick<long long>(static_cast<long long>(probe));
		total += forward.pick<PayloadRecord>(record);
		total += reverse.pick<short>(static_cast<short>(probe));
		total += reverse.pick<int>(probe);
		total += reverse.pick<PayloadRecord>(record);
		total += forward.deduce(static_cast<short>(probe));
		total += forward.deduce(record);
		total += narrow_selector.pick<int>(probe);
		total += int_selector.pick<short>(static_cast<short>(probe));
		total += wide_selector.pick<int>(probe);
		total += payload_selector.pick<PayloadRecord>(record);
	}
	const long long per_probe =
		(static_cast<long long>(sizeof(short)) + static_cast<long long>(sizeof(int)) + 10) +
		(static_cast<long long>(sizeof(int)) + static_cast<long long>(sizeof(int)) + 10) +
		(static_cast<long long>(sizeof(long long)) + static_cast<long long>(sizeof(int)) + 10) +
		(static_cast<long long>(sizeof(PayloadRecord)) + static_cast<long long>(sizeof(int)) + 10) +
		(static_cast<long long>(sizeof(short)) + static_cast<long long>(sizeof(int)) + 20) +
		(static_cast<long long>(sizeof(int)) + static_cast<long long>(sizeof(int)) + 20) +
		(static_cast<long long>(sizeof(PayloadRecord)) + static_cast<long long>(sizeof(int)) + 20) +
		(static_cast<long long>(sizeof(short)) + 30) +
		(static_cast<long long>(sizeof(PayloadRecord)) + 30) +
		(static_cast<long long>(sizeof(int)) + static_cast<long long>(sizeof(short)) +
		 static_cast<long long>(sizeof(short)) + 1) +
		(static_cast<long long>(sizeof(short)) + static_cast<long long>(sizeof(int)) +
		 static_cast<long long>(sizeof(int)) + 2) +
		(static_cast<long long>(sizeof(int)) + static_cast<long long>(sizeof(long long)) +
		 static_cast<long long>(sizeof(long long)) + 3) +
		(static_cast<long long>(sizeof(PayloadRecord)) + static_cast<long long>(sizeof(PayloadRecord)) +
		 static_cast<long long>(sizeof(PayloadRecord)) + 4);
	return total == per_probe * 2 && record.narrow == 2 && record.wide == 9 ? 42 : 1;
}
