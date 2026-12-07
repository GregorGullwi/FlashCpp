#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for direct uses that follow a deferred
# member-owned alias. A direct nested class or member-pointer parameter must
# mangle from the alias's published canonical target, not from a recomposed
# partial owner chain. FlashCpp and clang++ must emit the same defined _Z
# symbols, including mixed native widths and substitution back-references. No
# proprietary $hash spelling may reach a symbol. The simple direct uses are
# controls for the already-working alias-before-direct path.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_alias_direct_owner_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace alias_direct_abi {
template<class T> struct Box { T value; };
template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		template<class V> struct Deep { V value; };
	};
};
template<class T> using Early = typename Owner<int>::template Inner<T>;
template<class T> using EarlyDeep = typename Early<short>::template Deep<T>;
void alias_simple(Early<short>) {}
void control_simple(typename Owner<int>::template Inner<short>) {}
void alias_deep(EarlyDeep<char>) {}
void direct_deep(typename Owner<int>::template Inner<short>::template Deep<char>) {}
void direct_memptr(int Owner<int>::Inner<short>::*) {}
void wide(Early<unsigned long long>) {}
void direct_wide(typename Owner<int>::template Inner<unsigned long long>) {}
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN16alias_direct_abi10alias_deepENS_5OwnerIiE5InnerIsE4DeepIcEE
_ZN16alias_direct_abi11direct_deepENS_5OwnerIiE5InnerIsE4DeepIcEE
_ZN16alias_direct_abi11direct_wideENS_5OwnerIiE5InnerIyEE
_ZN16alias_direct_abi12alias_simpleENS_5OwnerIiE5InnerIsEE
_ZN16alias_direct_abi13direct_memptrEMNS_5OwnerIiE5InnerIsEEi
_ZN16alias_direct_abi14control_simpleENS_5OwnerIiE5InnerIsEE
_ZN16alias_direct_abi4wideENS_5OwnerIiE5InnerIyEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded direct-owner ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp direct-owner symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Direct-owner canonical-target ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
