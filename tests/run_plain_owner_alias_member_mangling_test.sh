#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for plain-class member owners and aliases
# that resolve to member-owned specializations. FlashCpp and clang++ must emit
# the same defined _Z symbols, including nested members, repeated owner
# prefixes, member-pointer owners, and substitution back-references. No
# proprietary $hash spelling may reach a symbol. The Owner functions are a
# control for already-working member-owned primaries.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_plain_owner_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace plain_alias {
struct Plain {
	template<class T> struct Inner {
		T value;
		template<class U> struct Deep { U value; };
	};
};

template<class T> struct Owner {
	short small;
	T wide;
	template<class U> struct Inner {
		U value;
		template<class V> struct Deep { V value; };
	};
};

void owner_control(typename Owner<int>::template Inner<short>) {}
void owner_deep(typename Owner<int>::template Inner<short>::template Deep<char>) {}
template<class T> using MemberAlias = typename Owner<int>::template Inner<T>;
template<class T> using PlainAlias = typename Plain::template Inner<T>;
template<class T> using DeepAlias = typename Owner<long long>::template Inner<short>::template Deep<T>;
void plain_value(typename Plain::template Inner<short>) {}
void plain_wide(typename Plain::template Inner<long long>, typename Plain::template Inner<char>) {}
void plain_deep(typename Plain::template Inner<unsigned short>::template Deep<unsigned long long>) {}
void plain_repeated(typename Plain::template Inner<short>, typename Plain::template Inner<short>) {}
void plain_ptr(int (Plain::Inner<short>::*)(Plain::Inner<long long>)) {}
void via_member_alias(MemberAlias<unsigned short>) {}
void via_plain_alias(PlainAlias<unsigned short>) {}
void via_deep_alias(DeepAlias<char>) {}
}
void global_control(plain_alias::Plain::Inner<int>, plain_alias::Owner<int>::Inner<short>) {}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_Z14global_controlN11plain_alias5Plain5InnerIiEENS_5OwnerIiE5InnerIsEE
_ZN11plain_alias10owner_deepENS_5OwnerIiE5InnerIsE4DeepIcEE
_ZN11plain_alias10plain_deepENS_5Plain5InnerItE4DeepIyEE
_ZN11plain_alias10plain_wideENS_5Plain5InnerIxEENS1_IcEE
_ZN11plain_alias11plain_valueENS_5Plain5InnerIsEE
_ZN11plain_alias13owner_controlENS_5OwnerIiE5InnerIsEE
_ZN11plain_alias14plain_repeatedENS_5Plain5InnerIsEES2_
_ZN11plain_alias14via_deep_aliasENS_5OwnerIxE5InnerIsE4DeepIcEE
_ZN11plain_alias15via_plain_aliasENS_5Plain5InnerItEE
_ZN11plain_alias16via_member_aliasENS_5OwnerIiE5InnerItEE
_ZN11plain_alias9plain_ptrEMNS_5Plain5InnerIsEEFiNS1_IxEEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
readelf -Ws "$workdir/flash.o" | awk '$4 == "FUNC" && $5 == "GLOBAL" && $8 ~ /^_Z/ {print $8}' | sort -u > "$workdir/flash_readelf.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded plain-owner/alias ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp plain-owner/alias symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if ! diff -u "$workdir/flash.txt" "$workdir/flash_readelf.txt"; then
	echo "readelf and nm disagree on the FlashCpp plain-owner/alias symbols" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Plain-owner and member-alias ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
