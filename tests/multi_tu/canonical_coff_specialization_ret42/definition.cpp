#include "types.h"

namespace coff_identity {
Box<long long> wide_first{4LL};
Box<short> narrow_second{2};

int combine(Box<short> narrow, Box<long long> wide, Box<short> repeated) {
	return narrow.value + static_cast<int>(wide.value) + repeated.value;
}
}
