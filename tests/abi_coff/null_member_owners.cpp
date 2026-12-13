namespace east { struct Entry { int value; }; }
namespace west { struct Entry { short value; }; }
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
template<int N, int Plain::*A, int Plain::*B, const int* C> struct Mixed {
	Mixed() {}
};
template<const east::Entry* A, west::Entry* const* B, unsigned short** C> struct Links {
	Links() {}
};

void readLinks(const Links<nullptr, nullptr, nullptr>&) {}
void readPair(const NullPair<0, nullptr, nullptr>&) {}
void consume(const DataTag<nullptr>&, const PolyTag<nullptr>&, const CallTag<nullptr>&) {}
template<class T, T* P> struct Typed {
	Typed() {}
};
void construct() {
	Typed<int, nullptr> typed;
	Mixed<0, &Plain::value, nullptr, nullptr> mixed;
	Links<nullptr, nullptr, nullptr> links;
	readLinks(links);
	NullPair<0, nullptr, nullptr> pair;
	readPair(pair);
	DataTag<nullptr> data;
	PolyTag<nullptr> poly;
	CallTag<nullptr> method;
	consume(data, poly, method);
}
