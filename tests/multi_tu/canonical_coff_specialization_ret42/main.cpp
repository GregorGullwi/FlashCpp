#include "types.h"

namespace coff_identity {
Box<short> narrow_first{2};
Box<long long> wide_second{4LL};

int combine(Box<short>, Box<long long>, Box<short>);
}

int main() {
	return coff_identity::combine(coff_identity::Box<short>{13}, coff_identity::Box<long long>{19LL}, coff_identity::Box<short>{10});
}
