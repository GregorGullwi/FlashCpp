// A primary class head that expands a parameter pack (`Owner<Ts...>`) denotes
// the same owner as the primary pattern. Both heads of a three-head definition
// must match their own template parameter lists for the member template to
// adopt the in-class declaration identity. Renaming the class-head parameters
// keeps the body bindings positional, including a pack used inside the body.
namespace pack_heads {

template<class... Ts> struct PackOwner {
	template<class V> V convert(V value);
	template<class V, class W> V convert(V value, W offset);
	template<class V> V* address(V* value);
};

template<class... Ts> template<class V>
V PackOwner<Ts...>::convert(V value) { return value; }

template<class... Ts> template<class V, class W>
V PackOwner<Ts...>::convert(V value, W offset) { return static_cast<V>(value + offset); }

template<class... Ts> template<class V>
V* PackOwner<Ts...>::address(V* value) { return value; }

struct Wide { long long first; long long second; };

template<class... Args> struct RenamedPackOwner {
	template<class V> V convert(V value);
};

template<class... Renamed> template<class V>
V RenamedPackOwner<Renamed...>::convert(V value) { return static_cast<V>(value + sizeof...(Renamed)); }

template<class... Ts> struct Outer {
	template<class U> struct Box {
		template<class V> V convert(V value);
		template<class V, class W> V convert(V value, W offset);
	};
};

template<class... Ts> template<class U> template<class V>
V Outer<Ts...>::Box<U>::convert(V value) { return static_cast<V>(value + sizeof...(Ts)); }

template<class... Args> template<class Elem> template<class V, class W>
V Outer<Args...>::Box<Elem>::convert(V value, W offset) { return static_cast<V>(value + offset); }

} // namespace pack_heads

int main() {
	pack_heads::PackOwner<char, short, long long> owner;
	if (owner.convert(static_cast<short>(40)) != 40) {
		return 1;
	}
	if (owner.convert(40LL, 2) != 42LL) {
		return 2;
	}
	int target = 42;
	int* address = owner.address(&target);
	if (address != &target || *address != 42) {
		return 3;
	}
	pack_heads::Wide wide{40, 2};
	if (owner.convert(wide).first != 40) {
		return 4;
	}

	pack_heads::RenamedPackOwner<char, short, long long> renamed;
	if (renamed.convert(static_cast<short>(39)) != 42) {
		return 5;
	}

	pack_heads::Outer<char, short, long long>::Box<int> box;
	if (box.convert(static_cast<short>(39)) != 42) {
		return 6;
	}
	if (box.convert(40LL, 2) != 42LL) {
		return 7;
	}
	pack_heads::Outer<char>::Box<long long> single;
	if (single.convert(static_cast<short>(41)) != 42) {
		return 8;
	}
	return 0;
}
