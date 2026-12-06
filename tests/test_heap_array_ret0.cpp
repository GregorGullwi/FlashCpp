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
	return g == 61 && order == 1011 ? 0 : 3;
}
