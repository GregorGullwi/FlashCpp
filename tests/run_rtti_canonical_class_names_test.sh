#!/usr/bin/env bash
# Byte-for-byte Itanium RTTI corpus for canonical class names. FlashCpp and
# clang++ must emit the same _ZTS name bytes and the same _ZTI descriptor bytes
# and relocations for a plain class, a namespace-scope class-template
# specialization, a member-owned nested class, and pointer/member-pointer
# controls. The names are pinned so shared toolchain drift cannot hide a change.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"

workdir="$(mktemp -d /tmp/opencode/flashcpp_rtti_class_names_XXXXXX)"
trap 'rm -rf "$workdir"' EXIT

cat > "$workdir/corpus.cpp" <<'EOF'
#include <typeinfo>
namespace rtti_corpus {
struct Plain { int value; };
template<class T> struct Box { T value; };
struct Owner { struct Inner { long value; }; };
}
void use_plain() { (void)typeid(rtti_corpus::Plain); }
void use_box() { (void)typeid(rtti_corpus::Box<long long>); }
void use_inner() { (void)typeid(rtti_corpus::Owner::Inner); }
void use_int_ptr() { (void)typeid(int*); }
void use_member_ptr() { (void)typeid(int rtti_corpus::Plain::*); }
EOF

cat > "$workdir/expected.txt" <<'EOF'
_ZTSN11rtti_corpus5PlainE
_ZTIN11rtti_corpus5PlainE
_ZTSN11rtti_corpus3BoxIxEE
_ZTIN11rtti_corpus3BoxIxEE
_ZTSN11rtti_corpus5Owner5InnerE
_ZTIN11rtti_corpus5Owner5InnerE
_ZTSMN11rtti_corpus5PlainEi
_ZTIMN11rtti_corpus5PlainEi
EOF

"$FLASHCPP" --log-level=1 -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/flash.o"
"$CXX" -std=c++20 -c "$workdir/corpus.cpp" -o "$workdir/clang.o"

sort -u "$workdir/expected.txt" > "$workdir/expected.sorted.txt"
nm -g --defined-only "$workdir/flash.o" | awk '$2 == "V" && $3 ~ /^_ZT[IS]/ {print $3}' | sort -u > "$workdir/flash.names.txt"
nm -g --defined-only "$workdir/clang.o" | awk '$2 == "V" && $3 ~ /^_ZT[IS]/ {print $3}' | sort -u > "$workdir/clang.names.txt"

if ! comm -12 "$workdir/expected.sorted.txt" "$workdir/clang.names.txt" | diff -u "$workdir/expected.sorted.txt" -; then
	echo "clang RTTI names drifted from the recorded corpus" >&2
	exit 1
fi
if ! comm -12 "$workdir/expected.sorted.txt" "$workdir/flash.names.txt" | diff -u "$workdir/expected.sorted.txt" -; then
	echo "FlashCpp class RTTI names differ from clang byte-for-byte" >&2
	exit 1
fi
if grep -q '\$' "$workdir/flash.names.txt"; then
	echo "FlashCpp emitted a proprietary \$hash RTTI name" >&2
	exit 1
fi
python3 - "$workdir/flash.o" "$workdir/clang.o" "$workdir/expected.sorted.txt" <<'PY'
import re
import subprocess
import sys
from pathlib import Path

flash_obj, clang_obj, expected_path = sys.argv[1:]
expected = set(Path(expected_path).read_text().split())
work = Path(flash_obj).parent


def section_names(obj):
    sections = {}
    out = subprocess.check_output(['readelf', '-SW', obj], text=True)
    for line in out.splitlines():
        match = re.match(r'\s*\[\s*(\d+)\]\s+(\S+)', line)
        if match and int(match.group(1)) != 0:
            sections[int(match.group(1))] = match.group(2)
    return sections


def dump_sections(obj, sections, indices):
    data = {}
    for index in indices:
        name = sections[index]
        path = work / ('section_%s_%d.bin' % (Path(obj).name, index))
        subprocess.check_call(['objcopy', '--dump-section', '%s=%s' % (name, path), obj])
        data[name] = path.read_bytes()
    return data


def read_relocations(obj, sections):
    relocs = {}
    current = None
    out = subprocess.check_output(['readelf', '-rW', obj], text=True)
    for line in out.splitlines():
        header = re.match(r"Relocation section '([^']+)'", line)
        if header:
            current = '.' + header.group(1)[6:] if header.group(1).startswith('.rela.') else None
            relocs.setdefault(current, [])
            continue
        parts = line.split()
        if current is None or len(parts) < 6 or not re.fullmatch(r'[0-9a-f]+', parts[0]):
            continue
        sign = 1 if parts[-2] == '+' else -1
        addend = sign * int(parts[-1], 16)
        relocs[current].append((int(parts[0], 16), parts[2], parts[4], addend))
    return relocs


def describe(obj, names):
    sections = section_names(obj)
    found = []
    out = subprocess.check_output(['readelf', '-sW', obj], text=True)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 8 or not parts[0].endswith(':') or not parts[6].isdigit():
            continue
        if parts[7] in names:
            found.append((parts[7], int(parts[1], 16), int(parts[2]), int(parts[6])))
    data = dump_sections(obj, sections, sorted({entry[3] for entry in found}))
    relocs = read_relocations(obj, sections)
    symbols = {}
    for name, value, size, index in found:
        section_name = sections[index]
        raw = data[section_name][value:value + size]
        rel = sorted((offset - value, kind, sym, addend)
                     for offset, kind, sym, addend in relocs.get(section_name, [])
                     if value <= offset < value + size)
        symbols[name] = (raw, rel)
    return symbols

flash = describe(flash_obj, expected)
clang = describe(clang_obj, expected)
if set(flash) != expected or set(clang) != expected:
    missing = sorted(expected - set(flash)), sorted(expected - set(clang))
    sys.exit('RTTI descriptor symbols missing (flash, clang): %r' % (missing,))
for name in sorted(expected):
    if flash[name] != clang[name]:
        sys.exit('RTTI bytes differ for %s\n  flash: %r\n  clang: %r' % (name, flash[name], clang[name]))

# clang leaves the runtime-provided int* type_info undefined; pin FlashCpp's
# own pointer control against the canonical pointer descriptor layout instead.
pointer = describe(flash_obj, {'_ZTSPi', '_ZTIPi'})
if pointer['_ZTSPi'][0] != b'Pi\x00':
    sys.exit('pointer control _ZTSPi bytes drifted: %r' % (pointer['_ZTSPi'][0],))
expected_pointer_relocs = [
    (0, 'R_X86_64_64', '_ZTVN10__cxxabiv119__pointer_type_infoE', 16),
    (8, 'R_X86_64_64', '_ZTSPi', 0),
    (24, 'R_X86_64_64', '_ZTIi', 0),
]
if pointer['_ZTIPi'][1] != expected_pointer_relocs:
    sys.exit('pointer control _ZTIPi relocations drifted: %r' % (pointer['_ZTIPi'][1],))
print('Canonical class RTTI corpus: %d _ZTS/_ZTI symbols byte-for-byte identical' % len(expected))
PY

echo "Canonical class RTTI corpus: names, name strings, descriptors and relocations match clang"
