struct Plain {
	int value;
};
struct Poly {
	virtual int get();
	int value;
};
template<int Plain::*P> struct DataTag {
	DataTag() {}
};
template<int Poly::*P> struct PolyTag {
	PolyTag() {}
};
template<int (Plain::*P)(short)> struct CallTag {
	CallTag() {}
};

void consume(const DataTag<nullptr>&, const PolyTag<nullptr>&, const CallTag<nullptr>&) {}
void construct() {
	DataTag<nullptr> data;
	PolyTag<nullptr> poly;
	CallTag<nullptr> method;
	consume(data, poly, method);
}
