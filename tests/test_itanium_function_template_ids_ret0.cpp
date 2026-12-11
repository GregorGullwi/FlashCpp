// Reduced regression for canonical Itanium free-function-template ids. The
// companion shell corpus pins the byte-for-byte clang symbols; this test keeps
// the same instantiation shapes compiling and executing after the mangling
// change. It mixes integral, enum, nullptr, auto, dependent-value, pointer,
// reference, class, nested-template, and pack arguments.
namespace test_itanium_function_template_ids {
struct Widget {
	long long wide;
};

struct Small {
	short narrow;
};

enum PlainEnum : int {
	PlainA = 3,
	PlainNeg = -3
};

template<class T>
struct Box {
	T value;
};

template<class T>
int identity(T value) {
	return static_cast<int>(value);
}

template<>
int identity<int>(int value) {
	return value + 1;
}

template<class T>
T pass_through(T value) {
	return value;
}

template<int N>
int integral_nttp(int value) {
	return N + value;
}

template<unsigned long long N>
int wide_nttp() {
	return static_cast<int>(N);
}

template<bool N>
int bool_nttp() {
	return N ? 4 : 5;
}

template<PlainEnum E>
int enum_nttp() {
	// The enum value is not read here: independent of this mangling change, an
	// enum NTTP used in an expression currently trips the documented canonical
	// identity gap, and this regression only needs the instantiation symbol.
	return 0;
}

template<decltype(nullptr) P>
int typed_null_nttp(short value) {
	return P == nullptr ? value : -1;
}

template<auto V>
int auto_nttp(short value) {
	return static_cast<int>(V) + value;
}

template<class T, T V>
int dependent_value_nttp(T value) {
	return static_cast<int>(value) + static_cast<int>(V);
}

template<class T, int N>
int mixed_type_value(T value) {
	return static_cast<int>(value) + N;
}

template<int N, class T>
int mixed_value_type(T value) {
	return static_cast<int>(value) + N;
}

template<class T>
int pointer_arg(T*, T*) {
	return 1;
}

template<class T>
int reference_arg(T& value, const T&) {
	return static_cast<int>(value);
}

template<class T>
int repeated_signature(T, T, T*) {
	return static_cast<int>(sizeof(T));
}

template<class... Ts>
int type_pack(Ts...) {
	return static_cast<int>(sizeof...(Ts));
}

template<int... Ns>
int value_pack() {
	return static_cast<int>(sizeof...(Ns));
}

template<class T, class... Ts>
int mixed_pack(T first, Ts...) {
	return static_cast<int>(first) + static_cast<int>(sizeof...(Ts));
}

template<auto... Vs>
int auto_pack() {
	return static_cast<int>(sizeof...(Vs));
}

template<bool... Bs>
int bool_pack() {
	return static_cast<int>(sizeof...(Bs));
}

template<class T>
int nested_type_argument() {
	return static_cast<int>(sizeof(T));
}

// [temp.param]/6 ignores top-level cv on a non-type parameter; the literal type
// is the cv-unqualified declared type, not the cv-qualified spelling.
template<const int N>
int const_int_nttp(int value) {
	return N + value;
}

template<volatile int N>
int volatile_int_nttp() {
	return N;
}

template<const long long N>
int const_wide_nttp() {
	return static_cast<int>(N);
}

template<int* const P>
int top_const_pointer_nttp() {
	return P == nullptr ? 1 : 0;
}

// A dependent non-type parameter declared on a type parameter keeps its pointer
// wrapper; the literal type is the substituted concrete pointee.
template<class T, T* P>
int dependent_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<class T, const T* P>
int dependent_const_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

// Multi-level pointer parameter types keep every pointee and inner-pointer cv;
// only the outermost pointer's top-level cv is dropped.
template<int* const* P>
int multi_const_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<const int** P>
int multi_pointee_const_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<volatile int* const* P>
int multi_volatile_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<int* const* const P>
int multi_outer_const_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<class T, T* const* P>
int dependent_multi_const_pointer_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<class T, const T** P>
int dependent_multi_pointee_const_nttp(int value) {
	return P == nullptr ? value : -1;
}

template<char16_t C>
int char16_nttp() {
	return static_cast<int>(C);
}

template<char32_t C>
int char32_nttp() {
	return static_cast<int>(C);
}

template<wchar_t C>
int wchar_nttp() {
	return static_cast<int>(C);
}

template<char8_t C>
int char8_nttp() {
	return static_cast<int>(C);
}

// 64-bit unsigned enumeration: the literal keeps the full unsigned bit pattern
// of the underlying type instead of a negative spelling.
enum BigEnum : unsigned long long {
	BigA = 0xFFFFFFFFFFFFFFFFull
};

template<BigEnum E>
int big_enum_nttp() {
	return 0;
}

template<auto V>
int big_auto_nttp(short value) {
	return static_cast<int>(V == BigA) + value;
}

// A dependent array bound on a pointer-to-array parameter resolves for the
// instantiated signature; the pattern's symbolic bound keeps the $hash symbol.
template<int N>
int dependent_array_bound(int (*value)[N]) {
	return value != nullptr ? N : 0;
}

// Shapes whose template-id has no ABI-publishable spelling: they must keep the
// legacy $hash symbol and still compile, link, and run.
template<double D>
int floating_nttp() {
	// The value is not read here: a floating non-type parameter used in an
	// expression trips a separate documented substitution gap, and this
	// regression only needs the instantiation symbol.
	return 0;
}

template<class... A, class... B>
int two_packs(A..., B...) {
	return static_cast<int>(sizeof...(A) + sizeof...(B));
}

template<class... Ts>
int pack_pointer(Ts*...) {
	return static_cast<int>(sizeof...(Ts));
}
}

namespace test_itanium_function_template_ids {
namespace nested {
struct Owner {
	int member;
};
int use_owner(Owner* value) {
	return value->member;
}
template<class T>
int nested_sink(T value) {
	return static_cast<int>(sizeof(T)) + value.member;
}
}
}

// Anonymous-namespace entities are translation-unit local: their template ids
// carry the `12_GLOBAL__N_1` component and local binding, both as an argument to
// a namespace-scope template and as the owner of the instantiated template.
namespace {
struct AnonymousOwner {
	int value;
};
struct AnonymousWideOwner {
	long long first;
	long long second;
	long long third;
};
template<class T>
int anonymous_nested_type_argument() {
	return static_cast<int>(sizeof(T));
}
}

int main() {
	using namespace test_itanium_function_template_ids;
	int failures = 0;
	failures += identity<int>(1) != 2;
	failures += pass_through<Widget>(Widget{2}).wide != 2;
	failures += integral_nttp<3>(4) != 7;
	failures += integral_nttp<-3>(4) != 1;
	failures += wide_nttp<18446744073709551615ULL>() != -1;
	failures += bool_nttp<true>() != 4;
	failures += enum_nttp<PlainA>() != 0;
	failures += enum_nttp<PlainNeg>() != 0;
	failures += typed_null_nttp<nullptr>(static_cast<short>(7)) != 7;
	failures += auto_nttp<5>(static_cast<short>(6)) != 11;
	failures += auto_nttp<(short)-2>(static_cast<short>(6)) != 4;
	failures += dependent_value_nttp<int, 9>(10) != 19;
	failures += mixed_type_value<short, 8>(9) != 17;
	failures += mixed_value_type<13, long>(14L) != 27;
	int value = 9;
	failures += pointer_arg<int>(nullptr, nullptr) != 1;
	failures += reference_arg<int>(value, value) != 9;
	Small small{3};
	failures += repeated_signature<Small>(small, small, nullptr) != static_cast<int>(sizeof(Small));
	failures += type_pack<int, long, char>(1, 2L, 'c') != 3;
	failures += type_pack<>(1) != 1;
	failures += value_pack<1, 2, 3>() != 3;
	failures += value_pack<>() != 0;
	failures += mixed_pack<int, long, char>(1, 2L, 'c') != 3;
	failures += auto_pack<nullptr, static_cast<short>(2), 3LL>() != 3;
	failures += auto_pack<>() != 0;
	failures += bool_pack<true, false>() != 2;
	failures += bool_pack<>() != 0;
	failures += nested_type_argument<Box<Box<Widget>>>() != static_cast<int>(sizeof(Box<Box<Widget>>));
	failures += nested_type_argument<const Widget*>() != static_cast<int>(sizeof(const Widget*));
	failures += const_int_nttp<4>(5) != 9;
	failures += volatile_int_nttp<6>() != 6;
	failures += const_wide_nttp<7LL>() != 7;
	failures += top_const_pointer_nttp<nullptr>() != 1;
	failures += dependent_pointer_nttp<int, nullptr>(8) != 8;
	failures += dependent_const_pointer_nttp<int, nullptr>(9) != 9;
	failures += multi_const_pointer_nttp<nullptr>(10) != 10;
	failures += multi_pointee_const_nttp<nullptr>(11) != 11;
	failures += multi_volatile_pointer_nttp<nullptr>(12) != 12;
	failures += multi_outer_const_pointer_nttp<nullptr>(13) != 13;
	failures += dependent_multi_const_pointer_nttp<int, nullptr>(14) != 14;
	failures += dependent_multi_pointee_const_nttp<int, nullptr>(15) != 15;
	failures += char16_nttp<u'a'>() != 97;
	failures += char32_nttp<U'b'>() != 98;
	failures += wchar_nttp<L'c'>() != 99;
	failures += char8_nttp<u8'd'>() != 100;
	failures += big_enum_nttp<BigA>() != 0;
	failures += big_auto_nttp<BigA>(static_cast<short>(10)) != 11;
	nested::Owner owner{11};
	failures += nested::nested_sink<nested::Owner>(owner) != static_cast<int>(sizeof(nested::Owner)) + 11;
	failures += test_itanium_function_template_ids::nested::use_owner(&owner) != 11;
	int array[3] = {1, 2, 3};
	int (*array_pointer)[3] = &array;
	failures += dependent_array_bound<3>(array_pointer) != 3;
	failures += dependent_array_bound<3>(nullptr) != 0;
	failures += floating_nttp<1.5>() != 0;
	failures += two_packs<int, char, long, short>(1, 'c', 2L, short{3}) != 4;
	failures += pack_pointer<int, long>(nullptr, nullptr) != 2;
	failures += nested_type_argument<int (*)[3]>() <= 0;
	struct Local {
		int value;
	};
	enum LocalEnum { LocalA = 3 };
	failures += nested_type_argument<Local>() != static_cast<int>(sizeof(Local));
	failures += nested_type_argument<LocalEnum>() != static_cast<int>(sizeof(LocalEnum));
	failures += nested_type_argument<AnonymousOwner>() != static_cast<int>(sizeof(AnonymousOwner));
	failures += nested_type_argument<AnonymousWideOwner>() != static_cast<int>(sizeof(AnonymousWideOwner));
	failures += anonymous_nested_type_argument<AnonymousOwner>() != static_cast<int>(sizeof(AnonymousOwner));
	return failures;
}
