#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for class-template constructor owners.
# FlashCpp must encode each owner from its published canonical TemplateDeclId
# and argument TypeIds, including the C1/C2 variants, nested member-owned
# classes, and mixed-width constructor parameters. Both the definitions and
# the call relocations must use those names; no $hash spelling may reach them.
# The plain class and the repeated Box<int> parameter pair are controls whose
# canonical encodings must not change.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_itanium_ctor_ownerXXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace itanium_ctor_owner_identity_corpus {
struct Plain {
	unsigned short small;
	long long wide;
	Plain();
	Plain(const Plain& other);
};
Plain::Plain() : small(0), wide(0) {}
Plain::Plain(const Plain& other) : small(other.small), wide(other.wide) {}

template<class T> struct Box {
	T value;
	Box();
	Box(T input, unsigned short extra, long long big, char tiny);
};
template<class T> Box<T>::Box() : value() {}
template<class T> Box<T>::Box(T input, unsigned short extra, long long big, char tiny)
	: value(static_cast<T>(input + extra + big + tiny)) {}
template struct Box<int>;

struct VBase { int base; VBase(); };
VBase::VBase() : base(0) {}
template<class T> struct Derived : virtual VBase {
	T value;
	Derived();
};
template<class T> Derived<T>::Derived() : VBase(), value() {}
template struct Derived<int>;

template<class T> struct Holder { struct Inner : virtual VBase { Inner() : value() {} T value; }; };
template struct Holder<short>;

long long repeated(Box<int> first, Box<int> second) { return first.value + second.value; }
void use() {
	Plain original;
	Plain copy(original);
	Box<long long> wide(7LL, 9U, 11LL, 'a');
	Derived<int> derived;
	Holder<short>::Inner inner;
	(void)copy; (void)wide; (void)derived; (void)inner;
}
}
EOF

cat > "$workdir/relocation_expected.txt" <<'EOF'
_ZN34itanium_ctor_owner_identity_corpus3BoxIxEC1Ev
_ZN34itanium_ctor_owner_identity_corpus3BoxIxEC1Extxc
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN34itanium_ctor_owner_identity_corpus3BoxIiEC1Eitxc
_ZN34itanium_ctor_owner_identity_corpus3BoxIiEC1Ev
_ZN34itanium_ctor_owner_identity_corpus5PlainC1ERKS0_
_ZN34itanium_ctor_owner_identity_corpus5PlainC1Ev
_ZN34itanium_ctor_owner_identity_corpus5VBaseC1Ev
_ZN34itanium_ctor_owner_identity_corpus6HolderIsE5InnerC1Ev
_ZN34itanium_ctor_owner_identity_corpus6HolderIsE5InnerC2Ev
_ZN34itanium_ctor_owner_identity_corpus7DerivedIiEC1Ev
_ZN34itanium_ctor_owner_identity_corpus7DerivedIiEC2Ev
_ZN34itanium_ctor_owner_identity_corpus8repeatedENS_3BoxIiEES1_
EOF

cat > "$workdir/flash_expected.txt" <<'EOF'
_ZN34itanium_ctor_owner_identity_corpus3BoxIxEC1Ev
_ZN34itanium_ctor_owner_identity_corpus3BoxIxEC1Extxc
EOF
cat "$workdir/expected.txt" >> "$workdir/flash_expected.txt"

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" || $2 == "W" {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" || $2 == "W" {print $3}' | sort -u > "$workdir/clang.txt"
readelf -rW "$workdir/flash.o" | grep -oE '_ZN[A-Za-z0-9_$]+' | sort -u > "$workdir/flash_relocs.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"
sort -u "$workdir/flash_expected.txt" > "$workdir/flash_expected.sorted.txt"

if ! comm -23 "$workdir/expected.sorted.txt" "$workdir/clang.txt" | diff -u /dev/null -; then
	echo "clang output drifted from the recorded class-template constructor corpus" >&2
	exit 1
fi
if ! comm -23 "$workdir/flash_expected.sorted.txt" "$workdir/flash.txt" | diff -u /dev/null -; then
	echo "FlashCpp class-template constructor symbols differ from clang byte-for-byte" >&2
	exit 1
fi
sort -u "$workdir/relocation_expected.txt" > "$workdir/relocation_expected.sorted.txt"
if ! comm -23 "$workdir/relocation_expected.sorted.txt" "$workdir/flash_relocs.txt" | diff -u /dev/null -; then
	echo "FlashCpp call relocations do not use canonical class-template constructor owners" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt" || grep -q '\$' "$workdir/flash_relocs.txt"; then
	echo "FlashCpp emitted a proprietary \$hash constructor owner" >&2
	exit 1
fi

echo "Class-template constructor owner ABI corpus: $(wc -l < "$workdir/flash_expected.sorted.txt") symbols checked against clang"
