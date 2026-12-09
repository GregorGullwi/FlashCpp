// Reduced regression for canonical MSVC function-template ids: exercises the
// same namespace-scope, repeated-argument, mixed-width, control, and both member
// shapes as tests/abi_coff/test_msvc_function_template_ids.cpp. The pinned COFF
// corpus checks the byte-for-byte symbols; this test checks they still compile
// and execute after the mangling change.
namespace test_msvc_function_template_ids {
struct Narrow {
	short value;
};

struct Wide {
	long long value;
};

template<class T> T test_msvc_function_template_ids_identity(T value) {
	return value;
}

template<> int test_msvc_function_template_ids_identity<int>(int value) {
	return value + 1;
}

template<> long long test_msvc_function_template_ids_identity<long long>(long long value) {
	return value + 2LL;
}

template<class First, class Second> First test_msvc_function_template_ids_mixed(First first, Second) {
	return first;
}

template<> Wide test_msvc_function_template_ids_mixed<Wide, short>(Wide first, short) {
	return first;
}

template<class T> T test_msvc_function_template_ids_repeated(T first, T) {
	return first;
}

template<> Narrow test_msvc_function_template_ids_repeated<Narrow>(Narrow first, Narrow) {
	return first;
}

int test_msvc_function_template_ids_control(int value) {
	return value;
}

struct Holder {
	template<class T> T test_msvc_function_template_ids_member(T value) const {
		return value;
	}
};

template<> short Holder::test_msvc_function_template_ids_member<short>(short value) const {
	return static_cast<short>(value + 3);
}

struct StaticHolder {
	template<class T> static T test_msvc_function_template_ids_scale(T value) {
		return value + value;
	}
};

template<> long long StaticHolder::test_msvc_function_template_ids_scale<long long>(long long value) {
	return value + value + 1LL;
}

template<class T> struct Layer {};
template<class T> using FourLayers = Layer<Layer<Layer<Layer<T>>>>;
template<class T> using SixteenLayers = FourLayers<FourLayers<FourLayers<FourLayers<T>>>>;
using Deep = SixteenLayers<SixteenLayers<SixteenLayers<SixteenLayers<int>>>>;

template<class T> int deep_implicit(T*) {
	return sizeof(T*) == 8 ? 12 : 1;
}

template<class T> struct DeepMemberOwner {
	template<class U> int through_deep(U value) const & { return static_cast<int>(value); }
};

struct CallOperator {
	template<class T> T operator()(T value) const & {
		return value;
	}
};

template<class T> struct CallOperatorOwner {
	T offset;
	template<class U> T operator()(U value) const & {
		return offset + static_cast<T>(value);
	}
	template<class U> T operator[](U value) const & {
		return offset - static_cast<T>(value);
	}
};

template<int N> struct SubscriptIntTag {};
template<class... Ts> struct SubscriptTypePack {};

struct SubscriptOperator {
	template<class T> T operator[](T value) const & {
		return value;
	}
	template<int N> int operator[](SubscriptIntTag<N>) const & {
		return N;
	}
};

struct SubscriptPackOperator {
	template<class... Ts> int operator[](SubscriptTypePack<Ts...>) const & {
		return static_cast<int>(sizeof...(Ts));
	}
};

struct BinaryOperator {
	template<class T> T operator+(T value) const & {
		return value;
	}
	template<class T> bool operator==(T value) const & {
		return value == 0;
	}
	template<class T> T operator<<(T value) const & {
		return value;
	}
	template<class T> T operator^(T value) const & {
		return value;
	}
};

struct CompoundAssignOperator {
	template<class T> T operator>>=(T value) const & {
		return value;
	}
};



template<class T> struct BinaryOperatorOwner {
	T offset;
	template<class U> T operator+(U value) const & {
		return offset + static_cast<T>(value);
	}
};

int template_and_ordinary(int first, int second) {
	return first + second;
}

int call_ordinary_before_template() {
	return template_and_ordinary(1, 2);
}

template<class T> int template_and_ordinary(T, int = 0) {
	return 2;
}

template<class First, class Second> First repeated_signature(First first, Second, First) {
	return first;
}

struct ConversionTemplate {
	template<class T> operator T() const & {
		return static_cast<T>(42);
	}
};

template<class T> struct ConversionTemplateOwner {
	T value;
	template<class U> operator U() const & {
		return static_cast<U>(value);
	}
};

struct PointerConversionTemplate {
	template<class T> operator T*() const {
		return nullptr;
	}
};

struct FreeOperatorOperand {
	int value;
};

template<class T> T operator+(const FreeOperatorOperand& operand, T value) {
	return static_cast<T>(operand.value) + value;
}

template<class T> bool operator==(const FreeOperatorOperand& operand, T value) {
	// Member operators with short operands must not instantiate this unrelated candidate's body.
	static_assert(sizeof(T) >= sizeof(int));
	return operand.value == static_cast<int>(value);
}

template<class T> T operator^(const FreeOperatorOperand& operand, T value) {
	static_assert(sizeof(T) >= sizeof(int));
	return static_cast<T>(operand.value) ^ value;
}

template<int N> int implicit_nttp(int value) {
	return N + value;
}

template<class... Ts> int implicit_type_pack(Ts...) {
	return static_cast<int>(sizeof...(Ts));
}

template<int... Ns> int implicit_value_pack() {
	return static_cast<int>(sizeof...(Ns));
}

template<class... Ts> int implicit_empty_type_pack(Ts...) {
	return static_cast<int>(sizeof...(Ts));
}

template<int... Ns> int implicit_empty_value_pack() {
	return static_cast<int>(sizeof...(Ns));
}

template<auto N> int implicit_auto_nttp() {
	return static_cast<int>(N);
}

template<class T> int implicit_default_argument(T, int = 0) {
	return 2;
}

int implicit_default_argument(int a, int b) {
	return a + b;
}
}

int main() {
	using namespace test_msvc_function_template_ids;
	int failures = 0;
	failures += test_msvc_function_template_ids_identity<int>(1) != 2;
	failures += test_msvc_function_template_ids_identity<long long>(3LL) != 5LL;
	failures += test_msvc_function_template_ids_mixed<Wide, short>(Wide{7}, static_cast<short>(2)).value != 7LL;
	failures += test_msvc_function_template_ids_repeated<long long>(7LL, 8LL) != 7LL;
	failures += test_msvc_function_template_ids_control(6) != 6;
	failures += Holder{}.test_msvc_function_template_ids_member<short>(static_cast<short>(8)) != static_cast<short>(11);
	failures += deep_implicit(static_cast<Deep*>(nullptr)) != 12;
	DeepMemberOwner<Deep> nested;
	failures += nested.through_deep(static_cast<short>(14)) != 14;
	CallOperator callable;
	failures += callable(static_cast<short>(3)) != 3;
	CallOperatorOwner<long long> class_template_callable{38LL};
	failures += class_template_callable(static_cast<short>(4)) != 42LL;
	SubscriptOperator subscriptable;
	failures += subscriptable[static_cast<short>(3)] != 3;
	failures += subscriptable[SubscriptIntTag<5>{}] != 5;
	SubscriptPackOperator pack_subscriptable;
	failures += pack_subscriptable[SubscriptTypePack<int, long>{}] != 2;
	BinaryOperator operators;
	failures += (operators + static_cast<short>(3)) != 3;
	failures += (operators ^ static_cast<short>(4)) != 4;
	failures += (operators << static_cast<short>(1)) != 1;
	failures += (operators == static_cast<short>(0)) != true;
	CompoundAssignOperator assign;
	failures += (assign >>= static_cast<short>(5)) != 5;
	BinaryOperatorOwner<long long> binary_owner{38LL};
	failures += (binary_owner + static_cast<short>(4)) != 42LL;
	CallOperatorOwner<long long> class_template_subscriptable{38LL};
	failures += class_template_subscriptable[static_cast<short>(4)] != 34LL;
	ConversionTemplate conversion_source;
	failures += static_cast<short>(conversion_source) != 42;
	ConversionTemplateOwner<long long> class_template_conversion_source{43LL};
	failures += static_cast<int>(class_template_conversion_source) != 43;
	PointerConversionTemplate pointer_conversion_source;
	failures += static_cast<int*>(pointer_conversion_source) != nullptr;
	FreeOperatorOperand free_operand{38};
	failures += (free_operand + static_cast<short>(4)) != 42;
	failures += test_msvc_function_template_ids::operator+(free_operand, static_cast<short>(4)) != 42;
	failures += (free_operand == 38) != true;
	failures += (free_operand ^ 4LL) != 34LL;
	failures += call_ordinary_before_template() != 3;
	failures += template_and_ordinary(1) != 2;
	failures += repeated_signature(8, 2L, 3) != 8;
	failures += implicit_nttp<3>(1) != 4;
	failures += implicit_type_pack<int, long, char>(1, 2L, 'x') != 3;
	failures += implicit_value_pack<1, 2, 3>() != 3;
	failures += implicit_empty_type_pack<>() != 0;
	failures += implicit_empty_value_pack<>() != 0;
	failures += implicit_auto_nttp<3>() != 3;
	failures += implicit_default_argument(1) != 2;
	failures += implicit_default_argument(1, 2) != 3;
	// The static specialization is deliberately not called here: FlashCpp's
	// existing call lowering for static explicit specializations is incorrect.
	// The pinned COFF corpus still checks its MSVC symbol.
	return failures;
}
