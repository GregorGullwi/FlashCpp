namespace deferred_alias_multi {
template<class T> struct Owner {
	T wide;
	template<class U> struct Inner { U value; };
};
template<class T> using Alias = typename Owner<int>::template Inner<T>;
int from_alias(Alias<short>);
}
