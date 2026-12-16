// A user-provided constructor in a typedef inline aggregate must get its
// delayed body parsed and emitted. No class template is present: a template
// elsewhere in a translation unit can flush the delayed body queue and mask
// a missing drain on this path.
typedef struct PlainCtor {
	unsigned int x;
	PlainCtor() : x(7) {}
} PlainCtor;

int main() {
	PlainCtor value;
	return value.x == 7 ? 0 : 1;
}
