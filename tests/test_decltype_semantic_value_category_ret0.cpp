// Boundary 4: decltype must read the semantic expression result's value
// category for identifiers and literals. The shadow check also keeps the
// parser's marker in agreement for every named storage form.
enum OldEnum { OldValue };

static_assert(__is_same(decltype((OldValue)), OldEnum));

struct Holder {
	static int shared;
	int member;

	void checkThis() {
		static_assert(__is_same(decltype((this)), Holder*));
	}
};

int Holder::shared = 3;
int global_value = 5;

int main() {
	static int local_static = 7;
	int local = 9;
	Holder holder;
	holder.member = 11;

	static_assert(__is_same(decltype((global_value)), int&));
	static_assert(__is_same(decltype((Holder::shared)), int&));
	static_assert(__is_same(decltype((local_static)), int&));
	static_assert(__is_same(decltype((local)), int&));
	static_assert(__is_same(decltype((holder.member)), int&));
	static_assert(__is_same(decltype((23)), int));
	static_assert(__is_same(decltype((local + 1)), int));

	holder.checkThis();
	if (global_value != 5 || Holder::shared != 3 || local_static != 7 || local != 9 || holder.member != 11) {
		return 1;
	}
	return 0;
}
