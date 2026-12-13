#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for class-template specializations in
# function signatures. FlashCpp and clang++ must emit the same defined _Z
# symbols, no proprietary $hash name may reach a symbol, and the names are
# pinned against fixed clang spellings so shared drift cannot hide a change.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_abi_template_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace abi {
template<class T> struct Box { T value; };
template<class T, class U> struct Pair { T first; U second; };
template<class T> using Alias = Box<T>;
template<int N> struct Indexed { int value; };
template<unsigned long N> struct Count { int value; };
template<unsigned long long N> struct Converted { int value; };
template<int* P> struct Address { int value; };
int first_target;
int second_target;
struct Owner {
	char small;
	long long wide;
	int method(Box<short>);
};
void box_int(Box<int>) {}
void box_longlong(Box<long long>) {}
void pair_mixed(Pair<unsigned char, long>) {}
void nested_box(Box<Pair<char, double>>) {}
void alias_box(Alias<long>) {}
void member_box(int (Owner::*)(Box<unsigned int>)) {}
void repeated_box(Box<int>, Box<int>) {}
void differing_box(Box<int>, Box<long long>) {}
void box_ptr(Box<unsigned short>*) {}
void repeated_nested(Box<Pair<char, double>>, Box<Pair<char, double>>) {}
void deep_nested(Box<Box<Box<Box<Box<Box<int>>>>>>) {}
void indexed(Indexed<7>) {}
void negative(Indexed<-3>) {}
void count(Count<18446744073709551615UL>) {}
// A promoted int literal and an unsigned long long literal name one
// specialization; distinct pointer targets name distinct specializations.
void converted_literal(Converted<7ULL>) {}
void converted_promoted(Converted<7>) {}
void address_first(Address<&first_target>) {}
void address_second(Address<&second_target>) {}
}
void global_box(abi::Box<int>, abi::Box<long>) {}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_Z10global_boxN3abi3BoxIiEENS0_IlEE
_ZN3abi10member_boxEMNS_5OwnerEFiNS_3BoxIjEEE
_ZN3abi10nested_boxENS_3BoxINS_4PairIcdEEEE
_ZN3abi10pair_mixedENS_4PairIhlEE
_ZN3abi5countENS_5CountILm18446744073709551615EEE
_ZN3abi12box_longlongENS_3BoxIxEE
_ZN3abi12repeated_boxENS_3BoxIiEES1_
_ZN3abi11deep_nestedENS_3BoxINS0_INS0_INS0_INS0_INS0_IiEEEEEEEEEEEE
_ZN3abi13differing_boxENS_3BoxIiEENS0_IxEE
_ZN3abi15repeated_nestedENS_3BoxINS_4PairIcdEEEES3_
_ZN3abi7box_intENS_3BoxIiEE
_ZN3abi7box_ptrEPNS_3BoxItEE
_ZN3abi7indexedENS_7IndexedILi7EEE
_ZN3abi8negativeENS_7IndexedILin3EEE
_ZN3abi9alias_boxENS_3BoxIlEE
_ZN3abi13address_firstENS_7AddressIXadL_ZNS_12first_targetEEEEE
_ZN3abi14address_secondENS_7AddressIXadL_ZNS_13second_targetEEEEE
_ZN3abi17converted_literalENS_9ConvertedILy7EEE
_ZN3abi18converted_promotedENS_9ConvertedILy7EEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp template-specialization symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Itanium template-specialization ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
