// A qualified non-static data member inside sizeof is an unevaluated operand.
// Its type must come from sema's qualified-name resolution published in the
// expression-result arena, including for class-template partial specializations
// and mixed native widths.
template <class T>
struct QualifiedSizeBox {
	int member = 0;
};

template <class R>
struct QualifiedSizeBox<R(int)> {
	short member = 0;
};

template <class R>
struct QualifiedSizeBox<R(long)> {
	long member = 0;
};

using NarrowBox = QualifiedSizeBox<int(int)>;
using WideBox = QualifiedSizeBox<char(long)>;

constexpr int narrowMemberSize() {
	return static_cast<int>(sizeof(NarrowBox::member));
}

static_assert(narrowMemberSize() == sizeof(short));
static_assert(sizeof(WideBox::member) == sizeof(long));

int main() {
	return narrowMemberSize() == sizeof(short) && sizeof(WideBox::member) == sizeof(long) ? 0 : 1;
}
