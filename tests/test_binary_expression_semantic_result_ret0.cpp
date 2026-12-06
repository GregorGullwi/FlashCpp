// Boundary 4: lowering must use the binary operator result type published by
// semantic analysis, including integral promotion, usual arithmetic
// conversions, shift promotion, and comparison results.
int main() {
	unsigned char small = 200;
	short narrower = 100;
	int promoted_sum = small + narrower;
	if (promoted_sum != 300) {
		return 1;
	}

	short shifted_operand = 1;
	int shifted = shifted_operand << 12;
	if (shifted != 4096) {
		return 2;
	}

	float fractional = 1.5f;
	double widened = fractional + 2;
	if (widened != 3.5) {
		return 3;
	}

	if (!(small > narrower)) {
		return 4;
	}

	long long wide = 1LL + 2;
	if (wide != 3LL) {
		return 5;
	}
	return 0;
}
