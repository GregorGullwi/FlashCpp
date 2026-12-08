// Reduced, standard-library-free regression for class-template assignment
// owners. Every operator= below must be emitted and called through the same
// canonical owner identity as its constructor, never a registry $hash spelling.
namespace itanium_assignment_owner_runtime {
struct Plain {
	unsigned short small;
	long long wide;
	Plain();
	Plain(const Plain& other);
	Plain& operator=(const Plain& other);
};

Plain::Plain() : small(0), wide(0) {}
Plain::Plain(const Plain& other) : small(other.small), wide(other.wide) {}
Plain& Plain::operator=(const Plain& other) {
	small = other.small;
	wide = other.wide;
	return *this;
}

template<class T> struct Owner {
	T value;
	Owner();
	Owner(T input);
	Owner& operator=(const Owner& other);
	Owner& operator=(T input);
};

template<class T> Owner<T>::Owner() : value() {}
template<class T> Owner<T>::Owner(T input) : value(input) {}
template<class T> Owner<T>& Owner<T>::operator=(const Owner<T>& other) {
	value = other.value;
	return *this;
}
template<class T> Owner<T>& Owner<T>::operator=(T input) {
	value = input;
	return *this;
}

struct VBase { int base; VBase(); };
VBase::VBase() : base(0) {}

template<class T> struct Derived : virtual VBase {
	T value;
	Derived();
};
template<class T> Derived<T>::Derived() : VBase(), value() {}

template<class T> struct Holder { struct Inner : virtual VBase { T value; Inner() : VBase(), value() {} }; };

int check() {
	Plain plain;
	Plain copy(plain);
	Plain assigned;
	assigned = copy;
	Owner<int> integer;
	Owner<int> integer_copy(integer);
	Owner<int> integer_assigned;
	integer_assigned = integer_copy;
	integer_assigned = 42;
	Owner<unsigned short> small;
	Owner<unsigned short> small_copy(small);
	Owner<unsigned short> small_assigned;
	small_assigned = small_copy;
	small_assigned = static_cast<unsigned short>(7);
	Owner<long long> wide(3LL);
	Owner<long long> wide_copy(wide);
	Owner<long long> wide_assigned;
	wide_assigned = wide_copy;
	wide_assigned = 11LL;
	Derived<int> derived;
	Holder<short>::Inner inner;
	(void)assigned;
	(void)integer_assigned;
	(void)small_assigned;
	(void)wide_assigned;
	return plain.small == 0 && plain.wide == 0 && copy.small == 0 && copy.wide == 0 && assigned.small == 0 &&
		assigned.wide == 0 && integer_assigned.value == 42 && small_assigned.value == 7 && wide_assigned.value == 11 &&
		derived.value == 0 && inner.value == 0 ? 0 : 1;
}
}

int main() {
	return itanium_assignment_owner_runtime::check();
}
