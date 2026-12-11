#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for member functions owned by an anonymous
# namespace. FlashCpp and clang++ must define the same `_Z` symbols with the
# same binding for:
#   - a non-template class (constructor, copy constructor, destructor, const
#     member function, assignment operator, all defined out of line)
#   - a class-template specialization (constructor, copy constructor,
#     destructor, const member function, assignment operator)
#   - a nested anonymous namespace and a named namespace nested inside an
#     anonymous one
# and a named-namespace class member is the unchanged control.
#
# The class-template member path previously encoded the `$hash` instantiated
# owner, the destructor path dropped the `12_GLOBAL__N_1` component, and the
# anonymous-namespace owner emitted the complete-object C1/D1 variant instead of
# clang's single C2/D2. Comparing the complete defined `_Z` set, binding
# included, keeps a malformed or vanished name from passing silently: every
# pinned symbol must be present exactly once and no extra symbol may appear.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

# The pinned spellings are clang 18's. A different clang major version can
# change the emitted set, so fail explicitly instead of showing a mystifying
# name diff when the reference toolchain drifts.
if ! CXX_VERSION="$("$CXX" --version 2>&1 | head -n 1)"; then
	echo "cannot run the reference compiler '$CXX'" >&2
	exit 1
fi
if [ "$("$CXX" -dumpversion | cut -d. -f1)" != "18" ]; then
	echo "the anonymous-member ABI corpus is pinned to clang 18, found: $CXX_VERSION" >&2
	exit 1
fi

workdir="$(mktemp -d "${TMPDIR:-/tmp}/flashcpp_itanium_anonymous_member_XXXXXX")"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace {
struct AnonMember {
	unsigned short small;
	long long wide;
	AnonMember();
	AnonMember(const AnonMember& other);
	~AnonMember();
	int get() const;
	AnonMember& operator=(const AnonMember& other);
};
AnonMember::AnonMember() : small(1), wide(2) {}
AnonMember::AnonMember(const AnonMember& other) : small(other.small), wide(other.wide) {}
AnonMember::~AnonMember() {}
int AnonMember::get() const { return static_cast<int>(small + wide); }
AnonMember& AnonMember::operator=(const AnonMember& other) {
	small = other.small;
	wide = other.wide;
	return *this;
}

namespace inner {
struct NamedInAnon {
	int value;
	NamedInAnon() : value(3) {}
	NamedInAnon(const NamedInAnon& other) : value(other.value) {}
	~NamedInAnon() {}
	int get() const { return value; }
	NamedInAnon& operator=(const NamedInAnon& other) { value = other.value; return *this; }
};
}

namespace {
struct DeepAnon {
	long long value;
	DeepAnon() : value(4) {}
	DeepAnon(const DeepAnon& other) : value(other.value) {}
	~DeepAnon() {}
	long long get() const { return value; }
	DeepAnon& operator=(const DeepAnon& other) { value = other.value; return *this; }
};
}

template<class T>
struct Box {
	T value;
	Box() : value() {}
	Box(const Box& other) : value(other.value) {}
	~Box() {}
	T get() const { return value; }
	Box& operator=(const Box& other) { value = other.value; return *this; }
};
template struct Box<int>;
}

namespace control {
struct Plain {
	int value;
	int get() const { return value; }
};
}

// Taking the address of every member function forces both compilers to emit a
// definition, so the comparison cannot pass because one side inlined a call.
int (AnonMember::*anon_member_get)() const = &AnonMember::get;
int (inner::NamedInAnon::*named_in_anon_get)() const = &inner::NamedInAnon::get;
long long (DeepAnon::*deep_anon_get)() const = &DeepAnon::get;
int (Box<int>::*box_get)() const = &Box<int>::get;
int (control::Plain::*plain_get)() const = &control::Plain::get;

volatile int sink;
int main() {
	AnonMember first;
	AnonMember second(first);
	AnonMember assigned;
	assigned = first;
	inner::NamedInAnon named;
	inner::NamedInAnon named_assigned;
	named_assigned = named;
	DeepAnon deep;
	DeepAnon deep_assigned;
	deep_assigned = deep;
	Box<int> box;
	Box<int> box_copied(box);
	Box<int> box_assigned;
	box_assigned = box;
	control::Plain plain;
	sink = first.get() + second.wide + assigned.wide + named.get() + named_assigned.value + deep.get() + deep_assigned.value +
		box.get() + box_copied.value + box_assigned.value + plain.get();
	return 0;
}
EOF

cat > "$workdir/expected.txt" <<'EOF'
t _ZN12_GLOBAL__N_110AnonMemberaSERKS0_
t _ZN12_GLOBAL__N_110AnonMemberC2ERKS0_
t _ZN12_GLOBAL__N_110AnonMemberC2Ev
t _ZN12_GLOBAL__N_110AnonMemberD2Ev
t _ZN12_GLOBAL__N_112_GLOBAL__N_18DeepAnonaSERKS1_
t _ZN12_GLOBAL__N_112_GLOBAL__N_18DeepAnonC2Ev
t _ZN12_GLOBAL__N_112_GLOBAL__N_18DeepAnonD2Ev
t _ZN12_GLOBAL__N_13BoxIiEaSERKS1_
t _ZN12_GLOBAL__N_13BoxIiEC2ERKS1_
t _ZN12_GLOBAL__N_13BoxIiEC2Ev
t _ZN12_GLOBAL__N_13BoxIiED2Ev
t _ZN12_GLOBAL__N_15inner11NamedInAnonaSERKS1_
t _ZN12_GLOBAL__N_15inner11NamedInAnonC2Ev
t _ZN12_GLOBAL__N_15inner11NamedInAnonD2Ev
t _ZNK12_GLOBAL__N_110AnonMember3getEv
t _ZNK12_GLOBAL__N_112_GLOBAL__N_18DeepAnon3getEv
t _ZNK12_GLOBAL__N_13BoxIiE3getEv
t _ZNK12_GLOBAL__N_15inner11NamedInAnon3getEv
W _ZNK7control5Plain3getEv
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

# Keep the binding letter: an anonymous-namespace member must be local and the
# named-namespace control must stay weak/global.
for variant in flash clang; do
	nm --defined-only "$workdir/$variant.o" | awk '$2 ~ /^[tTuUwW]$/ && $3 ~ /^_Z/ {print $2, $3}' | sort -u > "$workdir/$variant.txt"
done
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded anonymous-member ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp anonymous-namespace member symbols differ from clang byte-for-byte" >&2
	exit 1
fi

expected_count="$(wc -l < "$workdir/expected.sorted.txt")"
for variant in flash clang; do
	total_count="$(wc -l < "$workdir/$variant.txt")"
	if [ "$total_count" -ne "$expected_count" ]; then
		echo "$variant defined $total_count mangled symbols, expected $expected_count" >&2
		exit 1
	fi
done

# A proprietary instantiated-owner spelling must not survive anywhere.
if grep -q '\$' "$workdir/flash.txt"; then
	echo "FlashCpp emitted a proprietary \$hash member symbol" >&2
	exit 1
fi
# Every anonymous-namespace member is translation-unit local; a weak or global
# binding would merge two translation units' entities into one symbol.
awk '$2 ~ /12_GLOBAL__N_1/ {print}' "$workdir/expected.sorted.txt" | grep -v '^t ' > "$workdir/anon_nonlocal.txt" || true
if [ -s "$workdir/anon_nonlocal.txt" ]; then
	echo "the pinned corpus is expected to keep anonymous members local" >&2
	exit 1
fi

# Call relocations must name the same canonical symbols, not a compatibility
# spelling. Note that the member functions are referenced, not just defined.
readelf -rW "$workdir/flash.o" | grep -oE '_Z[A-Za-z0-9_$]+' | sort -u > "$workdir/flash_relocs.txt"
if grep -q '\$' "$workdir/flash_relocs.txt"; then
	echo "FlashCpp used a proprietary \$hash spelling in a member relocation" >&2
	exit 1
fi
comm -23 <(awk '{print $2}' "$workdir/expected.sorted.txt" | sort -u) "$workdir/flash_relocs.txt" > "$workdir/missing_relocs.txt"
if [ -s "$workdir/missing_relocs.txt" ]; then
	echo "FlashCpp member calls do not relocate against the canonical symbols:" >&2
	cat "$workdir/missing_relocs.txt" >&2
	exit 1
fi

echo "Anonymous-namespace member ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang byte-for-byte with no \$hash owner"
