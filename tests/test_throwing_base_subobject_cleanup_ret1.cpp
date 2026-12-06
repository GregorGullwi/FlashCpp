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

struct VirtualBase {
	long long value;
	VirtualBase() : value(2) {}
	~VirtualBase() { trace = trace * 10 + static_cast<int>(value); }
};

struct DirectBase {
	int value;
	DirectBase() : value(3) {}
	~DirectBase() { trace = trace * 10 + value; }
};

struct Member {
	short value;
	Member() : value(4) {}
	~Member() { trace = trace * 10 + value; }
};

struct ThrowsInVirtualBase : virtual VirtualBase, virtual BoomBase {
	ThrowsInVirtualBase() : VirtualBase(), BoomBase() {}
};

struct ImplicitFailure : virtual VirtualBase, DirectBase, BoomBase {};

struct ImplicitMemberFailure : virtual VirtualBase, DirectBase {
	Member member;
	BoomBase failing_member;
};

struct CompletedBase : virtual VirtualBase {
	~CompletedBase() { trace = trace * 10 + 5; }
};

struct LaterBaseFailure : CompletedBase, BoomBase {
	LaterBaseFailure() {}
};

struct ThrowsInBody : virtual VirtualBase, DirectBase {
	Member member;
	ThrowsInBody() { throw 7; }
	~ThrowsInBody() { trace = trace * 10 + 9; }
};

struct DerivedFailure : ThrowsInBody {
	DerivedFailure() : VirtualBase(), ThrowsInBody() {}
};

int main() {
	try {
		Holder object;
	} catch (int) {
	}
	if (trace != 1) {
		return 2;
	}
	trace = 0;
	try {
		ThrowsInVirtualBase object;
	} catch (int) {
	}
	if (trace != 2) {
		return 3;
	}
	trace = 0;
	try {
		ImplicitFailure object;
	} catch (int) {
	}
	if (trace != 32) {
		return 4;
	}
	trace = 0;
	try {
		ImplicitMemberFailure object;
	} catch (int) {
	}
	if (trace != 432) {
		return 7;
	}
	trace = 0;
	try {
		LaterBaseFailure object;
	} catch (int) {
	}
	if (trace != 52) {
		return 8;
	}
	trace = 0;
	try {
		ThrowsInBody object;
	} catch (int) {
	}
	if (trace != 432) {
		return 5;
	}
	trace = 0;
	try {
		DerivedFailure object;
	} catch (int) {
	}
	return trace == 432 ? 1 : 6;
}
