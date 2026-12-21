// Ordinary lookup for a template-template argument must visit enclosing class
// scopes before outer namespaces, so same-named member templates and member
// aliases shadow namespace templates. The class-template cases stay fail-closed
// for canonical publication, but their argument selection still resolves to the
// enclosing owner rather than a same-named namespace template.

namespace shadow_ns {
template <class T>
struct Wrap {
	T value;
};
template <class T>
using Wrapper = Wrap<T>;
template <template <class> class TT>
constexpr long long holder = sizeof(TT<long long>) + 1;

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
	static_assert(holder<Wrapper> == 17, "member alias must shadow namespace alias");
	static_assert(holder<Wrap> == 17, "member template must shadow namespace template");
	constexpr long long alias_value() const { return holder<Wrapper>; }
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
	return 0;
}
