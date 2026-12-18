// Ordinary lookup for a template-template argument must visit enclosing class
// scopes before outer namespaces, so same-named member templates and member
// aliases shadow namespace templates. The class-template cases stay fail-closed
// for canonical publication, but their argument selection still resolves to the
// enclosing owner rather than a same-named namespace template. A leading `::`
// must bypass both enclosing class and namespace scopes, and derived classes
// must search inherited base members before falling back to namespaces.

template <class T>
struct GlobalW {
	T value;
	long long extra;
};
template <class T>
using W = GlobalW<T>;

namespace shadow_ns {
template <class T>
struct Wrap {
	T value;
};
template <class T>
using Wrapper = Wrap<T>;
template <class T>
struct LocalW {
	int value;
};
template <class T>
using W = LocalW<T>;
template <class T>
struct InheritedWrap {
	long long value;
};
template <class T>
struct InheritedTemplateWrap {
	int value;
};
struct InheritedBase {
	template <class T>
	using W = InheritedWrap<T>;
};
struct InheritedTemplateBase {
	template <class T>
	struct InheritedTemplateWrap {
		T value;
		long long extra;
	};
};
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;

inline long long global_qualified_value() { return holder<::W>; }

struct Owner {
	template <class T>
	struct MemberWrap {
		T value;
		long long extra;
	};
	template <class T>
	using Wrapper = MemberWrap<T>;
	template <class T>
	struct Wrap {
		T value;
		long long extra;
	};
	template <class T>
	using W = LocalW<T>;
	static_assert(holder<Wrapper> == 17, "member alias must shadow namespace alias");
	static_assert(holder<Wrap> == 17, "member template must shadow namespace template");
	static_assert(holder<::W> == 17, "global-qualified alias must ignore class and namespace aliases");
	constexpr long long alias_value() const { return holder<Wrapper>; }
};

struct InheritedDerived : InheritedBase {
	static_assert(holder<W> == 9, "inherited base alias template must shadow namespace alias");
	static_assert(holder<::W> == 17, "global-qualified alias must ignore inherited base and namespace aliases");
	static constexpr long long inherited_value = holder<W>;
};
struct InheritedTemplateDerived : InheritedTemplateBase {
	static_assert(holder<InheritedTemplateWrap> == 17,
		"inherited base class template must shadow namespace class template");
	static constexpr long long inherited_template_value = holder<InheritedTemplateWrap>;
};

template <class T>
struct TemplateOwner {
	template <class U>
	struct MemberWrap {
		U value;
		long long extra;
	};
	template <class U>
	using Wrapper = MemberWrap<U>;
	template <class U>
	struct Wrap {
		U value;
		long long extra;
	};
	static_assert(holder<Wrapper> == 17, "member alias must shadow namespace alias in a template");
	static_assert(holder<Wrap> == 17, "member template must shadow namespace template in a template");
};
}

volatile long long runtime_value;

int main() {
	shadow_ns::Owner owner{};
	runtime_value = owner.alias_value();
	if (runtime_value != 17) {
		return 1;
	}
	runtime_value = shadow_ns::holder<shadow_ns::Wrapper>;
	if (runtime_value != 9) {
		return 2;
	}
	runtime_value = shadow_ns::holder<shadow_ns::Wrap>;
	if (runtime_value != 9) {
		return 3;
	}
	runtime_value = shadow_ns::global_qualified_value();
	if (runtime_value != 17) {
		return 4;
	}
	runtime_value = shadow_ns::holder<shadow_ns::W>;
	if (runtime_value != 5) {
		return 5;
	}
	runtime_value = shadow_ns::InheritedDerived::inherited_value;
	if (runtime_value != 9) {
		return 6;
	}
	runtime_value = shadow_ns::InheritedTemplateDerived::inherited_template_value;
	if (runtime_value != 17) {
		return 7;
	}
	return 0;
}
