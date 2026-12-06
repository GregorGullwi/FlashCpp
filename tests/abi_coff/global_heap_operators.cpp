namespace abi_global_heap_operators {
struct Item {
	long long value;
	~Item() {}
};

int* allocate_scalar() {
	return new int(8);
}

int* allocate_array(unsigned count) {
	return new int[count];
}

void release_scalar(int* pointer) {
	delete pointer;
}

void release_array(int* pointer) {
	delete[] pointer;
}

void release_items(Item* pointer) {
	delete[] pointer;
}
}
