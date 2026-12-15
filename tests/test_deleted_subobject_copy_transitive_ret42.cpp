// The deleted state propagates through any number of intermediate subobjects.
// A deep chain keeps the recursive subobject walk on its explicit worklist.
struct Root {
	unsigned long long wide;
	unsigned short narrow;
	Root() : wide(0), narrow(0) {}
	Root(const Root&) = delete;
};

struct Level1 { unsigned int tag; Root next; };
struct Level2 { unsigned long long tag; Level1 next; };
struct Level3 { unsigned short tag; Level2 next; };
struct Level4 { unsigned int tag; Level3 next; };
struct Level5 { unsigned long long tag; Level4 next; };
struct Level6 { unsigned short tag; Level5 next; };
struct Level7 { unsigned int tag; Level6 next; };
struct Level8 { unsigned long long tag; Level7 next; };
struct Level9 { unsigned short tag; Level8 next; };
struct Level10 { unsigned int tag; Level9 next; };

int main() {
	return __is_constructible(Level10, const Level10&) ? 0 : 42;
}
