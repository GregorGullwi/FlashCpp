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

// Two nested classes share the simple name `Inner`. The destructor fallback
// must keep the enclosing component, otherwise both collapse onto one symbol.
struct NestA {
	struct Inner {
		int value;
		Inner() : value(0) {}
		~Inner() {}
		int get() const { return value; }
	};
};
struct NestB {
	struct Inner {
		int value;
		Inner() : value(0) {}
		~Inner() {}
		int get() const { return value; }
	};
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
int (NestA::Inner::*nest_a_get)() const = &NestA::Inner::get;
int (NestB::Inner::*nest_b_get)() const = &NestB::Inner::get;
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
	NestA::Inner nest_a;
	NestB::Inner nest_b;
	Box<int> box;
	Box<int> box_copied(box);
	Box<int> box_assigned;
	box_assigned = box;
	control::Plain plain;
	sink = first.get() + second.wide + assigned.wide + named.get() + named_assigned.value + deep.get() + deep_assigned.value +
		nest_a.get() + nest_b.get() + box.get() + box_copied.value + box_assigned.value + plain.get();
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
t _ZN12_GLOBAL__N_112_GLOBAL__N_15NestA5InnerC2Ev
t _ZN12_GLOBAL__N_112_GLOBAL__N_15NestA5InnerD2Ev
t _ZN12_GLOBAL__N_112_GLOBAL__N_15NestB5InnerC2Ev
t _ZN12_GLOBAL__N_112_GLOBAL__N_15NestB5InnerD2Ev
t _ZNK12_GLOBAL__N_110AnonMember3getEv
t _ZNK12_GLOBAL__N_112_GLOBAL__N_18DeepAnon3getEv
t _ZNK12_GLOBAL__N_13BoxIiE3getEv
t _ZNK12_GLOBAL__N_15inner11NamedInAnon3getEv
t _ZNK12_GLOBAL__N_112_GLOBAL__N_15NestA5Inner3getEv
t _ZNK12_GLOBAL__N_112_GLOBAL__N_15NestB5Inner3getEv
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

# The shallow constructor path and full parameter import must agree on the
# addressed object, including the substitution for the assignment parameter.
cat > "$workdir/pointer_nttp.cpp" <<'EOF'
int first_target = 5;
int second_target = 7;
template<int* P>
struct PointerOwner {
	int factor;
	PointerOwner() : factor(*P) {}
	PointerOwner(const PointerOwner& other) : factor(other.factor) {}
	PointerOwner& operator=(const PointerOwner& other) {
		factor = other.factor;
		return *this;
	}
	int get() const { return factor; }
};
int main() {
	PointerOwner<&first_target> first;
	PointerOwner<&second_target> second;
	PointerOwner<&first_target> assigned;
	assigned = first;
	return first.get() + second.get() + assigned.get();
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/pointer_nttp.cpp" -o "$workdir/pointer_nttp.o"
nm --defined-only "$workdir/pointer_nttp.o" | awk '$2 ~ /^[tTuUwW]$/ && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/pointer_nttp.txt"
if grep -q 'ILi0E' "$workdir/pointer_nttp.txt"; then
	echo "FlashCpp collapsed a pointer non-type specialization onto the integral placeholder" >&2
	exit 1
fi
pointer_ctor_count="$(grep -cE 'C[12]Ev$' "$workdir/pointer_nttp.txt" || true)"
pointer_assign_count="$(grep -cE 'aSERKS' "$workdir/pointer_nttp.txt" || true)"
if [ "$pointer_ctor_count" -ne 2 ] || [ "$pointer_assign_count" -ne 1 ]; then
	echo "FlashCpp pointer NTTP specializations do not own distinct special members:" >&2
	cat "$workdir/pointer_nttp.txt" >&2
	exit 1
fi
"$CXX" -std=c++20 -c "$workdir/pointer_nttp.cpp" -o "$workdir/pointer_nttp_clang.o"
for variant in pointer_nttp pointer_nttp_clang; do
	# Clang emits C2 for these inline constructors. FlashCpp shares C1.
	nm --defined-only "$workdir/$variant.o" | awk '
		$3 ~ /PointerOwner/ && $3 ~ /(C[12]Ev|aSERK.*|3getEv)$/ {print $3}
	' | sed -E 's/C2Ev$/C1Ev/' | sort > "$workdir/$variant.names"
done
test "$(wc -l < "$workdir/pointer_nttp_clang.names")" -eq 5
diff -u "$workdir/pointer_nttp_clang.names" "$workdir/pointer_nttp.names"

# Two declarations with the same leaf name are distinct address arguments.
cat > "$workdir/qualified_pointer.cpp" <<'EOF'
namespace east { int target = 1; }
namespace west { int target = 2; }
static int hidden_target = 3;
namespace {
template<int* P> struct Address {
	int value;
	int read() const { return value; }
};
template<int* P> struct StaticAddress {
	int value;
	int probe() const { return value; }
};
}
int main() {
	Address<&east::target> a{17};
	Address<&west::target> b{25};
	StaticAddress<&hidden_target> c{1};
	return a.read() + b.read() == 42 && c.probe() == 1 ? 0 : 1;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/qualified_pointer.cpp" -o "$workdir/address_flash.o"
"$CXX" -std=c++20 -c "$workdir/qualified_pointer.cpp" -o "$workdir/address_clang.o"
for variant in flash clang; do
	nm --defined-only "$workdir/address_$variant.o" | awk '$3 ~ /4readEv$/ {print $2, $3}' | sort > "$workdir/address_$variant.txt"
done
test "$(wc -l < "$workdir/address_clang.txt")" -eq 2
diff -u "$workdir/address_clang.txt" "$workdir/address_flash.txt"
# A static target must never be given the external name of an ordinary global.
nm --defined-only "$workdir/address_flash.o" | awk '$3 ~ /5probeEv$/ {print $3}' > "$workdir/address_static.txt"
test "$(wc -l < "$workdir/address_static.txt")" -eq 1
if grep -q 'XadL_Z13hidden_targetE' "$workdir/address_static.txt"; then
	echo "static object encoded as an external pointer argument" >&2
	exit 1
fi
"$CXX" -no-pie "$workdir/address_flash.o" -o "$workdir/address"
"$workdir/address"

# Address expressions for function targets include the target parameter list.
# Equal leaf names in separate namespaces must select different callbacks.
cat > "$workdir/callback.cpp" <<'EOF'
int answer() { return 12; }
static int internal() { return 1; }
// Internal linkage survives a later definition without the static specifier.
static int previous();
int previous() { return 2; }
namespace east { int adjust(short n) { return n + 4; } }
namespace west { int adjust(short n) { return n + 8; } }
namespace {
template<int (*F)()> struct Source {
	int run() const { return F(); }
};
template<int (*F)(short)> struct Callback {
	int run(short n) const { return F(n); }
};
template<int (*F)()> struct Local {
	int probe() const { return F(); }
};
}
int main() {
	Source<&answer> source;
	Callback<&east::adjust> first;
	Callback<&west::adjust> second;
	Local<&internal> local;
	Local<&previous> redeclared;
	return source.run() == 12 && first.run(9) == 13 && second.run(9) == 17 && local.probe() == 1 && redeclared.probe() == 2 ? 0 : 1;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/callback.cpp" -o "$workdir/callback_flash.o"
"$CXX" -std=c++20 -c "$workdir/callback.cpp" -o "$workdir/callback_clang.o"
for variant in flash clang; do
	nm --defined-only "$workdir/callback_$variant.o" | awk '$3 ~ /3runE[vs]$/ {print $2, $3}' | sort > "$workdir/callback_$variant.txt"
done
test "$(wc -l < "$workdir/callback_clang.txt")" -eq 3
diff -u "$workdir/callback_clang.txt" "$workdir/callback_flash.txt"
nm --defined-only "$workdir/callback_flash.o" | awk '$3 ~ /5probeEv$/ {print $3}' > "$workdir/callback_static.txt"
test "$(wc -l < "$workdir/callback_static.txt")" -eq 2
if grep -E 'XadL_Z8(internal|previous)vE' "$workdir/callback_static.txt"; then
	echo "static function encoded as an external callback" >&2
	exit 1
fi
"$CXX" -no-pie "$workdir/callback_flash.o" -o "$workdir/callback"
"$workdir/callback"

# Member addresses select declarations, even for methods whose stored offset
# is identical. Exercise both shallow constructor and ordinary owner import.
cat > "$workdir/member_address.cpp" <<'EOF'
struct Item {
	int left;
	int right;
	int first() {
		return left;
	}
	int second() {
		return right;
	}
};
namespace {
template<int Item::*P> struct Field {
	Field() {}
	int read() const {
		Item item{17, 25};
		return item.*P;
	}
};
}
namespace control {
template<int (Item::*P)()> struct Method {
	Method() {}
	int read() const {
		Item item{17, 25};
		int (Item::*pointer)() = P;
		return (item.*pointer)();
	}
};
}
int main() {
	Field<&Item::left> a;
	Field<&Item::right> b;
	control::Method<&Item::first> c;
	control::Method<&Item::second> d;
	return a.read() == 17 && b.read() == 25 && c.read() == 17 && d.read() == 25 ? 0 : 1;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/member_address.cpp" -o "$workdir/member_address_flash.o"
"$CXX" -std=c++20 -c "$workdir/member_address.cpp" -o "$workdir/member_address_clang.o"
for variant in flash clang; do
	# Named inline constructors use C1 in FlashCpp and C2 in Clang. Check
	# the variant before comparing the owner bytes. Field stays local C2.
	nm --defined-only "$workdir/member_address_$variant.o" | awk -v compiler="$variant" '
		$3 ~ /(5Field|6Method)/ && $3 ~ /(C[12]Ev|4readEv)$/ {
			if ($3 ~ /6Method/ && $3 ~ /C[12]Ev$/) {
				expected = compiler == "flash" ? "C1Ev" : "C2Ev"
				if (substr($3, length($3) - 3) != expected) {
					print "Unexpected " compiler " constructor: " $3 > "/dev/stderr"
					exit 1
				}
				sub(/C2Ev$/, "C1Ev", $3)
			}
			print ($2 == "t" ? "local" : "external"), $3
		}
	' | sort > "$workdir/member_address_$variant.txt"
done
test "$(wc -l < "$workdir/member_address_clang.txt")" -eq 8
diff -u "$workdir/member_address_clang.txt" "$workdir/member_address_flash.txt"
"$CXX" -no-pie "$workdir/member_address_flash.o" -o "$workdir/member_address"
"$workdir/member_address"

# A null member pointer carries the declared type. It must not alias the
# first field or an ordinary method with the same stored offset.
cat > "$workdir/null_member.cpp" <<'EOF'
namespace east { struct Entry { int value; }; }
namespace west { struct Entry { short value; }; }
struct Slot {
	int value;
	int get() { return value; }
};
namespace {
template<int Slot::*P> struct DataTag {
	DataTag() {}
	int tag() const { return 7; }
};
template<int (Slot::*P)()> struct CallTag {
	CallTag() {}
	int tag() const { return 14; }
};
template<class T, T* P> struct Typed {
	Typed() {}
	int tag() const { return 11; }
};
// The pointer type comes from the declared parameter, including pointee
// qualification and the complete function signature. N remains an integer.
template<int N, const int* P, long long (*F)(short)> struct NullPair {
	NullPair() {}
	int tag() const { return N + 1; }
};
template<int N, int Slot::*A, int Slot::*B, const int* C> struct Mixed {
	Mixed() {}
	int tag() const { return N + 5; }
};
template<const east::Entry* A, west::Entry* const* B, unsigned short** C> struct Links {
	Links() {}
	int tag() const { return 23; }
};
}
int readLinks(const Links<nullptr, nullptr, nullptr>& links) {
	return links.tag();
}
int consume(const DataTag<nullptr>& a, const CallTag<nullptr>& b) {
	return a.tag() + b.tag();
}
int readPair(const NullPair<0, nullptr, nullptr>& pair) {
	return pair.tag();
}
int main() {
	DataTag<nullptr> a;
	DataTag<&Slot::value> b;
	CallTag<nullptr> c;
	CallTag<&Slot::get> d;
	Typed<int, nullptr> typed;
	if (typed.tag() != 11) {
		return 1;
	}
	NullPair<0, nullptr, nullptr> pair;
	Mixed<0, &Slot::value, nullptr, nullptr> mixed;
	Links<nullptr, nullptr, nullptr> links;
	return consume(a, c) + b.tag() + d.tag() == 42 && readPair(pair) == 1 && readLinks(links) == 23 && mixed.tag() == 5 ? 0 : 1;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/null_member.cpp" -o "$workdir/null_member_flash.o"
"$CXX" -std=c++20 -c "$workdir/null_member.cpp" -o "$workdir/null_member_clang.o"
for variant in flash clang; do
	nm --defined-only "$workdir/null_member_$variant.o" | awk '
		$3 ~ /^_Z(7consume|8readPair|9readLinks)/ || ($3 ~ /(7DataTag|7CallTag|8NullPair|5Typed|5Links|5Mixed)/ && $3 ~ /(C[12]Ev|3tagEv)$/) {print $2, $3}
	' | sort > "$workdir/null_member_$variant.txt"
done
test "$(wc -l < "$workdir/null_member_clang.txt")" -eq 19
diff -u "$workdir/null_member_clang.txt" "$workdir/null_member_flash.txt"
"$CXX" -no-pie "$workdir/null_member_flash.o" -o "$workdir/null_member"
"$workdir/null_member"

# The member template prefix participates in substitution numbering. Keep
# the owner fixed while changing U, then change the enclosing specialization.
cat > "$workdir/member_template.cpp" <<'EOF'
namespace {
template<class T> struct Box {
	template<class U> U mix(U input) const { return input + sizeof(T); }
};
int local_mix() {
	Box<int> small;
	Box<long long> large;
	return small.mix(3) + small.mix(static_cast<short>(4)) + large.mix(5);
}
}
namespace control {
struct Plain {
	template<class U> U mix(U input) const & { return input + 1; }
};
}
int main() {
	control::Plain plain;
	return local_mix() + plain.mix(13) == 42 ? 0 : 1;
}
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/member_template.cpp" -o "$workdir/member_template_flash.o"
"$CXX" -std=c++20 -c "$workdir/member_template.cpp" -o "$workdir/member_template_clang.o"
for variant in flash clang; do
	nm --defined-only "$workdir/member_template_$variant.o" | awk '
		$3 ~ /[0-9]mix/ { print ($2 == "t" ? "local" : "external"), $3 }
	' | sort > "$workdir/member_template_$variant.txt"
done
test "$(wc -l < "$workdir/member_template_clang.txt")" -eq 4
diff -u "$workdir/member_template_clang.txt" "$workdir/member_template_flash.txt"
"$CXX" -no-pie "$workdir/member_template_flash.o" -o "$workdir/member_template"
"$workdir/member_template"

# The two Inner destructors must retain their enclosing specialization in
# both definitions and cleanup calls. Named owners use FlashCpp's shared D1.
for scope in named anonymous; do
	ns=named
	qualifier=named::
	prefix=5named
	variant=D1
	if [[ $scope == anonymous ]]; then
		ns=
		qualifier=
		prefix=12_GLOBAL__N_1
		variant=D2
	fi
	cat > "$workdir/nested_dtor.cpp" <<EOF
int destroyed;
namespace $ns {
template<class T> struct Outer {
	struct Inner {
		~Inner() { destroyed += sizeof(T); }
	};
};
int exercise() {
	Outer<int>::Inner first;
	Outer<long long>::Inner second;
	return 0;
}
}
int main() {
	${qualifier}exercise();
	return destroyed == 12 ? 0 : 1;
}
EOF
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/nested_dtor.cpp" -o "$workdir/nested_dtor.o"
	for arg in i x; do
		echo "_ZN${prefix}5OuterI${arg}E5Inner${variant}Ev"
	done > "$workdir/nested_dtor.expected"
	nm "$workdir/nested_dtor.o" | awk -v scope="$scope" '
		$NF ~ /5InnerD[12]Ev$/ {
			if (scope == "anonymous" && $(NF-1) != "t") exit 1
			print $NF
		}
	' | sort > "$workdir/nested_dtor.actual"
	diff -u "$workdir/nested_dtor.expected" "$workdir/nested_dtor.actual"
	"$CXX" -no-pie "$workdir/nested_dtor.o" -o "$workdir/nested_dtor"
	"$workdir/nested_dtor"
done

# A selected partial specialization publishes its own nested owner. Its Inner
# destructors must keep the deduced enclosing arguments (`Pi`, `Px`) instead of
# collapsing onto the pattern owner, in definitions and in cleanup calls.
# clang is the reference for the owner encoding and emits only the shared D2
# body for these inline destructors; FlashCpp keeps its documented shared D1 for
# named owners and local D2 for anonymous ones.
for scope in named anonymous; do
	ns=named
	qualifier=named::
	prefix=5named
	variant=D1
	if [[ $scope == anonymous ]]; then
		ns=
		qualifier=
		prefix=12_GLOBAL__N_1
		variant=D2
	fi
	cat > "$workdir/partial_nested_dtor.cpp" <<EOF
int destroyed;
namespace $ns {
template<class T> struct Outer;
template<class T> struct Outer<T*> {
	struct Inner {
		~Inner() { destroyed += sizeof(T); }
	};
};
int exercise() {
	Outer<int*>::Inner first;
	Outer<long long*>::Inner second;
	return 0;
}
}
int main() {
	${qualifier}exercise();
	return destroyed == 12 ? 0 : 1;
}
EOF
	"$CXX" -std=c++20 -c "$workdir/partial_nested_dtor.cpp" -o "$workdir/partial_nested_dtor_clang.o"
	for arg in Pi Px; do
		if ! nm --defined-only "$workdir/partial_nested_dtor_clang.o" | awk '{print $NF}' | grep -Fxq "_ZN${prefix}5OuterI${arg}E5InnerD2Ev"; then
			echo "clang did not publish the expected ${arg} partial-specialization nested destructor" >&2
			exit 1
		fi
	done
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/partial_nested_dtor.cpp" -o "$workdir/partial_nested_dtor.o"
	for arg in Pi Px; do
		echo "_ZN${prefix}5OuterI${arg}E5Inner${variant}Ev"
	done > "$workdir/partial_nested_dtor.expected"
	nm "$workdir/partial_nested_dtor.o" | awk -v scope="$scope" '
		$NF ~ /5InnerD[12]Ev$/ {
			if (scope == "anonymous" && $(NF-1) != "t") exit 1
			print $NF
		}
	' | sort > "$workdir/partial_nested_dtor.actual"
	diff -u "$workdir/partial_nested_dtor.expected" "$workdir/partial_nested_dtor.actual"
	"$CXX" -no-pie "$workdir/partial_nested_dtor.o" -o "$workdir/partial_nested_dtor"
	"$workdir/partial_nested_dtor"
done

# A nested class of a class-template instantiation must keep the enclosing
# specialization in its constructors. The anonymous-namespace owner is
# translation-unit local, so it publishes only the base-object C2 while the
# named-namespace control keeps FlashCpp's complete-object C1. clang emits C2
# for both inline constructors; the named C1 is the documented control.
# A sizeof(T) side effect makes a collapsed or wrong-variant body observable.
for scope in named anonymous; do
	ns=named
	qualifier=named::
	prefix=5named
	variant=C1
	if [[ $scope == anonymous ]]; then
		ns=
		qualifier=
		prefix=12_GLOBAL__N_1
		variant=C2
	fi
	cat > "$workdir/nested_ctor.cpp" <<EOF
int constructed;
namespace $ns {
template<class T> struct Outer {
	struct Inner {
		Inner() { constructed += sizeof(T); }
	};
};
int exercise() {
	Outer<int>::Inner first;
	Outer<long long>::Inner second;
	return 0;
}
}
int main() {
	${qualifier}exercise();
	return constructed == 12 ? 0 : 1;
}
EOF
	"$CXX" -std=c++20 -c "$workdir/nested_ctor.cpp" -o "$workdir/nested_ctor_clang.o"
	for arg in i x; do
		if ! nm --defined-only "$workdir/nested_ctor_clang.o" | awk '{print $NF}' | grep -Fxq "_ZN${prefix}5OuterI${arg}E5InnerC2Ev"; then
			echo "clang did not publish the expected ${arg} nested constructor" >&2
			exit 1
		fi
	done
	if [[ $scope == anonymous ]] && ! nm "$workdir/nested_ctor_clang.o" | awk '$NF ~ /5InnerC2Ev$/ { if ($(NF-1) != "t") exit 1 }'; then
		echo "clang did not give the anonymous nested constructors local binding" >&2
		exit 1
	fi
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/nested_ctor.cpp" -o "$workdir/nested_ctor.o"
	for arg in i x; do
		echo "_ZN${prefix}5OuterI${arg}E5Inner${variant}Ev"
	done > "$workdir/nested_ctor.expected"
	nm "$workdir/nested_ctor.o" | awk -v scope="$scope" '
		$NF ~ /5InnerC[12]Ev$/ {
			if (scope == "anonymous" && $(NF-1) != "t") exit 1
			print $NF
		}
	' | sort > "$workdir/nested_ctor.actual"
	diff -u "$workdir/nested_ctor.expected" "$workdir/nested_ctor.actual"
	readelf -rW "$workdir/nested_ctor.o" | grep -oE '_Z[A-Za-z0-9_]+' | sort -u > "$workdir/nested_ctor_relocs.txt"
	comm -23 <(sort -u "$workdir/nested_ctor.expected") "$workdir/nested_ctor_relocs.txt" > "$workdir/nested_ctor_missing_relocs.txt"
	if [ -s "$workdir/nested_ctor_missing_relocs.txt" ]; then
		echo "FlashCpp nested constructor calls do not relocate against the canonical symbols:" >&2
		cat "$workdir/nested_ctor_missing_relocs.txt" >&2
		exit 1
	fi
	"$CXX" -no-pie "$workdir/nested_ctor.o" -o "$workdir/nested_ctor"
	"$workdir/nested_ctor"
done

# Anonymous class RTTI and vtables must have the same names and local binding
# as clang, so identical class spellings in separate TUs cannot be merged.
cat > "$workdir/vtable_expected.txt" <<'EOF'
d _ZTIN12_GLOBAL__N_16WidgetE
d _ZTVN12_GLOBAL__N_16WidgetE
r _ZTSN12_GLOBAL__N_16WidgetE
EOF
sort -o "$workdir/vtable_expected.txt" "$workdir/vtable_expected.txt"
for source in first second; do
	fixture="$SCRIPT_DIR/multi_tu/anonymous_namespace_vtables_ret42/$source.cpp"
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$fixture" -o "$workdir/vtable_flash.o"
	"$CXX" -std=c++20 -c "$fixture" -o "$workdir/vtable_clang.o"
	for variant in flash clang; do
		nm --defined-only "$workdir/vtable_$variant.o" | awk '$3 ~ /^_ZT[VIS]/ {print $2, $3}' | sort > "$workdir/vtable_$variant.txt"
	done
	diff -u "$workdir/vtable_expected.txt" "$workdir/vtable_clang.txt"
	diff -u "$workdir/vtable_expected.txt" "$workdir/vtable_flash.txt"
done

# FlashCpp exposes typeid as a descriptor pointer. Compare the descriptors
# through libstdc++ so pointer inequality alone cannot mask equal type names.
for unit in first second; do
	cat > "$workdir/rtti_$unit.cpp" <<EOF
namespace {
struct Base { int value; };
struct Derived : Base { long extra; };
}
struct Shared { int value; };
const void* ${unit}Base() { return typeid(Base); }
const void* ${unit}Derived() { return typeid(Derived); }
const void* ${unit}Pointer() { return typeid(Base*); }
const void* ${unit}Shared() { return typeid(Shared); }
EOF
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/rtti_$unit.cpp" -o "$workdir/rtti_$unit.o"
	# Symbol sizes include the terminator and only local names get the marker.
	for code in N12_GLOBAL__N_14BaseE N12_GLOBAL__N_17DerivedE PN12_GLOBAL__N_14BaseE 6Shared; do
		size=$(nm -S --defined-only "$workdir/rtti_$unit.o" | awk -v sym="_ZTS$code" '$4 == sym {print $2}')
		expected=$(printf '%016x' "$((${#code} + 1))")
		if [[ "$code" != 6Shared ]]; then
			expected=$(printf '%016x' "$((${#code} + 2))")
		fi
		if [[ "$size" != "$expected" ]]; then
			echo "Unexpected _ZTS$code size: $size (expected $expected)" >&2
			exit 1
		fi
	done
done
cat > "$workdir/rtti_compare.cpp" <<'EOF'
#include <cstring>
#include <typeinfo>
const void* firstBase();
const void* secondBase();
const void* firstDerived();
const void* secondDerived();
const void* firstPointer();
const void* secondPointer();
const void* firstShared();
const void* secondShared();

const std::type_info& info(const void* ptr) {
	return *static_cast<const std::type_info*>(ptr);
}
bool distinct(const void* a, const void* b, const char* name) {
	return info(a) != info(b) && info(b) != info(a) &&
		std::strcmp(info(a).name(), name) == 0 && std::strcmp(info(b).name(), name) == 0;
}
int main() {
	if (!distinct(firstBase(), secondBase(), "N12_GLOBAL__N_14BaseE")) return 1;
	if (!distinct(firstDerived(), secondDerived(), "N12_GLOBAL__N_17DerivedE")) return 2;
	if (!distinct(firstPointer(), secondPointer(), "PN12_GLOBAL__N_14BaseE")) return 3;
	if (info(firstBase()) != info(firstBase())) return 4;
	if (info(firstShared()) != info(secondShared())) return 5;
	return 0;
}
EOF
"$CXX" -std=c++20 -stdlib=libstdc++ -no-pie "$workdir/rtti_compare.cpp" "$workdir/rtti_first.o" "$workdir/rtti_second.o" -o "$workdir/rtti_compare"
"$workdir/rtti_compare"

# FlashCpp uses private secondary-vtable symbols for multiple inheritance.
# Each must be local even when a relocation precedes its definition.
for source in first second; do
	fixture="$SCRIPT_DIR/multi_tu/anonymous_namespace_secondary_vtables_ret42/$source.cpp"
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$fixture" -o "$workdir/secondary.o"
	nm --defined-only "$workdir/secondary.o" | awk '
		$3 ~ /^\$flash\$vtable\$/ { if ($2 != "d") exit 1; count++ }
		END { if (count == 0) exit 1 }
	'
done

# Both Widget and Right have the same leaf spelling and subobject offset.
# Check the complete and base identities independently of the private prefix.
for scope in east west; do
	echo "namespace $scope {"
	cat "$SCRIPT_DIR/multi_tu/anonymous_namespace_secondary_vtables_ret42/first.cpp"
	echo
	echo '}'
done > "$workdir/secondary_owners.cpp"
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/secondary_owners.cpp" -o "$workdir/secondary_owners.o"
for scope in east west; do
	owner="_ZTVN4${scope}12_GLOBAL__N_16WidgetE"
	base="_ZTVN4${scope}12_GLOBAL__N_15RightE"
	echo "d \$flash\$vtable\$${#owner}$owner\$8\$${#base}$base"
done > "$workdir/secondary_expected.txt"
nm "$workdir/secondary_owners.o" | awk '$NF ~ /^\$flash\$vtable\$/ {print $(NF-1), $NF}' | sort > "$workdir/secondary_actual.txt"
diff -u "$workdir/secondary_expected.txt" "$workdir/secondary_actual.txt"

# Nested and class-template owners must use their complete canonical names for
# vtables and RTTI in both translation units.
cat > "$workdir/vtable_owners_expected.txt" <<'EOF'
d _ZTIN12_GLOBAL__N_13BoxIiEE
d _ZTIN12_GLOBAL__N_15Outer5InnerE
d _ZTIN5named12_GLOBAL__N_15Owner5InnerE
d _ZTIN9same_left12_GLOBAL__N_15Owner5InnerE
d _ZTIN10same_right12_GLOBAL__N_15Owner5InnerE
d _ZTIN12_GLOBAL__N_112_GLOBAL__N_15ShapeIiEE
d _ZTVN12_GLOBAL__N_13BoxIiEE
d _ZTVN12_GLOBAL__N_15Outer5InnerE
d _ZTVN5named12_GLOBAL__N_15Owner5InnerE
d _ZTVN9same_left12_GLOBAL__N_15Owner5InnerE
d _ZTVN10same_right12_GLOBAL__N_15Owner5InnerE
d _ZTVN12_GLOBAL__N_112_GLOBAL__N_15ShapeIiEE
r _ZTSN12_GLOBAL__N_13BoxIiEE
r _ZTSN12_GLOBAL__N_15Outer5InnerE
r _ZTSN5named12_GLOBAL__N_15Owner5InnerE
r _ZTSN9same_left12_GLOBAL__N_15Owner5InnerE
r _ZTSN10same_right12_GLOBAL__N_15Owner5InnerE
r _ZTSN12_GLOBAL__N_112_GLOBAL__N_15ShapeIiEE
EOF
sort -o "$workdir/vtable_owners_expected.txt" "$workdir/vtable_owners_expected.txt"
for source in first second; do
	fixture="$SCRIPT_DIR/multi_tu/anonymous_namespace_vtable_owners_ret42/$source.cpp"
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$fixture" -o "$workdir/owners_flash.o"
	"$CXX" -std=c++20 -c "$fixture" -o "$workdir/owners_clang.o"
	for variant in flash clang; do
		nm --defined-only "$workdir/owners_$variant.o" | awk '$3 ~ /^_ZT[VIS]/ {print $2, $3}' | sort > "$workdir/owners_$variant.txt"
	done
	diff -u "$workdir/vtable_owners_expected.txt" "$workdir/owners_clang.txt"
	diff -u "$workdir/vtable_owners_expected.txt" "$workdir/owners_flash.txt"
done

# Anonymous-namespace data symbols carry the same translation-unit identity as
# the namespace declarations that own them. Check plain, nested, named-inside-
# anonymous, and repeated declarations across translation units, plus spellings that merely
# contain the ABI's anonymous-namespace marker. The second object deliberately
# repeats the anonymous data names so a relocatable link catches global binding.
cat > "$workdir/data_first.cpp" <<'EOF'
namespace {
int anon_value = 1;
const char* text = "first";
const int& reference = 21;
namespace inner { int inner_value = 2; }
namespace { int nested_value = 3; }
}
namespace named { namespace { int named_value = 4; } }
int ordinary = 5;
int ordinary_GLOBAL__N_1 = 6;
int read_anon_value_first() { return anon_value; }
const char* read_text_first() { return text; }
int read_reference_first() { return reference; }
int read_inner_value_first() { return inner::inner_value; }
int read_nested_value_first() { return nested_value; }
int read_named_value_first() { return named::named_value; }
EOF

cat > "$workdir/data_second.cpp" <<'EOF'
namespace {
int anon_value = 7;
const char* text = "second";
const int& reference = 23;
namespace inner { int inner_value = 8; }
namespace { int nested_value = 9; }
}
namespace named { namespace { int named_value = 10; } }
int read_anon_value_second() { return anon_value; }
const char* read_text_second() { return text; }
int read_reference_second() { return reference; }
int read_inner_value_second() { return inner::inner_value; }
int read_nested_value_second() { return nested_value; }
int read_named_value_second() { return named::named_value; }
EOF

for source in first second; do
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/data_$source.cpp" -o "$workdir/data_flash_$source.o"
	"$CXX" -std=c++20 -c "$workdir/data_$source.cpp" -o "$workdir/data_clang_$source.o"
	for variant in flash clang; do
		# Clang can fold the source-level reference away; check FlashCpp's slot separately below.
		nm --defined-only "$workdir/data_${variant}_${source}.o" | awk '$2 ~ /^[bBdD]$/ && $3 !~ /^\.gref\./ && $3 !~ /^_ZGR/ && $3 != "_ZN12_GLOBAL__N_19referenceE" {print $2, $3}' | sort > "$workdir/data_${variant}_${source}.txt"
	done
	diff -u "$workdir/data_clang_${source}.txt" "$workdir/data_flash_${source}.txt"
done

for symbol in \
	'_ZN12_GLOBAL__N_110anon_valueE' \
	'_ZN12_GLOBAL__N_14textE' \
	'_ZN12_GLOBAL__N_15inner11inner_valueE' \
	'_ZN12_GLOBAL__N_112_GLOBAL__N_112nested_valueE' \
	'_ZN5named12_GLOBAL__N_111named_valueE'; do
	if ! grep -Fxq "d $symbol" "$workdir/data_flash_first.txt"; then
		echo "anonymous-namespace data symbol is missing or not local: $symbol" >&2
		exit 1
	fi
done
nm --defined-only "$workdir/data_flash_first.o" | awk '$2 == "d" && $3 == "_ZN12_GLOBAL__N_19referenceE" { count++ } END { if (count != 1) exit 1 }'
grep -Fxq 'D ordinary' "$workdir/data_flash_first.txt"
grep -Fxq 'D ordinary_GLOBAL__N_1' "$workdir/data_flash_first.txt"
nm --defined-only "$workdir/data_flash_first.o" | awk '$2 == "d" && $3 == ".gref.0" { count++ } END { if (count != 1) exit 1 }'
nm --defined-only "$workdir/data_flash_first.o" | awk '$2 == "r" && $3 == ".gstr.0" { count++ } END { if (count != 1) exit 1 }'
"$CXX" -r "$workdir/data_flash_first.o" "$workdir/data_flash_second.o" -o "$workdir/data_merged.o"

# Virtual-base dispatch tables use per-TU owner indices in their names. The
# source offset stays zero in both objects, but the padding size changes the
# virtual-base offset stored in each table. Keep both local definitions at link.
cat > "$workdir/vbase_first.cpp" <<'EOF'
namespace {
struct Root { int value; };
struct Base : virtual Root { Base() { value = 5; } };
struct Padding { char bytes[8]; };
struct Derived : Base, Padding { Derived() = default; };
}
extern "C" int read_vbase_first() { Derived value; return value.value; }
EOF

cat > "$workdir/vbase_second.cpp" <<'EOF'
namespace {
struct Root { int value; };
struct Base : virtual Root { Base() { value = 7; } };
struct Padding { char bytes[64]; };
struct Derived : Base, Padding { Derived() = default; };
}
extern "C" int read_vbase_second() { Derived value; return value.value; }
EOF

for source in first second; do
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/vbase_$source.cpp" -o "$workdir/vbase_flash_$source.o"
	nm --defined-only "$workdir/vbase_flash_$source.o" | awk '$3 ~ /^__flashcpp_vbase_table_/ { print $3 }' | sort > "$workdir/vbase_names_$source.txt"
	nm --defined-only "$workdir/vbase_flash_$source.o" | awk '$3 ~ /^__flashcpp_vbase_table_/ { if ($2 != "r") exit 1; count++ } END { if (count != 2) exit 1 }'
done
diff -u "$workdir/vbase_names_first.txt" "$workdir/vbase_names_second.txt"
"$CXX" -r "$workdir/vbase_flash_first.o" "$workdir/vbase_flash_second.o" -o "$workdir/vbase_merged.o"
nm --defined-only "$workdir/vbase_merged.o" | awk '$3 ~ /^__flashcpp_vbase_table_/ { if ($2 != "r") exit 1; count++ } END { if (count != 4) exit 1 }'

# Static data members inherit the internal linkage of their anonymous-namespace
# class owner. Their compatibility spellings remain outside this check; assert
# that same-named Owner members under distinct published owners are local.
cat > "$workdir/static_member_data.cpp" <<'EOF'
namespace {
namespace left { struct Owner { static int slot; }; int Owner::slot = 11; }
namespace right { struct Owner { static int slot; }; int Owner::slot = 13; }
struct VirtualOwner { virtual int call(); };
int VirtualOwner::call() { return 1; }
int (VirtualOwner::*virtual_call)() = &VirtualOwner::call;
}
int read_left_slot() { return left::Owner::slot; }
int read_right_slot() { return right::Owner::slot; }
EOF
"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/static_member_data.cpp" -o "$workdir/static_member_flash.o"
"$CXX" -std=c++20 -c "$workdir/static_member_data.cpp" -o "$workdir/static_member_clang.o"
for variant in flash clang; do
	object="$workdir/static_member_${variant}.o"
	nm --defined-only "$object" | awk '
	$2 ~ /^[bBdD]$/ && $3 ~ /slot/ {
		if ($2 !~ /^[bd]$/) exit 1
		count++
	}
	END { if (count != 2) exit 1 }
'
done
nm --defined-only "$workdir/static_member_flash.o" | awk '$3 ~ /^__flash_mfp_/ { if ($2 !~ /^[bdr]$/) exit 1; count++ } END { if (count == 0) exit 1 }'

echo "Anonymous-namespace ABI corpus: members, data, vtables and RTTI checked; pointer NTTP special members stay distinct"
