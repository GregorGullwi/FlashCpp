"""Inventory of raw-pointer-keyed tables under src/.

Boundary 1 of the front-end rearchitecture requires that no NEW semantic table
is keyed by ``const void*``. The legacy pointer-keyed sema, parser, and codegen
state and function-local visited sets are enumerated here with a classification
and a named removal target; the baseline may only decrease.

The check fails on a keyed container that is not in the inventory, on a tracked
site growing, on a missing or invalid classification or removal target, and on
any pointer-keyed table entering a canonical core module. Refresh the inventory
with --update-inventory only after reviewing a deliberate change.
"""
from __future__ import annotations

import argparse
import collections
import dataclasses
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
INVENTORY_NAME = "const_void_key_table_inventory.tsv"

# Canonical core modules: no raw-pointer-keyed table may enter them.
NO_POINTER_KEY_SCOPES = (
	"src/CanonicalArrayDecay.h",
	"src/CanonicalConstructorSelection.h",
	"src/CanonicalDefaultFacts.h",
	"src/CanonicalIdentityCompare.h",
	"src/CanonicalShapeQueries.h",
	"src/CanonicalTypeIdentityShape.h",
	"src/CanonicalTypeTraits.h",
	"src/CanonicalTypes.cpp",
	"src/CanonicalTypes.h",
	"src/FrontendIds.h",
	"src/MigrationStats.h",
)

CLASSIFICATIONS = frozenset({
	"legacy-sema-query-state",
	"legacy-parser-memo",
	"legacy-codegen-bookkeeping",
	"migration-era-semantic-table",
	"migration-era-traversal-guard",
})

REMOVAL_TARGETS = {
	"stable-call-identity": "resolved call facts key by a stable semantic call identity",
	"stable-node-identity": "facts key by DeclId/EntityId/ExprId instead of an AST address",
	"stable-decl-identity": "declaration properties live in dense state indexed by a stable ID",
	"canonical-template-identity": "template facts key by TemplateDeclId/OwnerId or canonical environment",
	"canonical-type-identity": "type import state keys by TypeIndex/TypeId instead of source addresses",
}

POINTER_ALIAS = re.compile(r"\b(?:using\s+(\w+)\s*=\s*(?:const\s+)?void\s*\*|typedef\s+(?:const\s+)?void\s*\*\s*(\w+)\s*;)")
CONTAINER_PREFIX = r"\b(?:std::)?(?:unordered_map|unordered_set|flat_map|flat_set|hash_map|hash_set|dense_map|dense_set|map|set)\s*<\s*"
RAW_POINTER_KEY = r"(?:(?:const\s+)?void\s*\*|void\s+const\s*)"


def container_key(aliases: frozenset[str]) -> re.Pattern[str]:
	alternatives = [RAW_POINTER_KEY]
	if aliases:
		alternatives.append("|".join(re.escape(alias) for alias in sorted(aliases)))
	return re.compile(CONTAINER_PREFIX + "(?:" + "|".join(alternatives) + ")")


def collect_pointer_aliases(content: str) -> set[str]:
	aliases: set[str] = set()
	for match in POINTER_ALIAS.finditer(strip_c_comments(content)):
		aliases.add(match.group(1) or match.group(2))
	return aliases


@dataclasses.dataclass(frozen=True)
class Entry:
	count: int
	classification: str
	target: str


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


def normalize(text: str) -> str:
	return re.sub(r"\s+", " ", text.strip())


def statement_text(text: str, start: int) -> str:
	line_start = text.rfind("\n", 0, start) + 1
	semicolon = text.find(";", start)
	if semicolon == -1 or semicolon - start > 200:
		semicolon = text.find("\n", start)
		if semicolon == -1:
			semicolon = len(text)
	return normalize(text[line_start:semicolon + 1])


def collect_tables(rel_path: str, content: str, aliases: frozenset[str]) -> list[tuple[int, str]]:
	"""Return (line, normalized declaration) for every raw-pointer-keyed container."""
	stripped = strip_c_comments(content)
	tables: list[tuple[int, str]] = []
	for match in container_key(aliases).finditer(stripped):
		line = stripped.count("\n", 0, match.start()) + 1
		tables.append((line, statement_text(stripped, match.start())))
	return tables


def scan_src(root: pathlib.Path | None = None) -> dict[str, list[tuple[int, str]]]:
	base = ROOT if root is None else root
	source_dir = base / "src"
	contents: list[tuple[str, str]] = []
	for path in sorted(source_dir.rglob("*")):
		if path.suffix in {".cpp", ".h", ".hpp"}:
			rel = path.relative_to(base).as_posix()
			contents.append((rel, path.read_text(encoding="utf-8", errors="replace")))
	aliases: set[str] = set()
	for _, content in contents:
		aliases.update(collect_pointer_aliases(content))
	frozen_aliases = frozenset(aliases)
	return {rel: collect_tables(rel, content, frozen_aliases) for rel, content in contents}


def default_inventory(root: pathlib.Path) -> pathlib.Path:
	return root / "tests" / "architecture" / INVENTORY_NAME


def build_inventory(root: pathlib.Path) -> dict[tuple[str, str], Entry]:
	grouped: collections.Counter[tuple[str, str]] = collections.Counter()
	for rel, items in scan_src(root).items():
		for _, text in items:
			grouped[(rel, text)] += 1
	return {(rel, text): Entry(count, "", "") for (rel, text), count in sorted(grouped.items())}


def write_inventory(entries: dict[tuple[str, str], Entry], path: pathlib.Path) -> None:
	lines = ["\t".join((rel, text, str(entry.count), entry.classification, entry.target)) for (rel, text), entry in sorted(entries.items())]
	path.write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")


def load_inventory(path: pathlib.Path) -> dict[tuple[str, str], Entry]:
	if not path.is_file():
		raise SystemExit(f"Missing const-void key table inventory: {path}")
	entries: dict[tuple[str, str], Entry] = {}
	for raw in path.read_text(encoding="utf-8").splitlines():
		if not raw.strip() or raw.startswith("#"):
			continue
		parts = raw.split("\t")
		if len(parts) != 5:
			raise SystemExit(f"Malformed inventory row: {raw}")
		rel, text, count, classification, target = parts
		key = (rel, text)
		if key in entries:
			raise SystemExit(f"Duplicate inventory row: {rel} {text}")
		entries[key] = Entry(int(count), classification, target)
	return entries


def check(root: pathlib.Path, inventory_path: pathlib.Path) -> int:
	grouped: collections.Counter[tuple[str, str]] = collections.Counter()
	lines: dict[tuple[str, str], list[int]] = collections.defaultdict(list)
	for rel, items in scan_src(root).items():
		for line, text in items:
			grouped[(rel, text)] += 1
			lines[(rel, text)].append(line)
	inventory = load_inventory(inventory_path)
	failures: list[str] = []
	improved: list[str] = []
	by_classification: collections.Counter[str] = collections.Counter()
	for (rel, text), count in sorted(grouped.items()):
		if rel in NO_POINTER_KEY_SCOPES:
			failures.append(f"CANONICAL_SCOPE_POINTER_KEY {rel}:{lines[(rel, text)][0]}: {text}")
		entry = inventory.get((rel, text))
		if entry is None:
			failures.append(f"NEW_POINTER_KEY_TABLE {rel}:{lines[(rel, text)][0]}: {text}")
			continue
		if entry.classification not in CLASSIFICATIONS:
			failures.append(f"BAD_CLASSIFICATION {rel}:{lines[(rel, text)][0]}: {entry.classification}")
		if entry.target not in REMOVAL_TARGETS:
			failures.append(f"BAD_REMOVAL_TARGET {rel}:{lines[(rel, text)][0]}: {entry.target}")
		if count > entry.count:
			failures.append(f"INVENTORY_GROWTH {rel}:{count} > {entry.count}: {text}")
		elif count < entry.count:
			improved.append(f"{rel}: {entry.count} -> {count}: {text}")
		by_classification[entry.classification] += count
	for key, entry in sorted(inventory.items()):
		if grouped.get(key, 0) == 0:
			improved.append(f"{key[0]}: {entry.count} -> 0: {key[1]}")
	print(f"Const-void key tables: sites={sum(grouped.values())} tracked={len(inventory)} scopes={len(NO_POINTER_KEY_SCOPES)}")
	for classification in sorted(CLASSIFICATIONS):
		count = by_classification[classification]
		if count:
			print(f"  {classification}: {count}")
	for failure in failures:
		print(f"ERROR {failure}", file=sys.stderr)
	if improved:
		print(f"Hint: {len(improved)} tracked sites decreased; review and refresh {inventory_path}:")
		for hint in improved:
			print(f"  {hint}")
	if failures:
		return 1
	print("RESULT: OK - every pointer-keyed table is tracked, classified, and not growing")
	return 0


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--root", type=pathlib.Path, default=ROOT)
	parser.add_argument("--inventory", type=pathlib.Path, default=None)
	parser.add_argument("--update-inventory", action="store_true")
	options = parser.parse_args()
	inventory_path = options.inventory or default_inventory(options.root)
	if options.update_inventory:
		write_inventory(build_inventory(options.root), inventory_path)
		print(f"Inventory updated: {inventory_path}")
		return 0
	return check(options.root, inventory_path)


if __name__ == "__main__":
	raise SystemExit(main())
