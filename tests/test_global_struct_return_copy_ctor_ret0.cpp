// Returning a namespace-scope class object by name must call its copy
// constructor, just like returning a local object.
struct Box {
	int value;

	Box(int initial) : value(initial) {}

	Box(const Box& other) : value(other.value + 1) {}
};

Box global_box(5);

Box makeBox() {
	return global_box;
}

int main() {
	Box result = makeBox();
	return result.value == 6 ? 0 : 1;
}
