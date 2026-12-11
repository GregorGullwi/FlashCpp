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
	return failures;
}
