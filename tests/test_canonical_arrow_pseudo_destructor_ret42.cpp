// An arrow pseudo-destructor call needs the class pointee of the object
// pointer: only then does codegen emit the destructor call. The test mixes a
// heap and an automatic object so a canonical pointee that loses the struct
// identity cannot pass by leaving the destructor uncalled.
struct Tracked {
	static int destroyed;
	long long tag;
	~Tracked() { ++destroyed; }
};

int Tracked::destroyed = 0;

int main() {
	Tracked* pointer = new Tracked;
	pointer->tag = 17LL;
	pointer->~Tracked();
	if (Tracked::destroyed != 1) {
		return 1;
	}
	Tracked second;
	Tracked* other = &second;
	other->~Tracked();
	if (Tracked::destroyed != 2) {
		return 2;
	}
	return 42;
}
