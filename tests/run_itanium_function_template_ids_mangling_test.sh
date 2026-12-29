#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for free-function-template instantiation ids.
# FlashCpp and clang++ must emit the same defined _Z symbols for this source,
# the names are pinned against fixed clang spellings, and no proprietary $hash
# template symbol may reach the object file. The second half checks that the
# nullptr/typed-identity regression's free-function shapes are canonical, and
# that shapes with no ABI-publishable name still fall back to $hash instead of
# publishing a wrong or non-demanglable name. The template-template parameter
# section also checks forward/reversed declaration orders.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

# The pinned spellings are clang 18's. A different clang major version can change
# them, so fail with an explicit message instead of a mystifying name diff when
# the reference toolchain drifts.
if ! CXX_VERSION="$("$CXX" --version 2>&1 | head -n 1)"; then
	echo "cannot run the reference compiler '$CXX'" >&2
	exit 1
fi
if [ "$("$CXX" -dumpversion | cut -d. -f1)" != "18" ]; then
	echo "the Itanium template-id corpus is pinned to clang 18, found: $CXX_VERSION" >&2
	exit 1
fi

workdir="$(mktemp -d "${TMPDIR:-/tmp}/flashcpp_itanium_function_template_ids_XXXXXX")"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace abi {
struct Widget {
	long long wide;
};
struct Small {
	short narrow;
};
struct Owner {
	int member;
	int method(short);
};
enum PlainEnum : int {
	PlainA = 3,
	PlainNeg = -3
};
enum class ScopedEnum : long long {
	ScopedB = 5
};
template<class T>
struct Box {
	T value;
};

template<class T>
int type_one(T) { return 0; }
template<class T>
T type_same(T first, T) { return first; }
template<class T, class U>
int type_two(T, U) { return 0; }
template<class T>
int type_ptr(T*, T*) { return 0; }
template<class T>
int type_ref(T&, const T&) { return 0; }
template<class T>
int const_ptr_arg(const T*, T*) { return 0; }
template<class T>
int by_value(T, T) { return 0; }
template<class T>
int repeat_same(T, T, T*) { return 0; }
template<class T, class U>
int repeat_pair(T, U, T*, U*) { return 0; }

template<int N>
int nt_int(int) { return 0; }
template<unsigned N>
int nt_uint() { return 0; }
template<long long N>
int nt_ll() { return 0; }
template<unsigned long long N>
int nt_ull() { return 0; }
template<bool N>
int nt_bool() { return 0; }
template<char N>
int nt_char() { return 0; }
template<PlainEnum E>
int nt_enum() { return 0; }
template<ScopedEnum E>
int nt_scoped_enum() { return 0; }
template<decltype(nullptr) P>
int nt_nullptr(short) { return 0; }
template<const int* P>
int nt_const_ptr() { return 0; }
template<int Owner::*P>
int nt_member_object() { return 0; }
template<int (Owner::*P)(short)>
int nt_member_function() { return 0; }

template<auto V>
int auto_value(short) { return 0; }
template<class T, T V>
int dependent_value(T) { return 0; }
template<class T, int N>
int mixed_tv(T) { return 0; }
template<int N, class T>
int mixed_vt(T) { return 0; }

template<class... Ts>
int pack_types(Ts...) { return 0; }
template<int... Ns>
int pack_values() { return 0; }
template<class T, class... Ts>
int pack_after(T, Ts...) { return 0; }
template<auto... Vs>
int pack_auto() { return 0; }
template<bool... Bs>
int pack_bool() { return 0; }
template<class... Ts>
int pack_empty_types() { return 0; }
template<int... Ns>
int pack_empty_values() { return 0; }

template<class T>
int sink() { return 0; }
template<class T, class U>
int sink_two() { return 0; }

// Top-level cv on a non-type parameter type is ignored by [temp.param]/6, so
// the <expr-primary> literal type keeps only pointee cv.
enum BigEnum : unsigned long long {
	BigA = 0xFFFFFFFFFFFFFFFFull
};
template<BigEnum E>
int nt_big_enum() { return 0; }
template<const int N>
int nt_const_int(int) { return 0; }
template<volatile int N>
int nt_volatile_int() { return 0; }
template<const long long N>
int nt_const_ll() { return 0; }
template<int* const P>
int nt_top_const_ptr() { return 0; }

// A dependent non-type parameter declared on a type parameter keeps the pointer
// wrapper in its <template-param-decl> and substitutes the concrete pointee.
template<class T, T* P>
int dep_ptr(int) { return 0; }
template<class T, T** P>
int dep_ptr_ptr(int) { return 0; }
template<class T, const T* P>
int dep_const_ptr(int) { return 0; }
template<class T, T* const P>
int dep_top_const_ptr(int) { return 0; }
template<int* const* P>
int nt_multi_const_ptr() { return 0; }
template<const int** P>
int nt_multi_pointee_const() { return 0; }
template<volatile int* const* P>
int nt_multi_volatile() { return 0; }
template<int* const* const P>
int nt_multi_outer_const() { return 0; }
template<class T, T* const* P>
int dep_multi_const_ptr(int) { return 0; }
template<class T, const T** P>
int dep_multi_pointee_const(int) { return 0; }
template<class T>
int sig_multi_const(T* const* value) { return value != nullptr; }
template<class T>
int sig_multi_pointee_const(const T** value) { return value != nullptr; }
template<class T>
int sig_multi_volatile(volatile T* const* value) { return value != nullptr; }

template<char16_t C>
int nt_char16() { return 0; }
template<char32_t C>
int nt_char32() { return 0; }
template<wchar_t C>
int nt_wchar() { return 0; }
template<char8_t C>
int nt_char8() { return 0; }

// Template-template parameter arguments: namespace and alias primaries,
// qualified/top-level :: owners, template-owned multi-segment chains,
// mixed native widths, repeated arguments and substitution compression.
template<class T, class U>
struct Pair {
	T first;
	U second;
};
template<class T>
using BoxAlias = Box<T>;
template<class T>
struct TtpOwner {
	template<class U>
	using DirectAlias = Box<T>;
	template<class U>
	struct Inner {
		template<class V>
		using Alias = Box<V>;
	};
};

template<template<class> class TT>
int ttp_basic(short) { return 0; }
template<template<class> class TT, class T, class U>
int ttp_with_types(T, U) { return 0; }
template<class T, template<class> class TT, int N>
int ttp_mixed_vt(long long) { return 0; }
template<template<class> class TT, template<class> class TT2>
int ttp_two_params() { return 0; }
template<template<class> class TT, template<class> class TT2>
int two_same() { return 0; }
template<template<class> class... TTs>
int pack() { return 0; }
template<template<class, class> class TT, class T, class U>
int ttp_two_arity(short) { return 0; }
template<template<class> class... TTs>
int ttp_pack() { return 0; }
template<template<class> class TT, class U>
int ttp_reuse(U) { return 0; }

int ttp_use() {
	Widget widget{1};
	Small small{2};
	Box<int> box_int{3};
	int failures = 0;
	failures += ttp_basic<Box>(1);
	failures += ttp_basic<BoxAlias>(1);
	failures += ttp_basic<::abi::Box>(1);
	failures += ttp_basic<abi::Box>(1);
	failures += ttp_basic<TtpOwner<int>::DirectAlias>(1);
	failures += ttp_basic<TtpOwner<int>::Inner<char>::Alias>(1);
	failures += ttp_basic<TtpOwner<long long>::Inner<short>::Alias>(1);
	failures += ttp_basic<::abi::TtpOwner<short>::Inner<unsigned>::Alias>(1);
	failures += ttp_with_types<Box, int, long long>(1, 2LL);
	failures += ttp_with_types<BoxAlias, Small, Widget>(small, widget);
	failures += ttp_mixed_vt<unsigned short, Box, 7>(3LL);
	failures += ttp_mixed_vt<Widget, TtpOwner<int>::Inner<char>::Alias, 9>(4LL);
	failures += ttp_two_params<Box, BoxAlias>();
	failures += ttp_two_params<Box, Box>();
	failures += two_same<TtpOwner<int>::Inner<char>::Alias, TtpOwner<int>::Inner<char>::Alias>();
	failures += pack<TtpOwner<int>::Inner<char>::Alias, TtpOwner<int>::Inner<char>::Alias>();
	failures += ttp_two_arity<Pair, int, long long>(1);
	failures += ttp_pack<Box, BoxAlias, TtpOwner<int>::Inner<char>::Alias>();
	failures += ttp_reuse<Box, Box<int>>(box_int);
	return failures;
}
}

template<class T>
struct GlobalBox {
	T value;
};
template<template<class> class TT>
int global_ttp(long) { return 0; }

// Nested-namespace types exercise longest-prefix substitution: the symbol's own
// name already registered `abi::nested`, so the type back-references it once.
namespace abi {
namespace nested {
struct Owner {
	int member;
};
template<class T>
int nested_sink() { return 0; }
int nested_use(Owner* value) { return value->member; }
}
}

// Anonymous-namespace entities encode the empty name component as
// `12_GLOBAL__N_1` and their instantiations stay translation-unit local.
namespace {
struct AnonOwner {
	int value;
};
template<class T>
int anon_sink(T) { return 0; }
namespace inner {
struct AnonNested {
	long long first;
	long long second;
	long long third;
};
template<class T>
int anon_nested_sink(T) { return 0; }
}
int anon_use() {
	return anon_sink(AnonOwner{1}) + inner::anon_nested_sink(inner::AnonNested{1, 2, 3});
}
}

// A source namespace whose name merely contains the anonymous-namespace
// encoding must keep external binding.
namespace My12_GLOBAL__N_1 {
int lookalike_marker() { return 0; }
}

// Anonymous-namespace members are visible through the enclosing namespace, so a
// using-directive that names it reaches them.
namespace using_anon {
namespace {
struct UsesHidden {
	int value;
};
int uses_hidden_value = 3;
}
}
using namespace using_anon;
namespace using_outer {
using namespace using_anon;
UsesHidden uses_hidden;
}

int main() {
	using namespace abi;
	Widget widget{1};
	Small small{2};
	Box<int> box_int{3};
	Box<Widget> box_widget{{4}};
	int int_value = 5;
	int failures = 0;
	failures += type_one<int>(int_value);
	(void)type_same<Widget>(widget, widget);
	failures += type_two<int, long>(1, 2L);
	failures += type_ptr<int>(nullptr, nullptr);
	failures += type_ref<int>(int_value, int_value);
	failures += const_ptr_arg<Widget>(nullptr, &widget);
	failures += by_value<Small>(small, small);
	failures += repeat_same<int>(1, 2, nullptr);
	failures += repeat_same<Widget>(widget, widget, nullptr);
	failures += repeat_pair<int, Widget>(1, widget, nullptr, nullptr);
	failures += nt_int<4>(1);
	failures += nt_int<-4>(1);
	failures += nt_uint<2u>();
	failures += nt_ll<5LL>();
	failures += nt_ull<18446744073709551615ULL>();
	failures += nt_bool<true>();
	failures += nt_char<'a'>();
	failures += nt_enum<PlainA>();
	failures += nt_enum<PlainNeg>();
	failures += nt_scoped_enum<ScopedEnum::ScopedB>();
	failures += nt_nullptr<nullptr>(1);
	failures += nt_const_ptr<nullptr>();
	failures += nt_member_object<nullptr>();
	failures += nt_member_function<nullptr>();
	failures += auto_value<42>(1);
	failures += auto_value<nullptr>(1);
	failures += auto_value<true>(1);
	failures += auto_value<(short)-3>(1);
	failures += auto_value<PlainNeg>(1);
	failures += dependent_value<int, 9>(1);
	failures += mixed_tv<short, 8>(1);
	failures += mixed_vt<13, long>(1L);
	failures += pack_types<int, long, char>(1, 2L, 'c');
	failures += pack_types<>();
	failures += pack_values<1, 2, 3>();
	failures += pack_values<>();
	failures += pack_after<int, long, char>(1, 2L, 'c');
	failures += pack_auto<1, 2L, nullptr, true>();
	failures += pack_auto<>();
	failures += pack_bool<true, false>();
	failures += pack_bool<>();
	failures += pack_empty_types<>();
	failures += pack_empty_values<>();
	failures += sink<Widget>();
	failures += sink<const Widget>();
	failures += sink<Widget*>();
	failures += sink<Widget&>();
	failures += sink<Box<int>>();
	failures += sink<Box<Widget>>();
	failures += sink<Box<Box<Widget>>>();
	failures += sink_two<Box<int>, Box<Widget>>();
	failures += sink<int (*)(long)>();
	failures += sink<int (Owner::*)(short)>();
	failures += sink<int Owner::*>();
	failures += sink<PlainEnum>();
	failures += sink<const volatile Box<int>*>();
	failures += sink<int[3]>();
	failures += sink<int (&)[4]>();
	failures += sink<const int* const*>();
	failures += sink_two<int (*)(long), int (*)(long)>();
	failures += sink_two<int Owner::*, int Owner::*>();
	failures += nt_big_enum<BigA>();
	failures += auto_value<BigA>(1);
	failures += nt_const_int<4>(1);
	failures += nt_volatile_int<5>();
	failures += nt_const_ll<6LL>();
	failures += nt_top_const_ptr<nullptr>();
	failures += dep_ptr<int, nullptr>(1);
	failures += dep_ptr_ptr<int, nullptr>(1);
	failures += dep_const_ptr<int, nullptr>(1);
	failures += dep_top_const_ptr<int, nullptr>(1);
	failures += nt_multi_const_ptr<nullptr>();
	failures += nt_multi_pointee_const<nullptr>();
	failures += nt_multi_volatile<nullptr>();
	failures += nt_multi_outer_const<nullptr>();
	failures += dep_multi_const_ptr<int, nullptr>(1);
	failures += dep_multi_pointee_const<int, nullptr>(1);
	failures += sig_multi_const<int>(nullptr);
	failures += sig_multi_pointee_const<int>(nullptr);
	failures += sig_multi_volatile<int>(nullptr);
	failures += nt_char16<u'a'>();
	failures += nt_char32<U'b'>();
	failures += nt_wchar<L'c'>();
	failures += nt_char8<u8'd'>();
	failures += abi::nested::nested_sink<abi::nested::Owner>();
	failures += abi::nested::nested_use(nullptr);
	failures += anon_use();
	failures += My12_GLOBAL__N_1::lookalike_marker();
	failures += UsesHidden{2}.value != 2;
	failures += uses_hidden_value != 3;
	failures += using_outer::uses_hidden.value;
	failures += abi::ttp_use();
	failures += global_ttp<GlobalBox>(1L);
	failures += global_ttp<::GlobalBox>(1L);
	failures += global_ttp<abi::Box>(1L);
	(void)box_int;
	(void)box_widget;
	return failures;
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN3abi10auto_valueITnDaLb1EEEis
_ZN3abi10auto_valueITnDaLDn0EEEis
_ZN3abi10auto_valueITnDaLi42EEEis
_ZN3abi10auto_valueITnDaLNS_7BigEnumE18446744073709551615EEEis
_ZN3abi10auto_valueITnDaLNS_9PlainEnumEn3EEEis
_ZN3abi10auto_valueITnDaLsn3EEEis
_ZN3abi10nt_nullptrILDn0EEEis
_ZN3abi10pack_afterIiJlcEEEiT_DpT0_
_ZN3abi10pack_typesIJEEEiDpT_
_ZN3abi10pack_typesIJilcEEEiDpT_
_ZN3abi11dep_ptr_ptrIiTnPPT_LPPi0EEEii
_ZN3abi11nt_big_enumILNS_7BigEnumE18446744073709551615EEEiv
_ZN3abi11nt_const_llILx6EEEiv
_ZN3abi11pack_valuesIJLi1ELi2ELi3EEEEiv
_ZN3abi11pack_valuesITpTniJEEEiv
_ZN3abi11repeat_pairIiNS_6WidgetEEEiT_T0_PS2_PS3_
_ZN3abi11repeat_sameIiEEiT_S1_PS1_
_ZN3abi11repeat_sameINS_6WidgetEEEiT_S2_PS2_
_ZN3abi12nt_const_intILi4EEEii
_ZN3abi12nt_const_ptrILPKi0EEEiv
_ZN3abi12ttp_mixed_vtINS_6WidgetENS_8TtpOwnerIiE5InnerIcE5AliasELi9EEEix
_ZN3abi12ttp_mixed_vtItNS_3BoxELi7EEEix
_ZN3abi13const_ptr_argINS_6WidgetEEEiPKT_PS2_
_ZN3abi13dep_const_ptrIiTnPKT_LPKi0EEEii
_ZN3abi13ttp_two_arityINS_4PairEixEEis
_ZN3abi14nt_scoped_enumILNS_10ScopedEnumE5EEEiv
_ZN3abi14ttp_two_paramsINS_3BoxENS_8BoxAliasEEEiv
_ZN3abi14ttp_two_paramsINS_3BoxES1_EEiv
_ZN3abi14ttp_with_typesINS_3BoxEixEEiT0_T1_
_ZN3abi14ttp_with_typesINS_8BoxAliasENS_5SmallENS_6WidgetEEEiT0_T1_
_ZN3abi15dependent_valueIiTnT_Li9EEEiS1_
_ZN3abi15nt_volatile_intILi5EEEiv
_ZN3abi15sig_multi_constIiEEiPKPT_
_ZN3abi16nt_member_objectILMNS_5OwnerEi0EEEiv
_ZN3abi16nt_top_const_ptrILPi0EEEiv
_ZN3abi16pack_empty_typesIJEEEiv
_ZN3abi17dep_top_const_ptrIiTnPT_LPi0EEEii
_ZN3abi17nt_multi_volatileILPKPVi0EEEiv
_ZN3abi17pack_empty_valuesITpTniJEEEiv
_ZN3abi18nt_member_functionILMNS_5OwnerEFisE0EEEiv
_ZN3abi18nt_multi_const_ptrILPKPi0EEEiv
_ZN3abi18sig_multi_volatileIiEEiPKPVT_
_ZN3abi19dep_multi_const_ptrIiTnPKPT_LPKPi0EEEii
_ZN3abi20nt_multi_outer_constILPKPi0EEEiv
_ZN3abi22nt_multi_pointee_constILPPKi0EEEiv
_ZN3abi23dep_multi_pointee_constIiTnPPKT_LPPKi0EEEii
_ZN3abi23sig_multi_pointee_constIiEEiPPKT_
_ZN3abi4sinkIA3_iEEiv
_ZN3abi4sinkIKNS_6WidgetEEEiv
_ZN3abi4sinkIMNS_5OwnerEFisEEEiv
_ZN3abi4sinkIMNS_5OwnerEiEEiv
_ZN3abi4sinkINS_3BoxIiEEEEiv
_ZN3abi4sinkINS_3BoxINS_6WidgetEEEEEiv
_ZN3abi4sinkINS_3BoxINS1_INS_6WidgetEEEEEEEiv
_ZN3abi4sinkINS_6WidgetEEEiv
_ZN3abi4sinkINS_9PlainEnumEEEiv
_ZN3abi4sinkIPFilEEEiv
_ZN3abi4sinkIPKPKiEEiv
_ZN3abi4sinkIPNS_6WidgetEEEiv
_ZN3abi4sinkIPVKNS_3BoxIiEEEEiv
_ZN3abi4sinkIRA4_iEEiv
_ZN3abi4sinkIRNS_6WidgetEEEiv
_ZN3abi5nt_llILx5EEEiv
_ZN3abi6nested10nested_useEPNS0_5OwnerE
_ZN3abi6nested11nested_sinkINS0_5OwnerEEEiv
_ZN3abi6nt_intILi4EEEii
_ZN3abi6nt_intILin4EEEii
_ZN3abi6nt_ullILy18446744073709551615EEEiv
_ZN3abi7dep_ptrIiTnPT_LPi0EEEii
_ZN3abi7nt_boolILb1EEEiv
_ZN3abi7nt_charILc97EEEiv
_ZN3abi7nt_enumILNS_9PlainEnumE3EEEiv
_ZN3abi7nt_enumILNS_9PlainEnumEn3EEEiv
_ZN3abi7nt_uintILj2EEEiv
_ZN3abi7ttp_useEv
_ZN3abi4packIJNS_8TtpOwnerIiE5InnerIcE5AliasES5_EEEiv
_ZN3abi8by_valueINS_5SmallEEEiT_S2_
_ZN3abi8mixed_tvIsLi8EEEiT_
_ZN3abi8mixed_vtILi13ElEEiT0_
_ZN3abi8nt_char8ILDu100EEEiv
_ZN3abi8nt_wcharILw99EEEiv
_ZN3abi8sink_twoIMNS_5OwnerEiS2_EEiv
_ZN3abi8sink_twoINS_3BoxIiEENS1_INS_6WidgetEEEEEiv
_ZN3abi8sink_twoIPFilES2_EEiv
_ZN3abi8two_sameINS_8TtpOwnerIiE5InnerIcE5AliasES5_EEiv
_ZN3abi8ttp_packIJNS_3BoxENS_8BoxAliasENS_8TtpOwnerIiE5InnerIcE5AliasEEEEiv
_ZN3abi8type_oneIiEEiT_
_ZN3abi8type_ptrIiEEiPT_S2_
_ZN3abi8type_refIiEEiRT_RKS1_
_ZN3abi8type_twoIilEEiT_T0_
_ZN3abi9nt_char16ILDs97EEEiv
_ZN3abi9nt_char32ILDi98EEEiv
_ZN3abi9pack_autoITpTnDaJEEEiv
_ZN3abi9pack_autoITpTnDaJLi1ELl2ELDn0ELb1EEEEiv
_ZN3abi9pack_boolIJLb1ELb0EEEEiv
_ZN3abi9pack_boolITpTnbJEEEiv
_ZN3abi9ttp_basicINS_3BoxEEEis
_ZN3abi9ttp_basicINS_8BoxAliasEEEis
_ZN3abi9ttp_basicINS_8TtpOwnerIiE11DirectAliasEEEis
_ZN3abi9ttp_basicINS_8TtpOwnerIiE5InnerIcE5AliasEEEis
_ZN3abi9ttp_basicINS_8TtpOwnerIsE5InnerIjE5AliasEEEis
_ZN3abi9ttp_basicINS_8TtpOwnerIxE5InnerIsE5AliasEEEis
_ZN3abi9ttp_reuseINS_3BoxENS1_IiEEEEiT0_
_ZN3abi9type_sameINS_6WidgetEEET_S2_S2_
EOF

# Pinned names outside the `abi` filter: global-namespace template-template
# instantiations, plus a source namespace whose spelling contains the
# anonymous-namespace encoding while keeping external binding.
cat > "$workdir/expected_extra.txt" <<'EOF'
_Z10global_ttpI9GlobalBoxEil
_Z10global_ttpIN3abi3BoxEEil
_ZN16My12_GLOBAL__N_116lookalike_markerEv
EOF

cat > "$workdir/null_expected.txt" <<'EOF'
_ZN31test_msvc_function_template_ids15mixed_null_packITpTnDaJEEEiv
_ZN31test_msvc_function_template_ids15mixed_null_packITpTnDaJLDn0ELs2ELx3ELDn0EEEEiv
_ZN31test_msvc_function_template_ids18auto_null_argumentITnDaLDn0EEEis
_ZN31test_msvc_function_template_ids19typed_null_argumentILDn0EEEis
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_ZN3abi/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_ZN3abi/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded function-template ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp function-template symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash function-template symbol" >&2
	exit 1
fi
# Every expected id is a defined _Z symbol, so the filtered comparison above can
# only miss one if a malformed name escaped the pattern; the total count keeps a
# vanished symbol from passing silently.
sort -u "$workdir/expected_extra.txt" > "$workdir/expected_extra.sorted.txt"
cat "$workdir/expected.sorted.txt" "$workdir/expected_extra.sorted.txt" | sort -u > "$workdir/expected_all.sorted.txt"
expected_count="$(wc -l < "$workdir/expected_all.sorted.txt")"
for variant in flash clang; do
	nm -g --defined-only "$workdir/$variant.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/$variant.all.txt"
	total_count="$(wc -l < "$workdir/$variant.all.txt")"
	if [ "$total_count" -ne "$expected_count" ]; then
		echo "$variant defined $total_count mangled symbols, expected $expected_count" >&2
		exit 1
	fi
	if ! diff -u "$workdir/expected_all.sorted.txt" "$workdir/$variant.all.txt"; then
		echo "$variant defined mangled symbols outside the pinned corpus" >&2
		exit 1
	fi
done

# Anonymous-namespace instantiations have no external name: each translation
# unit owns one entity, so the symbol must be local and carry the
# `12_GLOBAL__N_1` component. Compare those local names against clang and reject
# any global symbol that claims to be translation-unit local.
for variant in flash clang; do
	nm --defined-only "$workdir/$variant.o" | awk '$2 ~ /^[tw]$/ && $3 ~ /^_Z/ && $3 ~ /12_GLOBAL__N_1/ {print $3}' | sort -u > "$workdir/$variant.anon.txt"
done
if ! diff -u "$workdir/flash.anon.txt" "$workdir/clang.anon.txt"; then
	echo "FlashCpp anonymous-namespace template ids differ from clang" >&2
	exit 1
fi
if [ ! -s "$workdir/flash.anon.txt" ]; then
	echo "the anonymous-namespace instantiations are missing" >&2
	exit 1
fi
# Every name clang keeps translation-unit local must not be externally bound.
comm -12 "$workdir/flash.anon.txt" "$workdir/flash.all.txt" > "$workdir/flash.anon_global.txt"
if [ -s "$workdir/flash.anon_global.txt" ]; then
	echo "FlashCpp emitted a translation-unit-local name with global binding" >&2
	exit 1
fi
# The lookalike namespace name contains the anonymous-namespace encoding but is
# an ordinary source namespace, so its function must stay externally visible.
if ! grep -q '_ZN16My12_GLOBAL__N_116lookalike_markerEv' "$workdir/flash.all.txt"; then
	echo "a namespace whose name contains the anonymous-namespace encoding became local" >&2
	exit 1
fi

# Reversed declaration/use order: function templates and their call site are
# published before the primary templates they name (forward-declared here and
# defined below), including same-named primaries in separate namespaces.
cat > "$workdir/ttp_reversed.cpp" <<'EOF'
namespace ttp_alt {
template<class T>
struct LaterBox {
	T value;
};
}

template<class T>
struct RevGlobalBox;

namespace ttp_rev {
template<class T>
struct LaterBox;
template<class T>
using LaterAlias = LaterBox<T>;

template<template<class> class TT>
int rev_basic(long long) { return 0; }
template<template<class> class TT, class T, class U>
int rev_mixed(U) { return 0; }
template<template<class> class TT>
int rev_qualified(short) { return 0; }

int rev_use() {
	int failures = 0;
	failures += rev_basic<LaterBox>(1LL);
	failures += rev_basic<LaterAlias>(1LL);
	failures += rev_basic<ttp_alt::LaterBox>(1LL);
	failures += rev_basic<::ttp_rev::LaterBox>(1LL);
	failures += rev_basic<::RevGlobalBox>(1LL);
	failures += rev_mixed<LaterAlias, short, long long>(2LL);
	failures += rev_mixed<ttp_alt::LaterBox, char, unsigned long long>(3LL);
	failures += rev_qualified<::ttp_alt::LaterBox>(1);
	return failures;
}

template<class T>
struct LaterBox {
	T value;
};
template<class T>
struct LaterOwner {
	template<class U>
	struct Inner {
		template<class V>
		using Alias = LaterBox<V>;
	};
};

int rev_use_owned() {
	return rev_basic<LaterOwner<int>::Inner<char>::Alias>(1LL);
}
}

template<class T>
struct RevGlobalBox {
	T value;
};

int main() {
	return ttp_rev::rev_use() + ttp_rev::rev_use_owned();
}
EOF
cat > "$workdir/ttp_reversed_expected.txt" <<'EOF'
_ZN7ttp_rev13rev_qualifiedIN7ttp_alt8LaterBoxEEEis
_ZN7ttp_rev13rev_use_ownedEv
_ZN7ttp_rev7rev_useEv
_ZN7ttp_rev9rev_basicI12RevGlobalBoxEEix
_ZN7ttp_rev9rev_basicIN7ttp_alt8LaterBoxEEEix
_ZN7ttp_rev9rev_basicINS_10LaterAliasEEEix
_ZN7ttp_rev9rev_basicINS_10LaterOwnerIiE5InnerIcE5AliasEEEix
_ZN7ttp_rev9rev_basicINS_8LaterBoxEEEix
_ZN7ttp_rev9rev_mixedIN7ttp_alt8LaterBoxEcyEEiT1_
_ZN7ttp_rev9rev_mixedINS_10LaterAliasEsxEEiT1_
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/ttp_reversed.cpp" -o "$workdir/ttp_reversed_flash.o"
"$CXX" -std=c++20 -c "$workdir/ttp_reversed.cpp" -o "$workdir/ttp_reversed_clang.o"
for variant in flash clang; do
	nm -g --defined-only "$workdir/ttp_reversed_$variant.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/ttp_reversed_$variant.txt"
done
sort -u "$workdir/ttp_reversed_expected.txt" > "$workdir/ttp_reversed_expected.sorted.txt"
if ! diff -u "$workdir/ttp_reversed_expected.sorted.txt" "$workdir/ttp_reversed_clang.txt"; then
	echo "clang reversed-order template-template argument names drifted" >&2
	exit 1
fi
if ! diff -u "$workdir/ttp_reversed_expected.sorted.txt" "$workdir/ttp_reversed_flash.txt"; then
	echo "FlashCpp reversed-order template-template argument names differ from clang" >&2
	exit 1
fi
if grep -q '\$' "$workdir/ttp_reversed_flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash reversed-order template symbol" >&2
	exit 1
fi

# Shapes with no ABI-publishable spelling must keep the legacy $hash symbol.
# A canonical `_ZN2fc...` name for any of them means a synthetic local or
# anonymous type, an ambiguous pointer-to-array type-id, an unrepresentable
# dependent bound, an unencoded dependent signature, or an empty template-
# template pack reached the encoder and published a wrong name.
cat > "$workdir/fallback.cpp" <<'EOF'
namespace fc {
template<class T>
int sink() { return 0; }
typedef struct {
	int x;
} AnonStruct;
template<int N>
int dep_array(int (*)[N]) { return 0; }
template<double D>
int floating() { return 0; }
template<class... A, class... B>
int two_packs(A..., B...) { return 0; }
template<class... Ts>
int pack_ptr(Ts*...) { return 0; }
template<class T>
struct Box { T value; };
template<template<class> class TT>
int ttp_sig(TT<int>*) { return 0; }
template<template<class> class... TTs>
int ttp_empty_pack() { return 0; }
template<template<class> class... TTs>
int ttp_pack_sig(TTs<int>...) { return 0; }
}

int main() {
	struct Local {
		int x;
	};
	enum LocalEnum { LocalA = 1 };
	int array[2] = {1, 2};
	int (*pointer)[2] = &array;
	int failures = 0;
	failures += fc::sink<fc::AnonStruct>();
	failures += fc::sink<Local>();
	failures += fc::sink<LocalEnum>();
	failures += fc::sink<int (*)[3]>();
	failures += fc::dep_array<2>(pointer);
	failures += fc::floating<1.5>();
	failures += fc::two_packs<int, char, long, short>(1, 'c', 2L, short{3});
	failures += fc::pack_ptr<int, long>(nullptr, nullptr);
	failures += fc::ttp_sig<fc::Box>(nullptr);
	failures += fc::ttp_empty_pack<>();
	failures += fc::ttp_pack_sig<fc::Box, fc::Box>(fc::Box<int>{1}, fc::Box<int>{2});
	return failures;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/fallback.cpp" -o "$workdir/fallback.o"
nm -g --defined-only "$workdir/fallback.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/fallback.txt"
if grep -qE '__anonymous_|\$local\$' "$workdir/fallback.txt"; then
	echo "FlashCpp published a synthetic or local nominal name in a template id" >&2
	exit 1
fi
for shape in sink dep_array floating two_packs pack_ptr ttp_sig ttp_empty_pack ttp_pack_sig; do
	if ! grep -qE "_ZN2fc[0-9]+$shape" "$workdir/fallback.txt"; then
		echo "missing the $shape fallback instantiation" >&2
		exit 1
	fi
	if grep -E "_ZN2fc[0-9]+$shape" "$workdir/fallback.txt" | grep -vq '\$'; then
		echo "FlashCpp published an ABI name for unsupported shape $shape" >&2
		exit 1
	fi
done

# The nullptr/typed-identity regression mixes instantiation syntaxes; only its
# free-function shapes are in this slice, so compare those names directly.
"$FLASHCPP" --log-level=1 -std=c++20 -c "$REPO_ROOT/tests/test_nullptr_nttp_typed_identity_ret0.cpp" -o "$workdir/null_flash.o"
"$CXX" -std=c++20 -c "$REPO_ROOT/tests/test_nullptr_nttp_typed_identity_ret0.cpp" -o "$workdir/null_clang.o"
null_filter='auto_null_argument|typed_null_argument|mixed_null_pack'
nm -g --defined-only "$workdir/null_flash.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_Z/ {print $3}' | grep -E "$null_filter" | sort -u > "$workdir/null_flash.txt"
nm -g --defined-only "$workdir/null_clang.o" | awk '$2 ~ /^[TW]$/ && $3 ~ /^_Z/ {print $3}' | grep -E "$null_filter" | sort -u > "$workdir/null_clang.txt"
sort -u "$workdir/null_expected.txt" > "$workdir/null_expected.sorted.txt"

if ! diff -u "$workdir/null_expected.sorted.txt" "$workdir/null_clang.txt"; then
	echo "clang nullptr/typed-identity free-function names drifted" >&2
	exit 1
fi
if ! diff -u "$workdir/null_expected.sorted.txt" "$workdir/null_flash.txt"; then
	echo "FlashCpp nullptr/typed-identity free-function names are not canonical" >&2
	exit 1
fi

echo "Itanium function-template ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols, $(wc -l < "$workdir/ttp_reversed_expected.sorted.txt") reversed-order symbols"
echo "and 4 nullptr/typed-identity names match clang; unsupported shapes keep \$hash"
