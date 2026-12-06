// A polymorphic array delete through a base pointer must dispatch to the
// vector deleting destructor: both elements are destroyed in reverse order and
// the whole allocation (including its cookie) is released. Each destructor
// appends a base-4 digit to trace: D=1, V=2. Two elements record 1,2,1,2 = 102.
// A scalar-only body or a free of the base-subobject address crashes or returns
// a different trace.
int trace = 0;

struct V {
	int v;
	virtual ~V() { trace = trace * 4 + 2; }
};

struct D : V {
	int d;
	~D() override { trace = trace * 4 + 1; }
};

struct Member {
	~Member() { trace = trace * 4 + 1; }
};

struct Implicit : V {
	Member member;
};

int main() {
	V* objects = new D[2];
	delete[] objects;
	if (trace != 102) {
		return trace;
	}
	trace = 0;
	V* implicit = new Implicit[2];
	delete[] implicit;
	return trace;
}
