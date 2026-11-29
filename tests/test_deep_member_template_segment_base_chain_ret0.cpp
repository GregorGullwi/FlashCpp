// A member-template segment in a deferred base chain keeps its stack use
// bounded at 1,024 logical inheritance levels.

template<int Depth>
struct MemberTemplateChain;

template<int Depth>
struct MemberTemplateSelector {
	template<class T>
	struct Rebind {
		using type = MemberTemplateChain<Depth - 1>;
	};
};

template<int Depth>
struct MemberTemplateChain : MemberTemplateSelector<Depth>::template Rebind<int>::type {};

template<>
struct MemberTemplateChain<0> {
	char value;
};

static_assert(sizeof(MemberTemplateChain<1024>) == sizeof(char));

int main() {
	return 0;
}
