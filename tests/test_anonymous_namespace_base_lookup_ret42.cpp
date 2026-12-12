namespace east {
namespace {
struct Right { int value; };
struct EastWidget : Right {};
}

int eastValue() {
	return sizeof(EastWidget) == sizeof(int) ? 20 : 0;
}
}

namespace west {
namespace {
struct Right { long long values[3]; };
struct WestWidget : Right {};
}

int westValue() {
	return sizeof(WestWidget) == 3 * sizeof(long long) ? 22 : 0;
}
}

int main() {
	return east::eastValue() + west::westValue();
}
