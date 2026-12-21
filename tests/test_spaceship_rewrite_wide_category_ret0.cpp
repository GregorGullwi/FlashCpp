// A builtin comparison category wider than 32 bits must not be truncated when
// lowering compares the selected <=> result with literal 0.
struct Wide {
	long long big;
	int small;

	long long operator<=>(const Wide& other) const {
		const long long big_difference = big - other.big;
		return big_difference != 0 ? big_difference : static_cast<long long>(small - other.small);
	}
};

int main() {
	const Wide high{0x100000000LL, 1};
	const Wide low{0LL, 1};
	const Wide equal{0x100000000LL, 1};

	bool ok = true;
	ok = ok && (high > low) && (low < high);
	ok = ok && (high >= low) && (low <= high);
	ok = ok && (high == equal) && (high != low);
	ok = ok && !(high < low) && !(low > high);
	return ok ? 0 : 42;
}
