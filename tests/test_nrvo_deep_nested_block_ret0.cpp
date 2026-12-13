// Deep logical block nesting must not grow the compiler's native return-scan stack.
// Each level is an ordinary compound statement; the named local at the bottom
// still uses the hidden return slot without any copy.

static int copy_count = 0;

struct Wide {
	long long value;
	unsigned int tag;

	Wide(long long initial, unsigned int marker) : value(initial), tag(marker) {}
	Wide(const Wide& other) : value(other.value), tag(other.tag) { ++copy_count; }
};

static Wide deeplyNested() {
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
{
Wide local(60LL, 4u);
return local;
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}
}

int main() {
	Wide result = deeplyNested();
	return result.value == 60LL && result.tag == 4u && copy_count == 0 ? 0 : 1;
}
