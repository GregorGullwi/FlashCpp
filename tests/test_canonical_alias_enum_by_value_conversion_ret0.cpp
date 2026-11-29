// A typedef/using alias to an enum must follow the same canonical by-value
// promotion path as a directly spelled enum lvalue.

enum FixedByte : unsigned char { fixed_byte_value = 1 };
using FixedByteAlias = FixedByte;

struct UnderlyingChoice { char bytes[1]; };
struct IntChoice { char bytes[2]; };

UnderlyingChoice choose(const unsigned char&);
IntChoice choose(int);

static_assert(sizeof(decltype(choose(static_cast<FixedByteAlias>(fixed_byte_value)))) ==
	sizeof(UnderlyingChoice));

int main() {
	return 0;
}
