// [class.copy.ctor]/6: a direct base whose copy constructor is deleted makes
// the derived class's implicit copy constructor deleted too.
struct NoCopyBase {
	unsigned long long wide;
	NoCopyBase() : wide(0) {}
	NoCopyBase(const NoCopyBase&) = delete;
};

struct Derived : NoCopyBase {
	unsigned short tail;
};

int main() {
	return __is_constructible(Derived, const Derived&) ? 0 : 42;
}
