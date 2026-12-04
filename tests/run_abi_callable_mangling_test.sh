#!/usr/bin/env bash
# Byte-for-byte Itanium ABI corpus for callable and structured signatures.
# FlashCpp and clang++ must emit the same defined _Z symbols for this source;
# in addition the symbols are checked against fixed clang names so a shared
# drift in both toolchains cannot hide a regression.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_abi_callable_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
namespace abi {
struct Owner {
	char small;
	long long wide;
	int method(short);
	int qualified(unsigned int, double) const & noexcept;
};

using PlainFunction = int(int);
using NoexceptFunction = long(long long, double) noexcept;
using FunctionReference = int (&)(unsigned short);
using DoublePointer = int (**)(int);
using NestedCall = int (*(*)(short))(long);
using MemberObject = int Owner::*;
using MemberFunction = int (Owner::*)(short);
using QualifiedMemberFunction = int (Owner::*)(unsigned int, double) const & noexcept;
using StructuredReturn = long long* (Owner::*)(unsigned short);
using DeepCall = int(********************************)(long long);
}

void plain_function(abi::PlainFunction) {}
void noexcept_function(abi::NoexceptFunction) {}
void function_reference(abi::FunctionReference) {}
void double_pointer(abi::DoublePointer) {}
void nested_call(abi::NestedCall) {}
void member_object(abi::MemberObject) {}
void member_function(abi::MemberFunction) {}
void qualified_member_function(abi::QualifiedMemberFunction) {}
void structured_return(abi::StructuredReturn) {}
void repeated_function(int (*)(abi::Owner), int (*)(abi::Owner)) {}
void repeated_member(int (abi::Owner::*)(short), int (abi::Owner::*)(short)) {}
void repeated_object(int abi::Owner::*, abi::Owner) {}
void deep_call(abi::DeepCall) {}
EOF

cat > "$workdir/expected.txt" <<'EOF'
_Z11nested_callPFPFilEsE
_Z13member_objectMN3abi5OwnerEi
_Z14double_pointerPPFiiE
_Z14plain_functionPFiiE
_Z9deep_callPPPPPPPPPPPPPPPPPPPPPPPPPPPPPPPPFixE
_Z15member_functionMN3abi5OwnerEFisE
_Z15repeated_memberMN3abi5OwnerEFisES2_
_Z15repeated_objectMN3abi5OwnerEiS0_
_Z17noexcept_functionPDoFlxdE
_Z17repeated_functionPFiN3abi5OwnerEES2_
_Z17structured_returnMN3abi5OwnerEFPxtE
_Z18function_referenceRFitE
_Z25qualified_member_functionMN3abi5OwnerEKDoFijdRE
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

nm -g --defined-only "$workdir/flash.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/flash.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "T" && $3 ~ /^_Z/ {print $3}' | sort -u > "$workdir/clang.txt"
sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"

if ! diff -u "$workdir/expected.sorted.txt" "$workdir/clang.txt"; then
	echo "clang output drifted from the recorded ABI corpus" >&2
	exit 1
fi
if ! diff -u "$workdir/expected.sorted.txt" "$workdir/flash.txt"; then
	echo "FlashCpp callable symbols differ from clang byte-for-byte" >&2
	exit 1
fi

echo "Itanium callable ABI corpus: $(wc -l < "$workdir/expected.sorted.txt") symbols match clang"
