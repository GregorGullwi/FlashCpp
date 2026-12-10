// Control only: this checks that inherited constructors do not disturb the
// derived class's own copy/move selection. It does not rank an inherited or
// base constructor against them: [class.inhctor]/1 excludes inherited copy and
// move constructors, so there is no same-type base candidate to compare here.
struct BasePart {
	short tag;
	long long weight;
	BasePart(short t, long long w) : tag(t), weight(w) {}
	BasePart(const BasePart& other) : tag(static_cast<short>(other.tag + 1)), weight(other.weight + 2) {}
	BasePart(BasePart&& other) : tag(static_cast<short>(other.tag + 3)), weight(other.weight + 4) {}
};

struct DerivedPart : BasePart {
	char marker;
	using BasePart::BasePart;
	DerivedPart(const DerivedPart& other) : BasePart(other), marker(1) {}
	DerivedPart(DerivedPart&& other) : BasePart(static_cast<BasePart&&>(other)), marker(2) {}
};

int main() {
	DerivedPart source(static_cast<short>(5), 11LL);
	DerivedPart copied = source;
	if (copied.tag != 6 || copied.weight != 13 || copied.marker != 1) {
		return 1;
	}
	DerivedPart moved = static_cast<DerivedPart&&>(source);
	if (moved.tag != 8 || moved.weight != 15 || moved.marker != 2) {
		return 2;
	}
	return 0;
}
