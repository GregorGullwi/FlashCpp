// Deleting a Derived through a pointer to an indirect secondary base must reach
// Derived's implicit destructor, adjust back to the complete object pointer,
// and pass sizeof(Derived) to operator delete. Each destructor appends a base-4
// digit to trace: Second=1, First=2, member=3. The implicit Derived destructor
// runs the member first, then bases in reverse order: 3,1,2 = 54.
int trace = 0;
void* last_deleted = nullptr;
unsigned long long last_size = 0;

extern "C" void free(void*);

void operator delete(void* pointer, unsigned long long size) noexcept {
	last_deleted = pointer;
	last_size = size;
	free(pointer);
}

void operator delete(void* pointer) noexcept {
	last_deleted = pointer;
	last_size = 0;
	free(pointer);
}

struct First {
	long long first;
	virtual ~First() { trace = trace * 4 + 2; }
};

struct Second {
	int second;
	virtual ~Second() { trace = trace * 4 + 1; }
};

struct Middle : First, Second {
	char middle;
};

struct Tracked {
	short value;
	~Tracked() { trace = trace * 4 + 3; }
};

struct Derived : Middle {
	Tracked member;
	int derived;
};

int main() {
	Derived* object = new Derived;
	Second* base = object;
	delete base;
	if (last_deleted != object) {
		return 1;
	}
	if (last_size != sizeof(Derived)) {
		return 2;
	}
	return trace;
}
