// Regression: out-of-line class-template constructors must replay qualified
// base mem-initializers as base initializers during instantiation, including
// inherited virtual bases named by the most-derived constructor.

namespace N {
	template<class T>
	struct Base {
		int value;
		Base(int v) : value(v) {}
	};
}

template<class T>
struct Derived : N::Base<T> {
	Derived(int v);
};

template<class T>
Derived<T>::Derived(int v) : N::Base<T>(v) {}

int virtual_base_initializations = 0;

struct VirtualRoot {
	long long value;
	explicit VirtualRoot(long long initial) : value(initial) { ++virtual_base_initializations; }
};

struct VirtualBranch : virtual VirtualRoot {
	explicit VirtualBranch(int initial) : VirtualRoot(initial) {}
};

template<class T>
struct TemplateOwner : VirtualBranch {
	explicit TemplateOwner(T value);
};

template<class T>
TemplateOwner<T>::TemplateOwner(T value) : VirtualRoot{value}, VirtualBranch(1) {}

struct DefaultRoot {
	int value;
	explicit DefaultRoot(int initial = 7) : value(initial) {}
};

struct DefaultBranch : virtual DefaultRoot {};

template<class T>
struct ShadowingOwner : DefaultBranch {
	T DefaultRoot;
	explicit ShadowingOwner(T value);
};

template<class T>
ShadowingOwner<T>::ShadowingOwner(T value) : DefaultRoot(value) {}

int main() {
	Derived<int> d(42);
	if (d.value != 42) {
		return 1;
	}
	TemplateOwner<short> first(19);
	TemplateOwner<long long> second(23);
	if (first.value != 19 || second.value != 23 || virtual_base_initializations != 2) {
		return 2;
	}
	ShadowingOwner<short> shadowed(11);
	if (shadowed.DefaultRoot != 11 || static_cast<DefaultRoot&>(shadowed).value != 7) {
		return 3;
	}
	return 0;
}
