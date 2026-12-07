#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for plain-class special members.
# FlashCpp must encode the canonical owner in default/copy constructors and in
# operator=, and keep both C1 and C2 variants for a class with virtual bases.
# The namespace-scope function taking a class-template specialization is a
# control: that spelling is already canonical and must not change.
# Clang emits extra base-object aliases that FlashCpp does not emit; the pinned
# names below are the symbols both toolchains define with identical bytes.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_plain_owner_special_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace specialowner {
struct Small {
	int value;
	Small();
	Small(const Small& other);
	Small& operator=(const Small& other);
};
Small::Small() : value(0) {}
Small::Small(const Small& other) : value(other.value) {}
Small& Small::operator=(const Small& other) {
	value = other.value;
	return *this;
}
struct VirtualDerived : virtual Small {
	long long extra;
	VirtualDerived();
};
VirtualDerived::VirtualDerived() : Small(), extra(0) {}
template<class T> struct Control { T value; };
long long control(Control<unsigned long long> value) { return static_cast<long long>(value.value); }
void use() {
	Small a;
	Small b(a);
	Small c;
	c = b;
	VirtualDerived d;
}
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN12specialowner14VirtualDerivedC1Ev
_ZN12specialowner14VirtualDerivedC2Ev
_ZN12specialowner3useEv
_ZN12specialowner5SmallaSERKS0_
_ZN12specialowner5SmallC1ERKS0_
_ZN12specialowner5SmallC1Ev
_ZN12specialowner7controlENS_7ControlIyEE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! comm -23 "$workdir/expected.sorted.txt" "$workdir/clang.txt" | diff -u /dev/null -; then
	echo "clang output drifted from the recorded plain-owner special-member corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp plain-owner special-member symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash symbol" >&2
	exit 1
fi

echo "Plain-owner special-member ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
