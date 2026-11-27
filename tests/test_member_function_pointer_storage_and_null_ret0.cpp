// Control cases for the runtime member-function-pointer representation: a
// single-inheritance member needs no `this` adjustment, a pointer survives
// copies through a local and a struct member, and null stays distinct from
// every materialized address.

struct Counter {
	int value;
	int add(int amount) {
		return value + amount;
	}
};

struct Box {
	int (Counter::*pointer)(int);
	long long tag;
};

int main() {
	Counter counter{40};
	int (Counter::*add)(int) = &Counter::add;
	if ((counter.*add)(2) != 42) {
		return 1;
	}
	Counter* counter_pointer = &counter;
	if ((counter_pointer->*add)(1) != 41) {
		return 2;
	}
	Box box{add, 3};
	int (Counter::*local)(int) = box.pointer;
	if ((counter.*local)(2) != 42) {
		return 3;
	}
	if (box.tag != 3) {
		return 4;
	}
	int (Counter::*empty)(int) = nullptr;
	if (empty != nullptr) {
		return 5;
	}
	if (add == empty || box.pointer == empty) {
		return 6;
	}
	box.pointer = empty;
	if (box.pointer != nullptr) {
		return 7;
	}
	if (box.pointer == add || box.pointer == local) {
		return 8;
	}
	return 0;
}
