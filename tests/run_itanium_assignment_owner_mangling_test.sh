#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for class-template assignment owners.
# FlashCpp must encode every operator= owner from its published canonical
# TemplateDeclId and argument TypeIds, using the aS operator code. Copy and
# converting assignments, mixed native widths, C1/C2 constructor controls,
# and the plain-class control must match clang byte-for-byte in both defined
# symbols and call relocations. No $hash spelling may reach either.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_itanium_assignment_ownerXXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace itanium_assign_owner {
struct Plain {
	unsigned short small;
	long long wide;
	Plain();
	Plain(const Plain& other);
	Plain& operator=(const Plain& other);
};
Plain::Plain() : small(0), wide(0) {}
Plain::Plain(const Plain& other) : small(other.small), wide(other.wide) {}
Plain& Plain::operator=(const Plain& other) { small = other.small; wide = other.wide; return *this; }

template<class T> struct Owner {
	T value;
	Owner();
	Owner(T input);
	Owner& operator=(const Owner& other);
	Owner& operator=(T input);
};
template<class T> Owner<T>::Owner() : value() {}
template<class T> Owner<T>::Owner(T input) : value(input) {}
template<class T> Owner<T>& Owner<T>::operator=(const Owner<T>& other) { value = other.value; return *this; }
template<class T> Owner<T>& Owner<T>::operator=(T input) { value = input; return *this; }
template struct Owner<int>;
template struct Owner<unsigned short>;
template struct Owner<long long>;

struct VBase { int base; VBase(); };
VBase::VBase() : base(0) {}
template<class T> struct Derived : virtual VBase {
	T value;
	Derived();
};
template<class T> Derived<T>::Derived() : VBase(), value() {}
template struct Derived<int>;

template<class T> struct Holder { struct Inner : virtual VBase { T value; Inner() : VBase(), value() {} }; };
template struct Holder<short>;

void use() {
	Plain original;
	Plain copy(original);
	Plain assigned;
	assigned = copy;
	Owner<int> integer;
	Owner<int> integer_copy(integer);
	Owner<int> integer_assigned;
	integer_assigned = integer_copy;
	integer_assigned = 42;
	Owner<unsigned short> small;
	Owner<unsigned short> small_copy(small);
	Owner<unsigned short> small_assigned;
	small_assigned = small_copy;
	small_assigned = static_cast<unsigned short>(9);
	Owner<long long> wide(3LL);
	Owner<long long> wide_copy(wide);
	Owner<long long> wide_assigned;
	wide_assigned = wide_copy;
	wide_assigned = 11LL;
	Derived<int> derived;
	Holder<short>::Inner inner;
	(void)copy; (void)assigned; (void)integer; (void)integer_copy; (void)integer_assigned;
	(void)small; (void)small_copy; (void)small_assigned; (void)wide; (void)wide_copy;
	(void)wide_assigned; (void)derived; (void)inner;
}
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZN20itanium_assign_owner3useEv
_ZN20itanium_assign_owner5OwnerIiEC1Ei
_ZN20itanium_assign_owner5OwnerIiEC1Ev
_ZN20itanium_assign_owner5OwnerIiEaSEi
_ZN20itanium_assign_owner5OwnerIiEaSERKS1_
_ZN20itanium_assign_owner5OwnerItEC1Et
_ZN20itanium_assign_owner5OwnerItEC1Ev
_ZN20itanium_assign_owner5OwnerItEaSEt
_ZN20itanium_assign_owner5OwnerItEaSERKS1_
_ZN20itanium_assign_owner5OwnerIxEC1Ev
_ZN20itanium_assign_owner5OwnerIxEC1Ex
_ZN20itanium_assign_owner5OwnerIxEaSEx
_ZN20itanium_assign_owner5OwnerIxEaSERKS1_
_ZN20itanium_assign_owner5PlainC1ERKS0_
_ZN20itanium_assign_owner5PlainC1Ev
_ZN20itanium_assign_owner5PlainaSERKS0_
_ZN20itanium_assign_owner5VBaseC1Ev
_ZN20itanium_assign_owner6HolderIsE5InnerC1Ev
_ZN20itanium_assign_owner6HolderIsE5InnerC2Ev
_ZN20itanium_assign_owner7DerivedIiEC1Ev
_ZN20itanium_assign_owner7DerivedIiEC2Ev
EOF

cat > "$workdir/relocation_expected.txt" <<'EOF'
_ZN20itanium_assign_owner5OwnerIiEaSEi
_ZN20itanium_assign_owner5OwnerIiEaSERKS1_
_ZN20itanium_assign_owner5OwnerItEaSEt
_ZN20itanium_assign_owner5OwnerItEaSERKS1_
_ZN20itanium_assign_owner5OwnerIxEaSEx
_ZN20itanium_assign_owner5OwnerIxEaSERKS1_
_ZN20itanium_assign_owner5PlainaSERKS0_
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" || $2 == "W" {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" || $2 == "W" {print $3}' | sort -u > "$workdir/clang.txt"
readelf -rW "$workdir/flash.o" | grep -oE '_ZN[A-Za-z0-9_$]+' | sort -u > "$workdir/flash_relocs.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"
sort -u "$workdir/relocation_expected.txt" > "$workdir/relocation_expected.sorted.txt"

if ! comm -23 "$workdir/expected.sorted.txt" "$workdir/clang.txt" | diff -u /dev/null -; then
	echo "clang output drifted from the recorded class-template assignment corpus" >&2
	exit 1
fi
if ! comm -23 "$workdir/expected.sorted.txt" "$workdir/flash.txt" | diff -u /dev/null -; then
	echo "FlashCpp class-template assignment symbols differ from clang byte-for-byte" >&2
	exit 1
fi
if ! comm -23 "$workdir/relocation_expected.sorted.txt" "$workdir/flash_relocs.txt" | diff -u /dev/null -; then
	echo "FlashCpp call relocations do not use canonical class-template assignment owners" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.txt" || grep -q '\$' "$workdir/flash_relocs.txt"; then
	echo "FlashCpp emitted a proprietary \$hash assignment owner" >&2
	exit 1
fi

echo "Class-template assignment owner ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols checked against clang"
