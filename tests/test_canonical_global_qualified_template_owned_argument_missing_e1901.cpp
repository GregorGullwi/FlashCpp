// A global-qualified template-owned template-template argument must resolve its
// owner from the global namespace through published identities. With only a
// namespace-scoped Outer<int>::Alias present, ::Outer<int>::Alias inside the
// namespace must fail closed instead of binding to shadow_ns::Outer.

namespace shadow_ns {
template <class T>
struct Wrap {
	T value;
};
template <class T>
struct Outer {
	template <class U>
	using Alias = Wrap<U>;
};
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;
constexpr long long bad = holder<::Outer<int>::Alias>;
}

int main() {
	return 0;
}
