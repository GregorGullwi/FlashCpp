// sizeof(expression) uses the expression's semantic result type: the right
// operand for a comma and the left operand for an assignment. The constant
// evaluator previously reported the left operand for comma and the operation
// common type for compound assignment, disagreeing with auto deduction.
struct Small {
	char value;
};

struct Large {
	long long first;
	long long second;
	long long third;
};

int main() {
	Small small;
	Large large;
	if (sizeof((small, large)) != sizeof(Large)) {
		return 1;
	}
	// decltype and sizeof must agree on the comma's result type.
	decltype((small, large)) comma_result = large;
	if (sizeof(comma_result) != sizeof((small, large))) {
		return 2;
	}

	short narrow = 3;
	long long wide = 7;
	if (sizeof(narrow += wide) != sizeof(short)) {
		return 3;
	}
	// A simple assignment also has the left operand's type.
	narrow = static_cast<short>(wide);
	if (sizeof(narrow = static_cast<short>(wide)) != sizeof(short)) {
		return 4;
	}
	// Comparison, logical, shift, and arithmetic results keep their own types.
	int left = 3;
	int right = 5;
	if (sizeof(left == right) != sizeof(bool) || sizeof(left < right) != sizeof(bool)) {
		return 5;
	}
	if (sizeof(left && right) != sizeof(bool)) {
		return 6;
	}
	if (sizeof(left << 1) != sizeof(int) || sizeof(left + right) != sizeof(int)) {
		return 7;
	}
	return narrow == 7 ? 0 : 8;
}
