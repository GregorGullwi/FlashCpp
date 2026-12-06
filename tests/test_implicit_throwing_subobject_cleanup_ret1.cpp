// If a later subobject constructor throws, already-constructed subobjects of
// the containing automatic object must be destroyed. Tracked writes digit 1.
int trace = 0;

struct Tracked {
	long long value;
	~Tracked() { trace = trace * 4 + 1; }
};

struct Boom {
	Boom() { throw 7; }
};

struct Holder {
	Tracked first;
	Boom second;
};

int main() {
	try {
		Holder object;
	} catch (int) {
	}
	return trace;
}
