// Control for the deleted same-type constructor diagnostics on the exception
// paths: a copyable class is still thrown and caught by value, and a class with
// a deleted copy constructor is still usable when the throw operand is a
// prvalue (the exception object is initialized directly) and the handler binds
// by reference.
struct Copyable {
	int first;
	int second;
};

struct NoCopy {
	NoCopy() = default;
	NoCopy(const NoCopy&) = delete;
	int value = 1;
};

int main() {
	int result = 0;
	try {
		Copyable copyable{21, 24};
		throw copyable;
	} catch (Copyable caught) {
		result += caught.first + caught.second - 45;
	}
	try {
		throw NoCopy();
	} catch (NoCopy& caught) {
		result += caught.value - 1;
	}
	return result;
}
