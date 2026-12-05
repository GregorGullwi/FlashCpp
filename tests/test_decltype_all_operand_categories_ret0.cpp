// Boundary 4: decltype takes the value category of every expression operand
// from semantic analysis, not from a TypeSpecifierNode marker.
struct Box {
	int value;
};

Box global_box{5};

int& getLvalueRef() {
	return global_box.value;
}

int getValue() {
	return 1;
}

int main() {
	static_assert(__is_same(decltype((getLvalueRef())), int&));
	static_assert(__is_same(decltype((getValue())), int));
	static_assert(__is_same(decltype((global_box.value)), int&));
	static_assert(__is_same(decltype((static_cast<int&>(global_box.value))), int&));
	static_assert(__is_same(decltype((global_box.value, getLvalueRef())), int&));
	static_assert(__is_same(decltype((global_box.value = 7)), int&));
	return 0;
}
