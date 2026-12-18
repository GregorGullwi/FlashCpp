// A global-qualified multi-component template-template argument must resolve
// from the global namespace through published identities. When only a
// namespace-scoped Owner::W exists, ::Owner::W must fail closed instead of
// falling back to the namespace-qualified member.

namespace shadow_ns {
template <class T>
struct W {
	static constexpr long long value = 5;
};
template <class T>
struct Owner {
	template <class U>
	using W = W<U>;
};
}

template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;

int main() {
	return holder<::Owner::W> == 1 ? 0 : 1;
}
