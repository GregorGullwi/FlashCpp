#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for member-owned primary class templates.
# FlashCpp and clang++ must emit the same defined _Z symbols, including nested
# owner chains and substitution back-references. No proprietary $hash spelling
# may reach a symbol. The namespace-scope Box functions are a migration control.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_member_owned_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace member_abi {
template<class T> struct Box { T value; };
template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		template<class V> struct Deep {
			template<class W> struct Deeper { W value; };
			V value;
		};
	};
};
template<class T> using Alias = Box<T>;
void narrow(typename Owner<long long>::template Inner<short>) {}
void wide(typename Owner<unsigned long long>::template Inner<long long>) {}
void deep(typename Owner<int>::template Inner<short>::template Deep<char>) {}
void very_deep(typename Owner<int>::template Inner<short>::template Deep<char>::template Deeper<long long>) {}
void alias(Alias<unsigned short>) {}
void control(Box<int>) {}
void repeated(typename Owner<int>::template Inner<short>, typename Owner<int>::template Inner<short>) {}
void differing(typename Owner<int>::template Inner<short>, typename Owner<int>::template Inner<long>) {}
void member_ptr(int (Owner<int>::template Inner<short>::*)(Box<unsigned int>)) {}
}
void global_control(member_abi::Box<int>, member_abi::Box<long>) {}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_Z14global_controlN10member_abi3BoxIiEENS0_IlEE
_ZN10member_abi10member_ptrEMNS_5OwnerIiE5InnerIsEEFiNS_3BoxIjEEE
_ZN10member_abi4deepENS_5OwnerIiE5InnerIsE4DeepIcEE
_ZN10member_abi9very_deepENS_5OwnerIiE5InnerIsE4DeepIcE6DeeperIxEE
_ZN10member_abi4wideENS_5OwnerIyE5InnerIxEE
_ZN10member_abi5aliasENS_3BoxItEE
_ZN10member_abi6narrowENS_5OwnerIxE5InnerIsEE
_ZN10member_abi7controlENS_3BoxIiEE
_ZN10member_abi8repeatedENS_5OwnerIiE5InnerIsEES3_
_ZN10member_abi9differingENS_5OwnerIiE5InnerIsEENS2_IlEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded member-owned ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp member-owned specialization symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Member-owned specialization ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
