#include "types.h"

namespace deferred_alias_multi {
int from_alias(Alias<short> value) {
	return value.value;
}
}
