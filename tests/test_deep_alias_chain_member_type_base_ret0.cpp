// A member alias whose target is another alias still resolves a 1,024-level
// deferred inheritance chain without native recursion growth.

template<int Depth>
struct AliasChainMemberBase;

template<int Depth>
struct AliasChainSelector {
	using Intermediate = AliasChainMemberBase<Depth - 1>;
	using type = Intermediate;
};

template<int Depth>
struct AliasChainMemberBase : AliasChainSelector<Depth>::type {};

template<>
struct AliasChainMemberBase<0> {
	long long value;
};

static_assert(sizeof(AliasChainMemberBase<1024>) == sizeof(long long));

int main() {
	return 0;
}
