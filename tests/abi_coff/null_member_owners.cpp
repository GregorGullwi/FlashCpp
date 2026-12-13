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
template<int N, const int* P, long long (*F)(short)> struct NullPair {
	NullPair() {}
};

void readPair(const NullPair<0, nullptr, nullptr>&) {}
void consume(const DataTag<nullptr>&, const PolyTag<nullptr>&, const CallTag<nullptr>&) {}
void construct() {
	NullPair<0, nullptr, nullptr> pair;
	readPair(pair);
	DataTag<nullptr> data;
	PolyTag<nullptr> poly;
	CallTag<nullptr> method;
	consume(data, poly, method);
}
