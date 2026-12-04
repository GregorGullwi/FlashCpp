namespace abi {
template<class T> struct Box { T value; };
template<class T, class U> struct Pair { T first; U second; };
template<class T> using Alias = Box<T>;
template<int N> struct Indexed { int value; };
template<unsigned long long N> struct Count { int value; };
struct Owner {
	char small;
	long long wide;
	int method(Box<short>);
};
void box_int(Box<int>) {}
void box_longlong(Box<long long>) {}
void pair_mixed(Pair<unsigned char, long>) {}
void nested_box(Box<Pair<char, double>>) {}
void alias_box(Alias<long>) {}
void member_box(int (Owner::*)(Box<unsigned int>)) {}
void repeated_box(Box<int>, Box<int>) {}
void differing_box(Box<int>, Box<long long>) {}
void box_ptr(Box<unsigned short>*) {}
void repeated_nested(Box<Pair<char, double>>, Box<Pair<char, double>>) {}
void deep_nested(Box<Box<Box<Box<Box<Box<int>>>>>>) {}
void indexed(Indexed<7>) {}
void negative(Indexed<-3>) {}
void count(Count<18446744073709551615ULL>) {}
}
void global_box(abi::Box<int>, abi::Box<long>) {}
