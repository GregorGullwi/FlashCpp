// Global-qualified template-owned template-template arguments inside a
// namespace resolve their owner at the global namespace identity, even when a
// same-named owner template exists in the enclosing namespace.

template <class T>
struct Wrap {
	T first;
	T second;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Wrap<U>;
};
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 3;

namespace shadow_ns {
template <class T>
struct Wrap {
	T first;
	T second;
	T third;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Wrap<U>;
};
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 7;

const long long *global_address() { return &holder<::Outer<int>::Alias>; }
const long long *local_address() { return &holder<Outer<int>::Alias>; }
}

volatile long long runtime_value;

int main() {
	runtime_value = *shadow_ns::global_address();
	if (runtime_value != 23) {
		return 1;
	}
	runtime_value = *shadow_ns::local_address();
	if (runtime_value != 31) {
		return 2;
	}
	if (shadow_ns::global_address() == shadow_ns::local_address()) {
		return 3;
	}
	return 0;
}
