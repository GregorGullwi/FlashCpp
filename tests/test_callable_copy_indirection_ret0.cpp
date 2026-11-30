int add_values(int left, int right) { return left + right; }
int sub_values(int left, int right) { return left - right; }

int main() {
	int (*function_pointer)(int, int) = add_values;
	auto copy = *function_pointer;
	if (copy(2, 3) != 5) {
		return 1;
	}
	auto& reference = *function_pointer;
	if (reference(4, 5) != 9) {
		return 2;
	}
	int (*table[2])(int, int) = {add_values, sub_values};
	auto& first = *table;
	if (first(6, 7) != 13) {
		return 3;
	}
	auto second = *(table + 1);
	if (second(9, 4) != 5) {
		return 4;
	}
	auto bare_copy = *table;
	return bare_copy(10, 2) == 12 ? 0 : 5;
}
