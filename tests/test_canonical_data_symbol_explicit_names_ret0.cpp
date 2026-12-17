// Explicit asm labels and C language linkage name data objects directly, not
// through C++ data mangling. The asm namespace variable is also referenced
// through a separate C-linkage declaration of the explicit link name, so both
// the definition and qualified/unqualified uses must agree on that symbol.

extern "C" int explicit_c_object = 7;
int add_one(int value) { return value + 1; }
extern "C" int (*explicit_c_function_pointer)(int) = add_one;
namespace asm_data {
int aliased_variable __asm__("explicit_asm_data_symbol") = 42;

int read_aliased() {
	return aliased_variable;
}
}

extern "C" int explicit_asm_data_symbol;

int main() {
	if (explicit_c_object != 7) {
		return 1;
	}
	if (explicit_c_function_pointer(4) != 5) {
		return 2;
	}
	if (asm_data::read_aliased() != 42 || asm_data::aliased_variable != 42) {
		return 3;
	}
	if (explicit_asm_data_symbol != 42) {
		return 4;
	}
	return 0;
}
