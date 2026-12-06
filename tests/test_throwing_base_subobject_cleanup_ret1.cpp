// If a later base constructor throws, bases constructed before it must be
// destroyed. TrackedBase's destructor writes digit 1; without per-base cleanup
// the earlier base is skipped and the return value is 0.
int trace = 0;

struct TrackedBase {
	long long value;
	~TrackedBase() { trace = trace * 4 + 1; }
};

struct BoomBase {
	BoomBase() { throw 7; }
};

struct Holder : TrackedBase, BoomBase {
	int value;
};

int main() {
	try {
		Holder object;
	} catch (int) {
	}
	return trace;
}
