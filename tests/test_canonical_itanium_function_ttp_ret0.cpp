// Free-function template instantiations with template-template arguments must
// resolve published primary identity and concrete enclosing specializations at
// runtime, across alias templates, qualified/top-level :: owners, nested
// template-id owner chains, mixed native widths, reversed declaration orders,
// and template-template parameter packs.

volatile long long runtime_sink;

namespace ttp_runtime {
template<class T> struct Box { T value; };
template<class T> struct WideBox { T first; T second; };
template<class T, class U> struct Pair { T first; U second; };
template<class T> using BoxAlias = WideBox<WideBox<T>>;

template<template<class> class TT, class T>
long long ttp_size(T value) { return static_cast<long long>(sizeof(TT<T>)) + static_cast<long long>(value); }
template<template<class, class> class TT, class T, class U>
long long ttp_pair_size(T, U) { return static_cast<long long>(sizeof(TT<T, U>)); }
template<template<class> class... TTs>
long long ttp_pack_count() { return static_cast<long long>(sizeof...(TTs)); }
template<template<class> class TT>
long long ttp_fixed(long long value) { return static_cast<long long>(sizeof(TT<short>)) + value; }
}

namespace ttp_alt {
template<class T>
struct AltBox {
	T first;
	T second;
	T third;
};
}

namespace ttp_rev {
// Function templates are declared and defined before the primary templates
// they bind, while the call site checks the concrete primary through sizeof.
template<template<class> class TT>
long long rev_size(long long value) { return static_cast<long long>(sizeof(TT<long long>)) + value; }
template<template<class> class TT, class T>
long long rev_mixed(T value) { return static_cast<long long>(sizeof(TT<T>)) + static_cast<long long>(value); }
template<template<class> class... TTs>
long long rev_pack() { return static_cast<long long>(sizeof...(TTs)); }

template<class T>
struct RevBox { T value; };
template<class T>
using RevAlias = RevBox<T>;
template<class T>
struct RevOwner {
	template<class U>
	using DirectAlias = ttp_runtime::Box<T>;
	template<class U>
	struct Inner {
		template<class V>
		using Alias = ttp_runtime::WideBox<V>;
	};
};

long long rev_use() {
	long long failures = 0;
	failures += (rev_size<RevBox>(1LL) != static_cast<long long>(sizeof(long long)) + 1);
	failures += (rev_size<ttp_rev::RevAlias>(2LL) != static_cast<long long>(sizeof(long long)) + 2);
	failures += (rev_size<ttp_alt::AltBox>(3LL) != 3 * static_cast<long long>(sizeof(long long)) + 3);
	failures += (rev_size<::ttp_alt::AltBox>(0LL) != 3 * static_cast<long long>(sizeof(long long)));
	failures += (rev_size<RevOwner<int>::Inner<char>::Alias>(5LL) != 2 * static_cast<long long>(sizeof(long long)) + 5);
	failures += (rev_mixed<ttp_rev::RevAlias, unsigned short>(4) != static_cast<long long>(sizeof(unsigned short)) + 4);
	failures += (rev_pack<RevBox, ttp_rev::RevAlias, ttp_alt::AltBox>() != 3);
	return failures;
}
}

template<class T>
struct GlobalBox {
	T first;
	T second;
	T third;
};
template<template<class> class TT>
long long global_size(int value) { return static_cast<long long>(sizeof(TT<long long>)) + value; }

int main() {
	long long failures = 0;
	failures += (ttp_runtime::ttp_size<ttp_runtime::Box, short>(1) != static_cast<long long>(sizeof(short)) + 1);
	failures += (ttp_runtime::ttp_size<ttp_runtime::WideBox, short>(2) != 2 * static_cast<long long>(sizeof(short)) + 2);
	failures += (ttp_runtime::ttp_size<ttp_runtime::BoxAlias, short>(3) != 4 * static_cast<long long>(sizeof(short)) + 3);
	failures += (ttp_runtime::ttp_size<::ttp_runtime::Box, int>(4) != static_cast<long long>(sizeof(int)) + 4);
	failures += (ttp_runtime::ttp_size<ttp_alt::AltBox, char>(5) != 3 * static_cast<long long>(sizeof(char)) + 5);
	failures += (ttp_runtime::ttp_size<::ttp_alt::AltBox, char>(6) != 3 * static_cast<long long>(sizeof(char)) + 6);
	failures += (ttp_runtime::ttp_pair_size<ttp_runtime::Pair, int, long long>(7, 8LL) != static_cast<long long>(sizeof(ttp_runtime::Pair<int, long long>)));
	failures += (ttp_runtime::ttp_pack_count<ttp_runtime::Box, ttp_runtime::BoxAlias, ttp_alt::AltBox>() != 3);
	failures += (global_size<GlobalBox>(9) != 3 * static_cast<long long>(sizeof(long long)) + 9);
	failures += (global_size<::GlobalBox>(10) != 3 * static_cast<long long>(sizeof(long long)) + 10);
	failures += (global_size<ttp_runtime::Box>(11) != static_cast<long long>(sizeof(long long)) + 11);
	failures += (ttp_runtime::ttp_fixed<ttp_runtime::Box>(12) != static_cast<long long>(sizeof(short)) + 12);
	failures += (ttp_runtime::ttp_fixed<ttp_runtime::WideBox>(13) != 2 * static_cast<long long>(sizeof(short)) + 13);
	failures += ttp_rev::rev_use();
	runtime_sink = failures;
	return failures == 0 ? 0 : 1;
}
