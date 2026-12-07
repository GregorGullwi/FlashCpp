#include "types.h"

namespace deferred_alias_multi {
int from_direct(typename Owner<int>::template Inner<short> value) {
	return value.value;
}
}

int main() {
	deferred_alias_multi::Alias<short> aliased{23};
	deferred_alias_multi::Owner<int>::Inner<short> direct{19};
	return deferred_alias_multi::from_alias(aliased) + deferred_alias_multi::from_direct(direct) == 42 ? 42 : 0;
}
