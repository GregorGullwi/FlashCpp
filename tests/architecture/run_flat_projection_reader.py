"""Static inventory of flat pointer/array projection reads under src/.

Counts TypeSpecifierNode flat accessors, alias readers, and CanonicalTypeDesc
flat field reads. Per-file baseline may only ratchet downward.
"""
from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
BASELINE = ROOT / "tests/migration_counters/flat_projection_reader_baseline.tsv"

ALLOWLIST_FILES = frozenset({
	"src/CanonicalTypeAdapter.h",
	"src/AstNodeTypes_DeclNodes.h",
})

METHOD_PATTERNS = [
	re.compile(r"\bpointer_levels\s*\(\s*\)"),
	re.compile(r"\barray_dimensions\s*\(\s*\)"),
	re.compile(r"\bis_pointer\s*\(\s*\)"),
	re.compile(r"\bpointer_depth\s*\(\s*\)"),
	re.compile(r"\barray_size\s*\(\s*\)"),
	re.compile(r"\barray_dimension_count\s*\(\s*\)"),
	re.compile(r"\blegacy_declarator_pointer_wrappers\s*\(\s*\)"),
	re.compile(r"\bwithout_innermost_legacy_pointer_wrapper\s*\(\s*\)"),
]

DESC_FIELD_PATTERNS = [
	re.compile(r"\.pointer_levels\b(?!\s*\()"),
	re.compile(r"\.array_dimensions\b(?!\s*\()"),
]

# DeclarationNode::array_dimensions() holds bound expressions, not the projection.
# The receiver can be spelled through '.' or '->'; both are bound-expression reads.
DECL_ARRAY_DIMENSION_RECEIVERS = re.compile(
	r"(?<![.\w])"
	r"(?:decl(?:_node|aration)?|var_decl|qualified_var|member_decl|param_decl|"
	r"global_decl|field_decl|binding_decl|enumerator_decl|catch_decl)"
	r"\s*(?:\.|->)\s*array_dimensions\s*\(",
)

TYPE_SPEC_RECEIVERS = re.compile(
	r"(?<![.\w])"
	r"(?:type(?:_node|_spec(?:ifier)?|_specifier_node)?|element_type|operand_type|"
	r"member_type|lhs|rhs|first|second|syntax|spec|materialized|projected|"
	r"normalized_lhs|normalized_rhs|target_type|base_type|array_type|param_type|"
	r"declared_type|type_spec|type1|type2|current|candidate|bound_spec|"
	r"element_desc|destination_desc|source_desc|conversion_return_type)"
	r"\s*\.\s*array_dimensions\s*\(",
)

# Named spelling / diagnostic sites (function-local allowlists). Function spans
# are resolved from their signature so an edit above the function cannot move
# its reads out of the allowlist.
FUNCTION_ALLOWLIST_SIGNATURES: dict[str, tuple[str, ...]] = {
	"src/Parser_Expr_QualLookup.cpp": (
		"bool Parser::are_types_compatible(const TypeSpecifierNode& type1, const TypeSpecifierNode& type2) const {",
		"std::string Parser::type_to_string(const TypeSpecifierNode& type) const {",
	),
}
# Sites that are not whole functions keep their reviewed line spans.
LITERAL_ALLOWLIST_SPANS: dict[str, list[tuple[int, int]]] = {
	"src/IrGenerator_Visitors_Decl.cpp": [(411, 412)],  # debug FLASH_LOG loop
}


def strip_c_comments(text: str) -> str:
	out: list[str] = []
	index = 0
	length = len(text)
	while index < length:
		if text[index:index + 2] == "//":
			while index < length and text[index] != "\n":
				index += 1
			continue
		if text[index:index + 2] == "/*":
			index += 2
			while index < length and text[index:index + 2] != "*/":
				index += 1
			index = min(index + 2, length)
			continue
		out.append(text[index])
		index += 1
	return "".join(out)


def is_template_type_arg_field_init(line: str) -> bool:
	stripped = line.strip()
	if "TemplateTypeArg" not in stripped and "template type argument" not in stripped.lower():
		return False
	return bool(re.search(r"\b(?:pointer_depth|array_dimensions|pointer_levels)\b", stripped)) and (
		";" in stripped or "=" in stripped
	) and not re.search(r"\(\s*\)", stripped)


def is_struct_field_declaration(line: str) -> bool:
	stripped = line.strip()
	if re.search(r"\b(?:pointer_levels|array_dimensions)\s*\(\s*\)", stripped):
		return False
	return bool(re.search(r"\b(?:pointer_levels|array_dimensions)\s*;", stripped))


def function_allowlist_span(stripped_content: str, signature: str) -> tuple[int, int]:
	"""Line span of a signature through its matching closing brace."""
	start = stripped_content.find(signature)
	if start < 0:
		raise SystemExit(f"Missing allowlisted function signature: {signature}")
	brace = stripped_content.find("{", start)
	depth = 0
	quote = None
	index = brace
	while index < len(stripped_content):
		char = stripped_content[index]
		if quote is not None:
			if char == "\\":
				index += 2
				continue
			if char == quote:
				quote = None
		elif char in ('"', "'"):
			quote = char
		elif char == "{":
			depth += 1
		elif char == "}":
			depth -= 1
			if depth == 0:
				return (stripped_content.count("\n", 0, start) + 1, stripped_content.count("\n", 0, index) + 1)
		index += 1
	raise SystemExit(f"Unterminated allowlisted function: {signature}")


def collect_projection_reads(rel_path: str, content: str) -> list[tuple[int, str, str]]:
	"""Return (line, stripped source text, matched pattern) for every counted read."""
	if rel_path in ALLOWLIST_FILES:
		return []
	stripped_content = strip_c_comments(content)
	allowlist_spans = list(LITERAL_ALLOWLIST_SPANS.get(rel_path, ()))
	for signature in FUNCTION_ALLOWLIST_SIGNATURES.get(rel_path, ()):
		allowlist_spans.append(function_allowlist_span(stripped_content, signature))
	# Match the spelling helper itself so edits above it cannot hide adjacent reads.
	excluded = range(0)
	if rel_path == "src/AstNodeTypes.cpp":
		match = re.search(r"^static std::string readableFunctionDeclarator\([^{;]*\)\s*\{.*?^}", stripped_content, re.M | re.S)
		if match:
			first = stripped_content.count("\n", 0, match.start()) + 1
			excluded = range(first, first + match.group().count("\n") + 1)
	lines = stripped_content.splitlines()
	reads: list[tuple[int, str, str]] = []
	for line_no, line in enumerate(lines, start=1):
		if line_no in excluded or any(start <= line_no <= end for start, end in allowlist_spans):
			continue
		if is_template_type_arg_field_init(line) or is_struct_field_declaration(line):
			continue
		if "array_dimensions()" in line:
			if DECL_ARRAY_DIMENSION_RECEIVERS.search(line):
				continue
			if not TYPE_SPEC_RECEIVERS.search(line) and re.search(
				r"\.\s*array_dimensions\s*\(", line
			):
				receiver = line.split("array_dimensions", 1)[0].rstrip()
				if re.search(r"\bdecl", receiver, re.IGNORECASE):
					continue
		for pattern in METHOD_PATTERNS:
			for _ in pattern.findall(line):
				reads.append((line_no, line, pattern.pattern))
		for pattern in DESC_FIELD_PATTERNS:
			for _ in pattern.findall(line):
				reads.append((line_no, line, pattern.pattern))
	return reads


def count_projection_reads(rel_path: str, content: str) -> int:
	return len(collect_projection_reads(rel_path, content))


def scan_reads(root: pathlib.Path | None = None) -> dict[str, list[tuple[int, str, str]]]:
	source_dir = ROOT / "src" if root is None else root / "src"
	reads: dict[str, list[tuple[int, str, str]]] = {}
	for path in sorted(source_dir.rglob("*")):
		if path.suffix not in {".cpp", ".h", ".hpp"}:
			continue
		rel = path.relative_to(root if root is not None else ROOT).as_posix()
		reads[rel] = collect_projection_reads(rel, path.read_text(encoding="utf-8", errors="replace"))
	return reads


def scan_src(root: pathlib.Path | None = None) -> dict[str, int]:
	return {rel: len(items) for rel, items in scan_reads(root).items()}


def load_baseline() -> dict[str, int]:
	if not BASELINE.is_file():
		return {}
	baseline: dict[str, int] = {}
	for raw in BASELINE.read_text(encoding="utf-8").splitlines():
		line = raw.strip()
		if not line or line.startswith("#"):
			continue
		parts = line.split("\t")
		if len(parts) != 2:
			raise SystemExit(f"Malformed baseline line: {raw}")
		baseline[parts[0]] = int(parts[1])
	return baseline


def write_baseline(counts: dict[str, int]) -> None:
	rows = [f"{path}\t{count}" for path, count in sorted(counts.items()) if count > 0]
	BASELINE.parent.mkdir(parents=True, exist_ok=True)
	BASELINE.write_text("\n".join(rows) + ("\n" if rows else ""), encoding="utf-8")


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--update-baseline", action="store_true")
	options = parser.parse_args()
	counts = scan_src()
	nonzero = {path: count for path, count in counts.items() if count > 0}
	total = sum(nonzero.values())
	print(f"Flat projection reader inventory: total={total} files_with_reads={len(nonzero)}")
	if options.update_baseline:
		write_baseline(counts)
		print(f"Baseline updated: {BASELINE}")
		return 0
	baseline = load_baseline()
	if not baseline:
		print(f"ERROR: missing baseline {BASELINE}", file=sys.stderr)
		return 1
	failed = False
	improved: list[str] = []
	for path, base_count in sorted(baseline.items()):
		actual = counts.get(path, 0)
		if actual > base_count:
			print(f"REGRESSION {path}: actual={actual} baseline={base_count}", file=sys.stderr)
			failed = True
		elif actual < base_count:
			improved.append(f"{path}: {base_count} -> {actual}")
	for path, actual in sorted(nonzero.items()):
		if path not in baseline:
			print(f"UNTRACKED {path}: actual={actual} (add to baseline)", file=sys.stderr)
			failed = True
	if improved:
		print("Hint: flat-projection counts decreased; run with --update-baseline after review:")
		for hint in improved:
			print(f"  {hint}")
	if failed:
		return 1
	print("RESULT: OK - flat projection reader inventory within per-file baselines")
	return 0


if __name__ == "__main__":
	raise SystemExit(main())