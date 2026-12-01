struct C {
	int first;
	int second;
};

struct Holder {
	int C::* pointer;
};

struct Nested {
	Holder inner;
	int tag;
};

struct WithArray {
	int C::* pointers[3];
};

struct StaticHolder {
	inline static Holder value{};
};

union HolderUnion {
	int C::* pointer;
	long long bits;
};

union IntegerUnion {
	long long bits;
	int C::* pointer;
};

struct UnionHolder {
	HolderUnion value;
};

struct IntegerUnionHolder {
	IntegerUnion value;
};

struct OutOfLineStatic {
	static Holder value;
};

Holder OutOfLineStatic::value;

Holder uninitialized_global;
Holder zero_initialized_global{};
constexpr Holder constexpr_global{};
int C::* uninitialized_array[3];
int C::* zero_initialized_array[3]{};
Nested uninitialized_nested;
Nested zero_initialized_nested{};
Nested zero_initialized_nested_array[2]{};
WithArray zero_initialized_member_array{};
HolderUnion zero_initialized_union{};
UnionHolder zero_initialized_union_holder{};
IntegerUnionHolder zero_initialized_integer_union{};
constexpr int C::* constexpr_pointer_array[2]{};
Holder first_member{&C::first};
Holder second_member{&C::second};

static int checkNamespaceScope() {
	if (uninitialized_global.pointer != nullptr) {
		return 1;
	}
	if (zero_initialized_global.pointer != nullptr) {
		return 2;
	}
	if (constexpr_global.pointer != nullptr) {
		return 3;
	}
	for (int index = 0; index < 3; ++index) {
		if (uninitialized_array[index] != nullptr) {
			return 4;
		}
		if (zero_initialized_array[index] != nullptr) {
			return 5;
		}
		if (zero_initialized_member_array.pointers[index] != nullptr) {
			return 6;
		}
	}
	if (uninitialized_nested.inner.pointer != nullptr || uninitialized_nested.tag != 0) {
		return 7;
	}
	if (zero_initialized_nested.inner.pointer != nullptr || zero_initialized_nested.tag != 0) {
		return 8;
	}
	for (int index = 0; index < 2; ++index) {
		if (zero_initialized_nested_array[index].inner.pointer != nullptr) {
			return 9;
		}
	}
	if (StaticHolder::value.pointer != nullptr) {
		return 10;
	}
	if (zero_initialized_union.pointer != nullptr || zero_initialized_union_holder.value.pointer != nullptr) {
		return 11;
	}
	if (zero_initialized_integer_union.value.bits != 0) {
		return 12;
	}
	if (OutOfLineStatic::value.pointer != nullptr) {
		return 13;
	}
	if (constexpr_pointer_array[0] != nullptr || constexpr_pointer_array[1] != nullptr) {
		return 14;
	}
	return 0;
}

static int checkAutomaticStorage() {
	Holder zero_initialized{};
	if (zero_initialized.pointer != nullptr) {
		return 15;
	}
	int C::* direct_null = nullptr;
	if (direct_null != nullptr) {
		return 16;
	}
	static Holder static_local{};
	if (static_local.pointer != nullptr) {
		return 17;
	}
	static Holder static_local_uninitialized;
	if (static_local_uninitialized.pointer != nullptr) {
		return 18;
	}
	return 0;
}

static int checkStoredPointers() {
	if (first_member.pointer == nullptr || second_member.pointer == nullptr) {
		return 19;
	}
	C object{11, 22};
	if (object.*first_member.pointer != 11) {
		return 20;
	}
	if (object.*second_member.pointer != 22) {
		return 21;
	}
	object.*first_member.pointer = 33;
	if (object.first != 33) {
		return 22;
	}
	object.*second_member.pointer = 77;
	if (object.second != 77) {
		return 23;
	}
	return 0;
}

int main() {
	if (const int namespace_result = checkNamespaceScope(); namespace_result != 0) {
		return namespace_result;
	}
	if (const int automatic_result = checkAutomaticStorage(); automatic_result != 0) {
		return automatic_result;
	}
	return checkStoredPointers();
}
