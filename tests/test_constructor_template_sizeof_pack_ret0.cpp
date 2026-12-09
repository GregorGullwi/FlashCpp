// A ctor-template member initializer in a class-template specialization must
// resolve sizeof...(args) against the constructor's function parameter pack,
// independently of the class template's own parameter pack.
// Non-type arguments and their empty/nonempty packs must also survive replay.
// sizeof must distinguish value parameters from type operands and preserve their deduced widths.
template<class T>
struct Counter {
	long long total;

	template<class... Args>
	Counter(long long seed, Args&&... args) : total(seed + sizeof...(args)) {}
};

template<class... Tags>
struct Probe {
	long long value;

	template<class... Args>
	Probe(long long seed, Args&&... args)
		: value(seed + static_cast<long long>(sizeof...(Tags)) * 10 +
				 static_cast<long long>(sizeof...(args)) +
				 (0 + ... + static_cast<int>(sizeof(Args)))) {}
};

namespace abi_ctor_template {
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
}

template<auto Value = 3LL>
int default_auto_nttp_size() {
	return static_cast<int>(sizeof(Value));
}

template<decltype(auto) Value = 3LL>
int default_decltype_auto_nttp_size() {
	return static_cast<int>(sizeof(Value));
}

template<auto Value = static_cast<short>(3)>
int default_short_nttp_size() {
	return static_cast<int>(sizeof(Value));
}

template<short Value = 3LL>
int typed_short_nttp_size() {
	return static_cast<int>(sizeof(Value));
}

template<class Type, auto Value>
int mixed_sizeof_operands() {
	return static_cast<int>(100 * sizeof(Type) + 10 * sizeof(Value) + sizeof(decltype(Value)));
}

int main() {
	Counter<short> empty(1);
	Counter<long long> two(2, 3, 4);
	if (empty.total != 1) {
		return 1;
	}
	if (two.total != 4) {
		return 2;
	}

	Probe<int, short, char> three_tags(1, 2, 3, 4);
	Probe<int> one_tag(5);
	if (three_tags.value != 46) {
		return 3;
	}
	if (one_tag.value != 15) {
		return 4;
	}

	abi_ctor_template::ValueTag<short, -3> tag(static_cast<short>(45));
	abi_ctor_template::DeducedValue deduced(tag);
	abi_ctor_template::DefaultValues defaults(static_cast<short>(44));
	abi_ctor_template::ValueOwner<long long> owned(37LL);
	abi_ctor_template::AutoValue automatic(static_cast<short>(39));
	abi_ctor_template::NullValue null_value(static_cast<short>(42));
	abi_ctor_template::TypedNullValue typed_null_value(42LL);
	abi_ctor_template::NullMemberValue null_member_value(static_cast<short>(42));
	abi_ctor_template::ValueTags<2, -3> tags(0);
	abi_ctor_template::ValuePacks packed(40LL, tags);
	abi_ctor_template::EmptyValues empty_values(static_cast<short>(42));
	if (deduced.number != 42 || defaults.number != 42 || owned.number != 42 || automatic.number != 42 ||
		packed.number != 42 || empty_values.number != 42) {
		return 5;
	}
	if (default_auto_nttp_size<>() != sizeof(long long) || default_decltype_auto_nttp_size<>() != sizeof(long long) ||
		default_short_nttp_size<>() != sizeof(short) || typed_short_nttp_size<>() != sizeof(short) ||
		mixed_sizeof_operands<short, 3LL>() != 100 * sizeof(short) + 11 * sizeof(long long) ||
		mixed_sizeof_operands<long long, static_cast<short>(3)>() != 100 * sizeof(long long) + 11 * sizeof(short)) {
		return 6;
	}
	if (null_value.number != 42 || typed_null_value.number != 42) {
		return 7;
	}
	if (null_member_value.number != 42) {
		return 8;
	}
	return 0;
}
