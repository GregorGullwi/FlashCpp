// Boundary 4: binary operand conversion facts drive compound assignment and
// mixed-type arithmetic lowering. C++20 [expr.ass]/7: E1 op= E2 computes in the
// usual arithmetic common type and converts the result back to E1's type.
// C++20 [expr.shift]: shift operands are promoted independently.

double g_double = 1.5;
int g_int = 3;
unsigned short g_shift = 3;

int main() {
	int i = 10;
	i += 2.75; // int += double: operation in double, back-converted to int
	if (i != 12)
		return 1;

	unsigned char uc = 250;
	uc += 10; // unsigned char += int: operation in int, back-converted modulo 256
	if (uc != 4)
		return 2;

	short s = 3;
	s <<= 4; // shift compound: promoted LHS operation, back-converted to short
	if (s != 48)
		return 3;

	unsigned char bits = 0xF0;
	bits >>= 3; // unsigned shift compound: logical shift of the promoted value
	if (bits != 0x1E)
		return 4;

	g_int += g_double; // global compound: int += double
	if (g_int != 4)
		return 5;

	g_double *= 2; // global compound: double *= int
	if (g_double != 3.0)
		return 6;

	g_shift <<= 2; // global shift compound: unsigned short <<= int
	if (g_shift != 12)
		return 7;

	static unsigned char static_uc = 250;
	static_uc += 10; // static-local compound with a narrowing back-conversion
	if (static_uc != 4)
		return 8;

	int mixed = 7;
	double d = mixed + 0.5; // diagnostics-free mixed binary arithmetic
	if (d < 7.4 || d > 7.6)
		return 9;

	unsigned int u = 1u;
	int negative = -2;
	unsigned int common = u + negative; // unsigned wins the usual arithmetic conversions
	if (common != 0xFFFFFFFFu)
		return 10;

	long lhs = 5;
	unsigned int rhs = 3;
	if (lhs * rhs != 15) // mixed signed/unsigned binary arithmetic
		return 11;

	return 0;
}
