// Deleting a polymorphic object through a base pointer must dispatch to the
// most-derived deletion path: D (2), A (1), shared virtual base V (0), then
// release the storage. Each destructor appends a base-4 digit to trace, so the
// correct order is 36. A static base-destructor call records only 0.
int trace = 0;

struct V {
	int v;
	virtual ~V() { trace = trace * 4 + 0; }
};

struct A : virtual V {
	int a;
	~A() override { trace = trace * 4 + 1; }
};

struct D : A {
	int d;
	~D() override { trace = trace * 4 + 2; }
};

struct Member {
	~Member() { trace = trace * 4 + 2; }
};

struct Implicit : A {
	Member member;
};

int main() {
	V* object = new D;
	delete object;
	if (trace != 36) {
		return trace;
	}
	trace = 0;
	A* implicit = new Implicit;
	delete implicit;
	return trace;
}
