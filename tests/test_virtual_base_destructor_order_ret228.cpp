// Diamond inheritance with one shared virtual base. Each destructor appends a
// base-4 digit to `trace`: V=0, A=1, B=2, D=3. Correct complete-object
// destruction of D records 3,2,1,0 (base dtor first, shared virtual base last)
// which is 228. A skipped virtual base yields 57, and a virtual base destroyed
// by a base subobject as well as the complete object yields 912 (144 mod 256).
int trace = 0;

struct V {
	int pad;
	~V() { trace = trace * 4 + 0; }
};

struct A : virtual V {
	int left;
	~A() { trace = trace * 4 + 1; }
};

struct B : virtual V {
	int right;
	~B() { trace = trace * 4 + 2; }
};

struct D : A, B {
	int bottom;
	~D() { trace = trace * 4 + 3; }
};

void cleanup_case() {
	D object;
	throw 7;
}

int main() {
	{
		D object;
	}
	if (trace != 228) {
		return 1;
	}

	trace = 0;
	{
		A object;
	}
	if (trace != 4) {
		return 2;
	}

	trace = 0;
	try {
		cleanup_case();
	} catch (int) {
	}
	if (trace != 228) {
		return 3;
	}

	return trace;
}
