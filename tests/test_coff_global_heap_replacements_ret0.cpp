#if defined(_WIN32)
using Size = decltype(sizeof(0));
extern "C" void* malloc(Size);
extern "C" void free(void*);
extern "C" void abort();

enum HeapCall { Scalar = 1, Array, SizedScalar, SizedArray };

bool tracking;
void* allocated;
Size allocated_size;
Size deallocated_size;
HeapCall allocation_call;
HeapCall deallocation_call;

void* allocate(Size size, HeapCall call) {
	void* pointer = malloc(size == 0 ? 1 : size);
	if (pointer == nullptr) {
		abort();
	}
	if (tracking) {
		allocated = pointer;
		allocated_size = size;
		allocation_call = call;
	}
	return pointer;
}

void release(void* pointer, Size size, HeapCall call) {
	if (tracking) {
		if (pointer != allocated) {
			abort();
		}
		deallocated_size = size;
		deallocation_call = call;
	}
	free(pointer);
}

void* operator new(Size size) {
	return allocate(size, Scalar);
}

void* operator new[](Size size) {
	return allocate(size, Array);
}

void operator delete(void* pointer) noexcept {
	release(pointer, 0, Scalar);
}

void operator delete[](void* pointer) noexcept {
	release(pointer, 0, Array);
}

void operator delete(void* pointer, Size size) noexcept {
	release(pointer, size, SizedScalar);
}

void operator delete[](void* pointer, Size size) noexcept {
	release(pointer, size, SizedArray);
}

int destroyed;
struct Item {
	long long value;
	Item() : value(5) {}
	~Item() { destroyed += static_cast<int>(value); }
};

struct Trivial {
	long long value;
	~Trivial() = default;
};

int main() {
	tracking = true;
	delete new long long(8);
	if (allocation_call != Scalar || deallocation_call != SizedScalar || allocated_size != sizeof(long long) || deallocated_size != allocated_size) {
		return 1;
	}
	allocated_size = 0;
	deallocated_size = 0;
	delete new int*;
	if (allocation_call != Scalar || deallocation_call != SizedScalar || allocated_size != sizeof(int*) || deallocated_size != allocated_size) {
		return 4;
	}
	unsigned count = 3;
	delete[] new Trivial[count];
	if (allocation_call != Array || deallocation_call != Array || allocated_size != count * sizeof(Trivial) || deallocated_size != 0) {
		return 2;
	}
	delete[] new Item[count];
	if (allocation_call != Array || deallocation_call != SizedArray || allocated_size != count * sizeof(Item) + sizeof(Size)
		|| deallocated_size != allocated_size || destroyed != 15) {
		return 3;
	}
	tracking = false;
	return 0;
}
#else
int main() {
	return 0;
}
#endif
