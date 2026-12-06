// Boundary 4: lowering must use the binary operator result type published by
// semantic analysis, including integral promotion, usual arithmetic
// conversions, shift promotion, and comparison results.
template <class T>
T addValues(T lhs, T rhs) {
	return lhs + rhs;
}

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

	char8_t narrow_a = static_cast<char8_t>(65);
	char8_t narrow_b = static_cast<char8_t>(67);
	int narrow_sum = narrow_a + narrow_b;
	if (narrow_sum != 132) {
		return 9;
	}

	double nested = (small + narrower) + 0.5;
	if (nested != 300.5) {
		return 6;
	}

	int instantiated = addValues<short>(1, 2);
	if (instantiated != 3) {
		return 7;
	}

	int compound = 1;
	compound += 1.5;
	if (compound != 2) {
		return 8;
	}
	return 0;
}
