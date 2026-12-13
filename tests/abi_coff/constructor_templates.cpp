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

struct PlainPack {
	long long number;

	template<class... Args>
	PlainPack(long long value, Args...) : number(value) {}
};

template<class T>
struct OwnerPack {
	long long number;

	template<class... Args>
	OwnerPack(T value, Args...) : number(value) {}
};

struct DefaultedPack {
	long long number;

	template<class... Args, class Tag = short>
	DefaultedPack(long long value, Args...) : number(value) {}
};

struct ConstReferences {
	long long number;

	template<class... Args>
	ConstReferences(int value, const Args&...) : number(value) {}
};

struct ForwardingPack {
	long long number;

	template<class... Args>
	ForwardingPack(int value, Args&&...) : number(value) {}
};

template<class T, int N>
struct ValueTag {
	T value;
	ValueTag(T input) : value(input) {}
};

struct DeducedValue {
	long long number;
	template<class T, int N>
	DeducedValue(const ValueTag<T, N>& input) : number(input.value + N) {}
};

struct DefaultValues {
	long long number;
	template<int Bias = -3, unsigned Scale = 0, bool Enabled = true>
	DefaultValues(short input) : number(input + Bias + Scale + Enabled) {}
};

template<class T>
struct ValueOwner {
	long long number;
	template<int Bias = 5>
	ValueOwner(T input) : number(input + Bias) {}
};

struct AutoValue {
	long long number;
	template<auto Bias = 3LL>
	AutoValue(short input) : number(input + Bias) {}
};

struct NullValue {
	long long number;
	template<auto Value = nullptr>
	NullValue(short input) : number(Value == nullptr ? input : -1) {}
};

struct TypedNullValue {
	long long number;
	// This fixed-type ABI control retains the nullptr argument without using it in an expression.
	template<decltype(nullptr) Value = nullptr>
	TypedNullValue(long long input) : number(input) {}
};

struct NullMemberOwner {
	int first;
};

struct NullMemberValue {
	long long number;
	template<int NullMemberOwner::* Member = nullptr>
	NullMemberValue(short input) : number(Member == nullptr ? input : -1) {}
};

template<int... Ns>
struct ValueTags {
	ValueTags(int) {}
};

template<class T, int... Ns>
struct IndexedTags {
	IndexedTags(int) {}
};

template<int... Ns>
int count_values(const ValueTags<Ns...>&) {
	return static_cast<int>(sizeof...(Ns));
}

struct ValuePacks {
	long long number;
	template<int... Ns>
	ValuePacks(long long input, const ValueTags<Ns...>& tags) : number(input + count_values(tags)) {}
};

struct EmptyValues {
	long long number;
	template<int... Ns>
	EmptyValues(short input) : number(input + sizeof...(Ns)) {}
};

long long use_constructor_templates() {
	const Payload first{3};
	const Payload second{5};
	Plain plain(first, second);
	Owner<short> narrow(static_cast<short>(6));
	Owner<int> wide(16);
	return plain.number + narrow.number + wide.number;
}

long long use_const_reference_packs(short& first, long long second) {
	ConstReferences mixed(0, first, second);
	ConstReferences temporary(0, static_cast<short>(3), 4LL);
	ForwardingPack forwarded(0, first, second);
	ForwardingPack moved(0, static_cast<short>(5), 6LL);
	return mixed.number + temporary.number + forwarded.number + moved.number;
}

long long use_constructor_packs() {
	PlainPack first(1LL);
	PlainPack second(2LL, static_cast<short>(3));
	PlainPack third(3LL, static_cast<short>(4), 5LL);
	OwnerPack<short> fourth(static_cast<short>(6));
	OwnerPack<short> fifth(static_cast<short>(7), 'a');
	OwnerPack<short> sixth(static_cast<short>(8), 'b', 9LL);
	DefaultedPack empty(10LL);
	DefaultedPack nonempty(11LL, 12);
	return first.number + second.number + third.number + fourth.number + fifth.number + sixth.number + empty.number + nonempty.number;
}

long long use_constructor_values() {
	ValueTag<short, -3> tag(static_cast<short>(45));
	DeducedValue deduced(tag);
	DefaultValues defaults(static_cast<short>(44));
	ValueOwner<long long> owned(37LL);
	AutoValue automatic(static_cast<short>(39));
	NullValue null_value(static_cast<short>(42));
	TypedNullValue typed_null_value(42LL);
	NullMemberValue null_member_value(static_cast<short>(42));
	ValueTags<2, -3> tags(0);
	IndexedTags<short, 2, -3> indexed(0);
	ValuePacks packed(40LL, tags);
	EmptyValues empty_values(static_cast<short>(42));
	return deduced.number + defaults.number + owned.number + automatic.number + packed.number + empty_values.number + null_value.number
		+ typed_null_value.number + null_member_value.number;
}
}
