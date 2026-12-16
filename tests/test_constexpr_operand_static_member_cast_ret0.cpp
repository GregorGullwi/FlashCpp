// Qualified static data members used as constexpr cast operands carry a
// published semantic type. The cast operand query reads that result for both
// narrow and wide native widths.
template <class T>
struct ConstexprStaticOperand {
	static constexpr T value = static_cast<T>(9);
};

static_assert(static_cast<int>(ConstexprStaticOperand<int>::value) == 9);
static_assert(static_cast<long>(ConstexprStaticOperand<long>::value) == 9L);

template <class T>
struct ConstexprStaticReader {
	int read() const {
		return static_cast<int>(ConstexprStaticOperand<T>::value);
	}
};

int main() {
	const int narrow = ConstexprStaticReader<int>{}.read();
	const int wide = ConstexprStaticReader<long>{}.read();

	return narrow == 9 && wide == 9 ? 0 : 1;
}
