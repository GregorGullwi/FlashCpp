namespace abi_vdtor {
struct Root {
	int value;
	~Root() { value = 1; }
};

struct Left : virtual Root {
	int left;
	~Left() { left = 2; }
};

struct Right : virtual Root {
	int right;
	~Right() { right = 3; }
};

struct Diamond : Left, Right {
	int bottom;
	~Diamond() { bottom = 4; }
};

struct Implicit : virtual Root {
	int value;
};

void release_implicit(Implicit* object) {
	delete object;
}

int use_virtual_base_destructors() {
	Diamond complete;
	Left base;
	Right other;
	return complete.bottom + base.left + other.right;
}
}
