// Anonymous-namespace members are visible in their enclosing namespace through
// the implicit using-directive of [namespace.udir]/2, and using-directives that
// name the enclosing namespace reach them transitively. The anonymous namespace
// keeps its own identity for mangling, so this regression guards the lookup side
// of that representation.
namespace A {
namespace {
int anonymous_value = 1;
struct Hidden {
	int value;
};
int anonymous_function() {
	return 2;
}
}
}

using namespace A;

A::Hidden* hidden_pointer = nullptr;
using HiddenAlias = A::Hidden;

namespace B {
using namespace A;
Hidden nested_hidden;
int read_nested() {
	return anonymous_value + anonymous_function();
}
}

int main() {
	Hidden local{4};
	HiddenAlias alias{5};
	if (local.value != 4 || alias.value != 5) {
		return 1;
	}
	if (hidden_pointer != nullptr) {
		return 2;
	}
	if (sizeof(A::Hidden) != sizeof(Hidden)) {
		return 3;
	}
	if (B::nested_hidden.value != 0) {
		return 4;
	}
	return B::read_nested() == 3 ? 0 : 5;
}
