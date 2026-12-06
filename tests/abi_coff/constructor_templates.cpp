namespace abi_ctor_template {
struct Payload {
	short value;
};

struct Plain {
	long long number;

	template<class T>
	Plain(const T& first, const T& second) : number(first.value + second.value) {}
};

template<class T>
struct Owner {
	long long number;

	Owner(T narrow) : Owner(narrow, 12LL) {}

private:
	template<class U>
	Owner(T narrow, U wide) : number(narrow + wide) {}
};

long long use_constructor_templates() {
	const Payload first{3};
	const Payload second{5};
	Plain plain(first, second);
	Owner<short> narrow(static_cast<short>(6));
	Owner<int> wide(16);
	return plain.number + narrow.number + wide.number;
}
}
