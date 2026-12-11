#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for free-function-template instantiation ids.
# FlashCpp and clang++ must emit the same defined _Z symbols for this source,
# the names are pinned against fixed clang spellings, and no proprietary $hash
# template symbol may reach the object file. The second half checks that the
# nullptr/typed-identity regression's free-function shapes are canonical.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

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
	(void)box_int;
	(void)box_widget;
	return failures;
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN3abi10auto_valueITnDaLb1EEEis
_ZN3abi10auto_valueITnDaLDn0EEEis
_ZN3abi10auto_valueITnDaLi42EEEis
_ZN3abi10auto_valueITnDaLNS_9PlainEnumEn3EEEis
_ZN3abi10auto_valueITnDaLsn3EEEis
_ZN3abi10nt_nullptrILDn0EEEis
_ZN3abi10pack_afterIiJlcEEEiT_DpT0_
_ZN3abi10pack_typesIJEEEiDpT_
_ZN3abi10pack_typesIJilcEEEiDpT_
_ZN3abi11pack_valuesIJLi1ELi2ELi3EEEEiv
_ZN3abi11pack_valuesITpTniJEEEiv
_ZN3abi11repeat_pairIiNS_6WidgetEEEiT_T0_PS2_PS3_
_ZN3abi11repeat_sameIiEEiT_S1_PS1_
_ZN3abi11repeat_sameINS_6WidgetEEEiT_S2_PS2_
_ZN3abi12nt_const_ptrILPKi0EEEiv
_ZN3abi13const_ptr_argINS_6WidgetEEEiPKT_PS2_
_ZN3abi14nt_scoped_enumILNS_10ScopedEnumE5EEEiv
_ZN3abi15dependent_valueIiTnT_Li9EEEiS1_
_ZN3abi16nt_member_objectILMNS_5OwnerEi0EEEiv
_ZN3abi16pack_empty_typesIJEEEiv
_ZN3abi17pack_empty_valuesITpTniJEEEiv
_ZN3abi18nt_member_functionILMNS_5OwnerEFisE0EEEiv
_ZN3abi4sinkIKNS_6WidgetEEEiv
_ZN3abi4sinkINS_3BoxIiEEEEiv
_ZN3abi4sinkINS_3BoxINS1_INS_6WidgetEEEEEEEiv
_ZN3abi4sinkINS_3BoxINS_6WidgetEEEEEiv
_ZN3abi4sinkINS_6WidgetEEEiv
_ZN3abi4sinkIPNS_6WidgetEEEiv
_ZN3abi4sinkIRNS_6WidgetEEEiv
_ZN3abi5nt_llILx5EEEiv
_ZN3abi6nt_intILi4EEEii
_ZN3abi6nt_intILin4EEEii
_ZN3abi6nt_ullILy18446744073709551615EEEiv
_ZN3abi7nt_boolILb1EEEiv
_ZN3abi7nt_charILc97EEEiv
_ZN3abi7nt_enumILNS_9PlainEnumE3EEEiv
_ZN3abi7nt_enumILNS_9PlainEnumEn3EEEiv
_ZN3abi7nt_uintILj2EEEiv
_ZN3abi8by_valueINS_5SmallEEEiT_S2_
_ZN3abi8mixed_tvIsLi8EEEiT_
_ZN3abi8mixed_vtILi13ElEEiT0_
_ZN3abi8sink_twoINS_3BoxIiEENS1_INS_6WidgetEEEEEiv
_ZN3abi8type_oneIiEEiT_
_ZN3abi8type_ptrIiEEiPT_S2_
_ZN3abi8type_refIiEEiRT_RKS1_
_ZN3abi8type_twoIilEEiT_T0_
_ZN3abi9pack_autoITpTnDaJEEEiv
_ZN3abi9pack_autoITpTnDaJLi1ELl2ELDn0ELb1EEEEiv
_ZN3abi9pack_boolIJLb1ELb0EEEEiv
_ZN3abi9pack_boolITpTnbJEEEiv
_ZN3abi9type_sameINS_6WidgetEEET_S2_S2_
_ZN3abi4sinkIA3_iEEiv
_ZN3abi4sinkIMNS_5OwnerEFisEEEiv
_ZN3abi4sinkIMNS_5OwnerEiEEiv
_ZN3abi4sinkINS_9PlainEnumEEEiv
_ZN3abi4sinkIPFilEEEiv
_ZN3abi4sinkIPKPKiEEiv
_ZN3abi4sinkIPVKNS_3BoxIiEEEEiv
_ZN3abi4sinkIRA4_iEEiv
_ZN3abi8sink_twoIMNS_5OwnerEiS2_EEiv
_ZN3abi8sink_twoIPFilES2_EEiv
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

echo "Itanium function-template ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols and 4 nullptr/typed-identity names match clang"
