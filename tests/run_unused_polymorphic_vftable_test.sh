#!/usr/bin/env bash
# Regression for KNOWN_ISSUES vftable/RTTI ODR-use gating. Two kinds of class
# that this translation unit never ODR-uses must contribute no constructor,
# destructor, vftable, or RTTI:
#   * a polymorphic class named only as a pointer-to-member owner;
#   * a class whose only mention is an in-class inline member body (virtual
#     function, virtual destructor, or explicitly written constructor);
#   * a function-local polymorphic class that the enclosing function never
#     constructs.
# A class the unit does construct must still emit its vftable and RTTI. The
# check runs against the native ELF writer in Itanium and MSVC mangling modes
# and against clang as the reference compiler.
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

cat > "$workdir/unused_inline_members.cpp" <<'EOF'
struct InlineVirtualBody {
	virtual int inspect() const { return 1; }
};
struct InlineVirtualDestructor {
	virtual ~InlineVirtualDestructor() {}
};
struct InlineConstructor {
	InlineConstructor() : value(2) {}
	virtual int inspect() const { return value; }
	int value;
};
int unused_local_polymorphic() {
	struct LocalPolymorphic {
		virtual int inspect() const { return 3; }
	};
	return 0;
}
int unrelated() {
	return 0;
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

cat > "$workdir/used_inline_members.cpp" <<'EOF'
struct InlineVirtualBody {
	virtual int inspect() const { return 1; }
};
struct InlineVirtualDestructor {
	virtual ~InlineVirtualDestructor() {}
	virtual int inspect() const { return 2; }
};
struct InlineConstructor {
	InlineConstructor() : value(3) {}
	virtual int inspect() const { return value; }
	int value;
};
struct UsedBase {
	virtual int inspect() const = 0;
	virtual ~UsedBase() {}
};
struct UsedConcrete : UsedBase {
	int inspect() const override { return value; }
	int value = 4;
};
int local_polymorphic(int input) {
	struct LocalPolymorphic {
		virtual int inspect() const { return 5; }
	};
	LocalPolymorphic object;
	return object.inspect() + input;
}
int use_inline_members() {
	InlineVirtualBody body;
	InlineVirtualDestructor destroyed;
	InlineConstructor constructed;
	UsedConcrete concrete;
	UsedBase& view = concrete;
	UsedBase* heap = new UsedConcrete();
	int total = body.inspect() + destroyed.inspect() + constructed.inspect() +
		view.inspect() + heap->inspect() + local_polymorphic(0);
	delete heap;
	return total;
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

# A class whose only mention is an in-class inline member body must not publish
# any of its member bodies either: no constructor, destructor, or vftable slot.
expect_inline_member_symbols() {
	local object="$1"
	local label="$2"
	local mode="$3"
	local defined undefined
	defined="$(defined_symbols "$object")"
	undefined="$(undefined_symbols "$object")"
	expect_symbols "$object" "$label" unused
	if grep -Eq '(_ZN.*C[12]E|_ZN.*D[012]E|\?\?0|\?\?1)' <<< "$defined"; then
		echo "$defined" >&2
		fail "$label emitted a constructor or destructor for an unused class"
	fi
	if grep -Eq 'inspect' <<< "$defined"; then
		echo "$defined" >&2
		fail "$label emitted an inline virtual member body for an unused class"
	fi
}

expect_used_inline_member_symbols() {
	local object="$1"
	local label="$2"
	local mode="$3"
	local defined
	defined="$(defined_symbols "$object")"
	expect_symbols "$object" "$label" used
	if [ "$mode" = "itanium" ]; then
		grep -Eq '_ZNK17InlineVirtualBody7inspectEv' <<< "$defined" ||
			fail "$label dropped the inline virtual body of a constructed class"
		grep -Eq '_ZN23InlineVirtualDestructorD1Ev' <<< "$defined" ||
			fail "$label dropped the inline virtual destructor of a constructed class"
		grep -Eq '_ZN17InlineConstructorC1Ev' <<< "$defined" ||
			fail "$label dropped the inline constructor of a constructed class"
		grep -Eq '_ZNK[0-9]+\$local\$[0-9]+16LocalPolymorphic7inspectEv' <<< "$defined" ||
			fail "$label dropped the inline virtual body of a constructed local class"
	else
		grep -Eq 'inspect@InlineVirtualBody@@' <<< "$defined" ||
			fail "$label dropped the inline virtual body of a constructed class"
		grep -Eq '\?\?1InlineVirtualDestructor@@' <<< "$defined" ||
			fail "$label dropped the inline virtual destructor of a constructed class"
		grep -Eq '\?\?0InlineConstructor@@' <<< "$defined" ||
			fail "$label dropped the inline constructor of a constructed class"
		grep -Eq 'inspect@LocalPolymorphic@' <<< "$defined" ||
			fail "$label dropped the inline virtual body of a constructed local class"
	fi
}

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-itanium.o" > /dev/null
expect_symbols "$workdir/unused-itanium.o" "FlashCpp Itanium" unused
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-msvc.o" > /dev/null
expect_symbols "$workdir/unused-msvc.o" "FlashCpp MSVC" unused

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/unused_inline_members.cpp" -o "$workdir/unused-inline-itanium.o" > /dev/null
expect_inline_member_symbols "$workdir/unused-inline-itanium.o" "FlashCpp Itanium" itanium
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/unused_inline_members.cpp" -o "$workdir/unused-inline-msvc.o" > /dev/null
expect_inline_member_symbols "$workdir/unused-inline-msvc.o" "FlashCpp MSVC" msvc

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/used.cpp" -o "$workdir/used-itanium.o" > /dev/null
expect_symbols "$workdir/used-itanium.o" "FlashCpp Itanium" used
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/used.cpp" -o "$workdir/used-msvc.o" > /dev/null
expect_symbols "$workdir/used-msvc.o" "FlashCpp MSVC" used

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/used_inline_members.cpp" -o "$workdir/used-inline-itanium.o" > /dev/null
expect_used_inline_member_symbols "$workdir/used-inline-itanium.o" "FlashCpp Itanium" itanium
"$FLASHCPP" --log-level=1 --fmangling=msvc -std=c++20 -c "$workdir/used_inline_members.cpp" -o "$workdir/used-inline-msvc.o" > /dev/null
expect_used_inline_member_symbols "$workdir/used-inline-msvc.o" "FlashCpp MSVC" msvc

"$CXX" -std=c++20 -c "$workdir/unused.cpp" -o "$workdir/unused-clang.o"
expect_symbols "$workdir/unused-clang.o" "clang" unused
"$CXX" -std=c++20 -c "$workdir/unused_inline_members.cpp" -o "$workdir/unused-inline-clang.o"
expect_symbols "$workdir/unused-inline-clang.o" "clang" unused

if ! diff -u <(grep -E '(_ZTV|_ZTI)' <<< "$(defined_symbols "$workdir/unused-clang.o")" | sort) \
	<(grep -E '(_ZTV|_ZTI)' <<< "$(defined_symbols "$workdir/unused-itanium.o")" | sort); then
	fail "FlashCpp and clang disagree on the unused class's vftable/RTTI symbols"
fi

# The inline-member file is small enough to compare every defined external
# symbol, so a stray constructor or destructor cannot slip past a vtable filter.
if ! diff -u <(defined_symbols "$workdir/unused-inline-clang.o" | sort) \
	<(defined_symbols "$workdir/unused-inline-itanium.o" | sort); then
	fail "FlashCpp and clang disagree on the unused inline-member translation unit's definitions"
fi

echo "Unused polymorphic vftable gating: pointer-to-member owner, unused inline member bodies, and unused local classes emit no constructor, vftable, or RTTI"
