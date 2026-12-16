"""Ratchet the remaining process-global flat class-template storage readers.

Context-owned canonical identity is authoritative for keyable requests. The
spelling/argument projections in TemplateRegistry still serve unkeyable shapes,
and function-template instantiation still uses the flat instantiation map, so
the maps cannot be deleted in this slice. Every remaining read or write of
those maps is inventoried here with a boundary-6 removal target: counts may only
decrease, a new site fails the check, and a removed site must be removed from
the inventory. The same guard rejects reintroducing the retired process-global
InstantiationQueue or its flat spelling key, and requires flat cycle state to
stay inside the owning FrontendContext.
"""
from __future__ import annotations

import collections
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
INVENTORY = ROOT / "tests" / "architecture" / "flat_template_storage_inventory.tsv"
REMOVAL_TARGET = "boundary6-specialization-identity"

FLAT_CALL = re.compile(
	r"gTemplateRegistry\.(?:registerSpecialization|registerClassInstantiation|getInstantiation|hasInstantiation|"
	r"lookupExactSpecialization|lookupSpecialization|hasExactSpecializationsForName|"
	r"findClassTemplateInstantiationDeclaration|registerInstantiation)\s*\("
)
RAW_MAP = re.compile(r"\b(?:specializations_|instantiations_)\b")
FORBIDDEN = re.compile(
	r"\bInstantiationQueue\b|\bgInstantiationQueue\b|"
	r"#include\s+\"InstantiationQueue\.h\"|\bInstantiationKey\b"
)


def normalize(text: str) -> str:
	return re.sub(r"\s+", " ", text.strip())


def relative_key(path: pathlib.Path) -> str:
	return path.relative_to(ROOT).as_posix()


def scan() -> collections.Counter[tuple[str, str]]:
	counts: collections.Counter[tuple[str, str]] = collections.Counter()
	for path in sorted(SRC.rglob("*")):
		if path.suffix not in (".cpp", ".h", ".hpp"):
			continue
		for line in path.read_text(encoding="utf-8").splitlines():
			code = line.split("//", 1)[0]
			if FLAT_CALL.search(code):
				counts[(relative_key(path), normalize(code))] += 1
			if path.name == "TemplateRegistry_Registry.h":
				raw_count = len(RAW_MAP.findall(code))
				if raw_count > 0:
					counts[(relative_key(path), normalize(code))] += raw_count
	# The map declarations themselves are one inventoried site per map.
	return counts


def load() -> dict[tuple[str, str], tuple[int, str]]:
	entries = {}
	for row in INVENTORY.read_text(encoding="utf-8").splitlines():
		if not row or row.startswith("#"):
			continue
		source, text, count, target = row.split("\t")
		entries[(source, normalize(text))] = (int(count), target)
	return entries


def check_retired_queue() -> list[str]:
	failures = []
	for path in sorted(SRC.rglob("*")):
		if path.suffix in (".cpp", ".h", ".hpp"):
			code = re.sub(r"//[^\n]*", "", path.read_text(encoding="utf-8"))
			if FORBIDDEN.search(code):
				failures.append("retired flat cycle storage reintroduced in " + relative_key(path))
	for project in ("FlashCpp.vcxproj", "FlashCppMSVC.vcxproj"):
		if "InstantiationQueue.h" in (ROOT / project).read_text(encoding="utf-8"):
			failures.append("retired InstantiationQueue.h registered in " + project)
	context = (SRC / "FrontendContext.h").read_text(encoding="utf-8")
	for required in ("bool beginFlatInstantiation(", "bool isFlatInstantiationInProgress(", "flat_in_flight_"):
		if required not in context:
			failures.append("flat cycle state is not context-owned: missing " + required)
	parser = re.sub(r"//[^\n]*", "", (SRC / "Parser_Templates_Inst_ClassTemplate.cpp").read_text(encoding="utf-8"))
	if "makeFlatClassTemplateCycleKey(template_name, lookup_args)" not in parser:
		failures.append("class-template flat cycle key is not built in the owning context path")
	return failures


def main() -> int:
	if "--update-baseline" in sys.argv:
		lines = ["# file\tline\tcount\tremoval_target"]
		for (source, text), count in sorted(scan().items()):
			lines.append(f"{source}\t{text}\t{count}\t{REMOVAL_TARGET}")
		INVENTORY.write_text("\n".join(lines) + "\n", encoding="utf-8")
		print(f"wrote {len(lines) - 1} inventory rows")
		return 0
	entries = load()
	counts = scan()
	failures = check_retired_queue()
	for key, count in counts.items():
		if key not in entries:
			failures.append(f"uninventoried flat storage access: {key[0]}: {key[1]}")
			continue
		baseline, target = entries[key]
		if target != REMOVAL_TARGET:
			failures.append(f"missing removal target: {key[0]}: {key[1]}")
		if count > baseline:
			failures.append(f"flat storage access grew {baseline} -> {count}: {key[0]}: {key[1]}")
	for key in entries.keys() - counts.keys():
		failures.append(f"inventory entry no longer exists; shrink it: {key[0]}: {key[1]}")
	if failures:
		print("\n".join(failures), file=sys.stderr)
		return 1
	print(f"flat template storage: {sum(counts.values())} accesses across {len(counts)} sites; all inventoried")
	return 0


if __name__ == "__main__":
	sys.exit(main())
