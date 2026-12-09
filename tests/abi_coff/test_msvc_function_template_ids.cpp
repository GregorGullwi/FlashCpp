// Clang-pinned COFF corpus for canonical MSVC function-template ids. No includes.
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

template<class T, class U> T implicit_add(T wide, U small) {
	return wide + static_cast<T>(small);
}

long long use_implicit() {
	return implicit_add(40LL, static_cast<short>(2));
}

template<class T> struct GenericHolder {
	T offset;
	template<class U> T add_member(U small) const & {
		return offset + static_cast<T>(small);
	}
	template<class U> static U pass_member(U value) {
		return value;
	}
	template<class U> T operator()(U small) const & {
		return offset + static_cast<T>(small);
	}
	template<class U> T operator[](U small) const & {
		return offset - static_cast<T>(small);
	}
};

long long use_implicit_member() {
	GenericHolder<long long> holder{38LL};
	return holder.add_member(static_cast<short>(2)) + GenericHolder<long long>::pass_member<short>(2);
}

struct CallOperator {
	template<class T> T operator()(T value) const & {
		return value;
	}
};

short use_call_operator() {
	CallOperator callable;
	return callable(static_cast<short>(3));
}

long long use_class_template_call_operator() {
	GenericHolder<long long> callable{38LL};
	return callable(static_cast<short>(4));
}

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

short use_subscript_operator() {
	SubscriptOperator subscriptable;
	SubscriptPackOperator pack_subscriptable;
	return static_cast<short>(subscriptable[static_cast<short>(3)] + subscriptable[SubscriptIntTag<5>{}] +
		pack_subscriptable[SubscriptTypePack<int, long>{}]);
}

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

short use_binary_operators() {
	BinaryOperator operators;
	const short value = 3;
	return static_cast<short>(operators + value) + static_cast<short>(operators ^ value) +
		static_cast<short>(operators << value) + static_cast<short>(operators == value);
}

struct CompoundAssignOperator {
	template<class T> T operator>>=(T value) const & {
		return value;
	}
};

short use_compound_assign_operator() {
	CompoundAssignOperator assign;
	return assign >>= static_cast<short>(3);
}



template<class T> struct BinaryOperatorOwner {
	T offset;
	template<class U> T operator+(U value) const & {
		return offset + static_cast<T>(value);
	}
};

long long use_class_template_binary_operator() {
	BinaryOperatorOwner<long long> owner{38LL};
	return owner + static_cast<short>(4);
}

long long use_class_template_subscript_operator() {
	GenericHolder<long long> subscriptable{38LL};
	return subscriptable[static_cast<short>(4)];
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

short use_conversion_template() {
	ConversionTemplate source;
	return static_cast<short>(source);
}

int use_class_template_conversion() {
	ConversionTemplateOwner<long long> source{43LL};
	return static_cast<int>(source);
}

int* use_pointer_conversion_template() {
	PointerConversionTemplate source;
	return static_cast<int*>(source);
}

struct FreeOperatorOperand {
	int value;
};

template<class T> T operator+(const FreeOperatorOperand& operand, T value) {
	return static_cast<T>(operand.value) + value;
}

template<class T> bool operator==(const FreeOperatorOperand& operand, T value) {
	return operand.value == static_cast<int>(value);
}

template<class T> T operator^(const FreeOperatorOperand& operand, T value) {
	return static_cast<T>(operand.value) ^ value;
}

short use_free_operator() {
	FreeOperatorOperand operand{38};
	return operand + static_cast<short>(4);
}

short use_qualified_free_operator() {
	FreeOperatorOperand operand{38};
	return test_msvc_function_template_ids::operator+(operand, static_cast<short>(4));
}

bool use_free_comparison_operator() {
	FreeOperatorOperand operand{38};
	return operand == 38;
}

long long use_free_bitwise_operator() {
	FreeOperatorOperand operand{38};
	return operand ^ 4LL;
}

template<auto Value>
int auto_null_argument(short input) {
	return Value == nullptr ? input + 7 : -1;
}

template<decltype(nullptr) Value>
int typed_null_argument(short input) {
	// This fixed-type ABI control retains the nullptr argument without using it in an expression.
	return input + 7;
}

template<auto... Values>
int mixed_null_pack() {
	return static_cast<int>(sizeof...(Values));
}

struct NullValueMember {
	template<auto Value>
	short null_member(short input) const & {
		return Value == nullptr ? input : static_cast<short>(-1);
	}
};

template<class T>
struct NullValueOwner {
	T base;
	template<auto Value>
	T null_member(short input) const & {
		return Value == nullptr ? base + input : static_cast<T>(-1);
	}
};

int use_null_template_values() {
	NullValueMember member;
	NullValueOwner<long long> owner{35LL};
	return auto_null_argument<nullptr>(static_cast<short>(35)) + typed_null_argument<nullptr>(static_cast<short>(35))
		+ member.null_member<nullptr>(static_cast<short>(42)) + static_cast<int>(owner.null_member<nullptr>(static_cast<short>(7)))
		+ mixed_null_pack<nullptr, static_cast<short>(2), 3LL, nullptr>() + mixed_null_pack<>();
}

struct NullPlain {
	int first;
};

struct NullSecond {
	long long second;
};

struct NullSingle : NullPlain {
	long long other;
};

struct NullMultiple : NullPlain, NullSecond {
	short value;
};

struct NullPolymorphic {
	virtual int inspect() const = 0;
	int value;
};

struct NullVirtual : virtual NullPlain {
	int value;
};

struct NullIndirectVirtual : NullVirtual {
	short other;
};

template<class T>
struct NullRecord {
	T value;
};

using NullTemplateOwner = NullRecord<long long>;
using NullPlainPointer = int NullPlain::*;
constexpr NullPlainPointer named_null = nullptr;

template<NullPlainPointer Member>
int null_member_plain(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullSingle::* Member>
int null_member_single(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullMultiple::* Member>
int null_member_multiple(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullPolymorphic::* Member>
int null_member_polymorphic(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullVirtual::* Member>
int null_member_virtual(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int NullIndirectVirtual::* Member>
int null_member_indirect_virtual(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<long long NullTemplateOwner::* Member>
int null_member_template_owner(short input) {
	return Member == nullptr ? input + 7 : -1;
}

template<int (NullPlain::* Member)(short)>
int null_member_function(short input) {
	return Member == nullptr ? input + 7 : -1;
}

struct NullReceiver {
	template<int NullPlain::* Member>
	short null_member_value(short input) const & {
		return Member == nullptr ? input : static_cast<short>(-1);
	}
};

int use_null_member_template_values() {
	NullReceiver receiver;
	return null_member_plain<nullptr>(static_cast<short>(35)) + null_member_plain<named_null>(static_cast<short>(35))
		+ null_member_single<nullptr>(static_cast<short>(35))
		+ null_member_multiple<nullptr>(static_cast<short>(35)) + null_member_polymorphic<nullptr>(static_cast<short>(35))
		+ null_member_virtual<nullptr>(static_cast<short>(35)) + null_member_indirect_virtual<nullptr>(static_cast<short>(35))
		+ null_member_template_owner<nullptr>(static_cast<short>(35)) + null_member_function<nullptr>(static_cast<short>(35))
		+ receiver.null_member_value<nullptr>(static_cast<short>(42));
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

int use_implicit_pack_and_nttp() {
	return implicit_nttp<3>(1) + implicit_type_pack<int, long, char>(1, 2L, 'x') + implicit_value_pack<1, 2, 3>();
}

int use_implicit_empty_packs() {
	return implicit_empty_type_pack<>() + implicit_empty_value_pack<>() + implicit_auto_nttp<3>();
}
}

namespace first_template_owner {
template<class T> T repeated_primary(T value) { return value; }
template<> int repeated_primary<int>(int value) { return value + 1; }
}

namespace second_template_owner {
template<class T> T repeated_primary(T value) { return value; }
template<> int repeated_primary<int>(int value) { return value + 2; }
}

int use_repeated_primary() {
	short first = 3;
	short second = 4;
	return first_template_owner::repeated_primary(first) + second_template_owner::repeated_primary(second);
}
