// An automatic object with no user-declared destructor still needs a cleanup
// call for its non-trivial member. The implicit destructor writes digit 1.
int trace = 0;

struct Tracked {
	long long value;
	~Tracked() { trace = trace * 4 + 1; }
};

struct Holder {
	Tracked member;
	int value;
};

int main() {
	{
		Holder object;
	}
	return trace;
}
