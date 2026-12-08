namespace itanium_ctor_owner_identity_runtime {
struct Plain {
	unsigned short small;
	long long wide;
	Plain();
	Plain(const Plain& other);
};

Plain::Plain() : small(0), wide(0) {}
Plain::Plain(const Plain& other) : small(other.small), wide(other.wide) {}

template<class T> struct Box {
	T value;
	Box();
	Box(T input, unsigned short extra, long long big, char tiny);
};

template<class T> Box<T>::Box() : value() {}
template<class T> Box<T>::Box(T input, unsigned short extra, long long big, char tiny)
	: value(static_cast<T>(input + extra + big + tiny)) {}

struct VBase { int base; VBase(); };
VBase::VBase() : base(0) {}

template<class T> struct Derived : virtual VBase {
	T value;
	Derived();
};

template<class T> Derived<T>::Derived() : VBase(), value() {}

template<class T> struct Holder { struct Inner : virtual VBase { Inner() : value() {} T value; }; };

long long repeated(Box<int> first, Box<int> second) {
	return first.value + second.value;
}

int check() {
	Plain original;
	Plain copy(original);
	Box<int> box;
	Box<long long> wide(1LL, 2U, 3LL, 'd');
	Derived<int> derived;
	Holder<short> outer;
	Holder<short>::Inner inner;
	Box<int> other;
	(void)outer;
	return original.small == 0 && original.wide == 0 && copy.small == 0 && copy.wide == 0 && box.value == 0 &&
		wide.value == static_cast<long long>(1 + 2 + 3 + 'd') && derived.value == 0 && inner.value == 0 &&
		repeated(box, other) == 0 ? 0 : 1;
}
}

int main() {
	return itanium_ctor_owner_identity_runtime::check();
}
