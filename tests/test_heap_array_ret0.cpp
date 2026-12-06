static int g = 0;
static int order = 0;

struct Point {
	int x;
	int y;
	Point() : x(10), y(20) {}
	~Point() {
		g += x + y;
		order = order * 100 + x;
	}
};

#if defined(_WIN32)
static int implicit_order = 0;

struct Part {
	int value;
	~Part() { implicit_order = implicit_order * 10 + value; }
};

struct PartBase {
	~PartBase() { implicit_order = implicit_order * 10 + 1; }
};

struct PartGroup : PartBase {
	Part members[2];
};

struct PartWrapper {
	PartGroup group;
};

int check_implicit_destruction() {
	PartWrapper* scalar = new PartWrapper;
	scalar->group.members[0].value = 2;
	scalar->group.members[1].value = 3;
	delete scalar;
	if (implicit_order != 321) {
		return 4;
	}
	implicit_order = 0;
	PartWrapper* array = new PartWrapper[2];
	array[0].group.members[0].value = 2;
	array[0].group.members[1].value = 3;
	array[1].group.members[0].value = 4;
	array[1].group.members[1].value = 5;
	delete[] array;
	return implicit_order == 541321 ? 0 : 5;
}
#endif

int main() {
	Point* empty = nullptr;
	delete empty;
	delete[] empty;
	delete static_cast<Point*>(nullptr);
	if (g != 0 || order != 0) {
		return 1;
	}

	Point* arr = new Point[2];
	if (arr[0].x != 10 || arr[0].y != 20 || arr[1].x != 10 || arr[1].y != 20) {
		return 2;
	}
	arr[0].x = 11;
	delete[] arr;
	if (g != 61 || order != 1011) {
		return 3;
	}
#if defined(_WIN32)
	return check_implicit_destruction();
#else
	return 0;
#endif
}
