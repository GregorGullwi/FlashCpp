#!/usr/bin/env bash
# Anonymous class RTTI and vtables must have the same names and local binding
# as clang, so identical class spellings in separate TUs cannot be merged.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
FLASHCPP="${1:-$REPO_ROOT/x64/Debug/FlashCpp}"
CXX="${CXX:-clang++}"
workdir="$(mktemp -d "${TMPDIR:-/tmp}/flashcpp_itanium_anonymous_vtable_XXXXXX")"
trap 'rm -rf "$workdir"' EXIT

for source in first second; do
	fixture="$SCRIPT_DIR/multi_tu/anonymous_namespace_vtables_ret42/$source.cpp"
	"$FLASHCPP" --log-level=1 -std=c++20 -c "$fixture" -o "$workdir/flash.o"
	"$CXX" -std=c++20 -c "$fixture" -o "$workdir/clang.o"
	for variant in flash clang; do
		nm --defined-only "$workdir/$variant.o" | awk '$3 ~ /^_ZT[VIS]/ {print $2, $3}' | sort > "$workdir/$variant.txt"
	done
	cat > "$workdir/expected.txt" <<'EOF'
d _ZTIN12_GLOBAL__N_16WidgetE
d _ZTVN12_GLOBAL__N_16WidgetE
r _ZTSN12_GLOBAL__N_16WidgetE
EOF
	sort -o "$workdir/expected.txt" "$workdir/expected.txt"
	diff -u "$workdir/expected.txt" "$workdir/clang.txt"
	diff -u "$workdir/expected.txt" "$workdir/flash.txt"
done
