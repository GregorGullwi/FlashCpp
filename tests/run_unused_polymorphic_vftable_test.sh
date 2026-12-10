#!/usr/bin/env bash
# Regression for KNOWN_ISSUES vftable/RTTI ODR-use gating. A polymorphic class
# that this translation unit names only as a pointer-to-member owner is not
# ODR-used, so no constructor body, vftable, or RTTI may be emitted for it. A
# class the unit constructs must still emit both. The check runs against the
# native ELF writer in Itanium and MSVC mangling modes and against clang as the
# reference compiler.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"
NM="${NM:-nm}"

workdir="$(mktemp -d "${TMPDIR:-/tmp}/flashcpp_unused_vftable_XXXXXX")"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/unused.cpp" <<'EOF'
struct NullPolymorphic {
	virtual int inspect() const = 0;
	int value;
};
template<int NullPolymorphic::* Member>
int null_member_polymorphic(short input) {
	return Member == nullptr ? input + 7 : -1;
}
int use_null_member() {
	return null_member_polymorphic<nullptr>(35);
}
EOF

cat > "$workdir/used.cpp" <<'EOF'
struct UsedPolymorphic {
	virtual int inspect() const = 0;
	int value;
};
struct UsedConcrete : UsedPolymorphic {
	int inspect() const override { return value; }
};
int use_polymorphic() {
	UsedConcrete object;
	object.value = 35;
	return object.inspect();
}
EOF

defined_symbols() {
	"$NM" --defined-only --extern-only "$1" | awk '{print $NF}'
}

undefined_symbols() {
	"$NM" --undefined-only --extern-only "$1" | awk '{print $NF}'
}

fail() {
	echo "unused polymorphic vftable regression: $*" >&2
	exit 1
}

expect_symbols() {
	local object="$1"
	local label="$2"
	local mode="$3"
	local defined undefined
	defined="$(defined_symbols "$object")"
	undefined="$(undefined_symbols "$object")"
	if [ "$mode" = "unused" ]; then
		if grep -Eq '(_ZTV|_ZTI|\?\?_7|\?\?_R0)' <<< "$defined"; then
			echo "$defined" >&2
			fail "$label emitted a vftable/RTTI definition for an unused class"
		fi
		if grep -Eq '(__cxa_pure_virtual|_purecall|__cxxabiv1|\?\?_7type_info)' <<< "$undefined"; then
			echo "$undefined" >&2
			fail "$label references virtual-dispatch RTTI externals for an unused class"
		fi
	else
		if ! grep -Eq '(_ZTV|_ZTI|\?\?_7|\?\?_R0)' <<< "$defined"; then
			echo "$defined" >&2
			fail "$label dropped the vftable/RTTI of a constructed polymorphic class"
		fi
	fi
}

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-itanium.o" > /dev/null
expect_symbols "$workdir/unused-itanium.o" "FlashCpp Itanium" unused
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-msvc.o" > /dev/null
expect_symbols "$workdir/unused-msvc.o" "FlashCpp MSVC" unused

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/used.cpp" -o "$workdir/used-itanium.o" > /dev/null
expect_symbols "$workdir/used-itanium.o" "FlashCpp Itanium" used
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/used.cpp" -o "$workdir/used-msvc.o" > /dev/null
expect_symbols "$workdir/used-msvc.o" "FlashCpp MSVC" used

"$CXX" -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-clang.o"
expect_symbols "$workdir/unused-clang.o" "clang" unused

if ! diff -u <(grep -E '(_ZTV|_ZTI)' <<< "$(defined_symbols "$workdir/unused-clang.o")" | sort) \
	<(grep -E '(_ZTV|_ZTI)' <<< "$(defined_symbols "$workdir/unused-itanium.o")" | sort); then
	fail "FlashCpp and clang disagree on the unused class's vftable/RTTI symbols"
fi

echo "Unused polymorphic vftable gating: pointer-to-member owner emits no constructor, vftable, or RTTI"
