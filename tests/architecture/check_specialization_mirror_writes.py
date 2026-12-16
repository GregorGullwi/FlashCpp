"""Inventory the remaining process-global specialization mirror writes.

Canonical identity is the sole record for a keyable class-template request.
The spelling/argument mirrors in TemplateRegistry stay only for the documented
unkeyable shapes. Every flat write site must be listed in the inventory with a
category and a removal target; a new site fails the check and a removed site
must be removed from the inventory as well. Counts may only decrease.
"""
from __future__ import annotations

import collections
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
INVENTORY = ROOT / "tests" / "architecture" / "specialization_mirror_write_inventory.tsv"
WRITE_PATTERN = re.compile(r"gTemplateRegistry\.(?:registerSpecialization|registerClassInstantiation)\s*\(")
REMOVAL_TARGET = "boundary6-specialization-identity"


def normalize(text: str) -> str:
	return re.sub(r"\s+", " ", text.strip())


def relative_key(root: pathlib.Path, path: pathlib.Path) -> str:
	# The TSV stores POSIX-style source paths on every platform. On Windows a
	# relative WindowsPath renders with backslashes, which made every site look
	# both inventored and stale; always normalize the key before comparing.
	return path.relative_to(root).as_posix()


def check_path_normalization() -> None:
	# A PureWindowsPath models the CI host on Linux too, so a regression to
	# str(relative_path) fails locally instead of only on MSVC CI.
	windows_relative = pathlib.PureWindowsPath("src") / "Parser_Templates_Class.cpp"
	assert windows_relative.as_posix() == "src/Parser_Templates_Class.cpp"


def scan(root: pathlib.Path) -> collections.Counter[tuple[str, str]]:
	counts: collections.Counter[tuple[str, str]] = collections.Counter()
	for path in sorted((root / "src").rglob("*")):
		if path.suffix not in (".cpp", ".h", ".hpp"):
			continue
		for line in path.read_text(encoding="utf-8").splitlines():
			code = line.split("//", 1)[0]
			if WRITE_PATTERN.search(code):
				counts[(relative_key(root, path), normalize(code))] += 1
	return counts


def load(root: pathlib.Path) -> dict[tuple[str, str], tuple[int, str, str]]:
	entries = {}
	for row in INVENTORY.read_text(encoding="utf-8").splitlines():
		if not row or row.startswith("#"):
			continue
		source, text, count, category, target = row.split("\t")
		entries[(source, normalize(text))] = (int(count), category, target)
	return entries


def main() -> int:
	check_path_normalization()
	entries = load(ROOT)
	counts = scan(ROOT)
	failures = []
	for key, count in counts.items():
		if key not in entries:
			failures.append(f"uninventoried flat mirror write: {key[0]}: {key[1]}")
			continue
		baseline, _, target = entries[key]
		if target != REMOVAL_TARGET:
			failures.append(f"missing removal target: {key[0]}: {key[1]}")
		if count > baseline:
			failures.append(f"flat mirror write grew {baseline} -> {count}: {key[0]}: {key[1]}")
	for key in entries.keys() - counts.keys():
		failures.append(f"inventory entry no longer exists; shrink it: {key[0]}: {key[1]}")
	if failures:
		print("\n".join(failures), file=sys.stderr)
		return 1
	print(f"flat mirror writes: {sum(counts.values())} across {len(counts)} sites; all inventoried")
	return 0


if __name__ == "__main__":
	sys.exit(main())
