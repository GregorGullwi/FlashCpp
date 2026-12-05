#include "types.h"

extern template struct coff_constructor::Value<short>;

int main() {
	coff_constructor::Value<short> first;
	coff_constructor::Value<short> second(3, 14LL);
	coff_constructor::Value<short> copy(second);
	coff_constructor::Value<short> moved(static_cast<coff_constructor::Value<short>&&>(copy));
	return static_cast<int>(first.number + second.number + moved.number);
}
