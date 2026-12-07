#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for deferred aliases to member-owned
# specializations that are declared before the corresponding direct use.
# FlashCpp and clang++ must emit the same defined _Z symbols, including nested
# aliases, mixed native widths, and substitution back-references. No proprietary
# $hash spelling may reach a symbol. The direct functions are the control.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_deferred_alias_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace deferred_alias_abi {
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
template<class T> using Nested = typename Early<short>::template Deep<T>;
void early(Early<short>) {}
void direct(typename Owner<int>::template Inner<short>) {}
void wide(Early<unsigned long long>) {}
void direct_wide(typename Owner<int>::template Inner<unsigned long long>) {}
void nested(Nested<unsigned long long>) {}
}
void global_control(deferred_alias_abi::Box<int>, deferred_alias_abi::Owner<int>::Inner<short>) {}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_Z14global_controlN18deferred_alias_abi3BoxIiEENS_5OwnerIiE5InnerIsEE
_ZN18deferred_alias_abi11direct_wideENS_5OwnerIiE5InnerIyEE
_ZN18deferred_alias_abi4wideENS_5OwnerIiE5InnerIyEE
_ZN18deferred_alias_abi5earlyENS_5OwnerIiE5InnerIsEE
_ZN18deferred_alias_abi6directENS_5OwnerIiE5InnerIsEE
_ZN18deferred_alias_abi6nestedENS_5OwnerIiE5InnerIsE4DeepIyEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded deferred-alias ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp deferred-alias symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Deferred-alias canonical-target ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
