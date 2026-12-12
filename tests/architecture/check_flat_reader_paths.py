"""Classify flat pointer/array reads by migration path.

The per-file gate in run_flat_projection_reader.py only ratchets counts. The 3A
exit criterion is stronger: flat pointer/array fields must be absent from
migrated semantic paths, while compatibility paths keep a named removal target
and do not grow.

Every read found by the gate must be listed in flat_reader_path_inventory.tsv
under its file and normalized source line. A read with no inventory entry is a
migrated-path read and fails the check. Every inventory entry must carry a
removal target, and the target must agree with FILE_REMOVAL_TARGETS. Refresh the
inventory with --update-inventory only after reviewing a deliberate read change;
counts may decrease but a new site must be classified explicitly.
"""
from __future__ import annotations

import argparse
import collections
import dataclasses
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import run_flat_projection_reader as reader  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[2]
INVENTORY_NAME = "flat_reader_path_inventory.tsv"

# Named removal targets. Each is the change that makes its readers deletable.
REMOVAL_TARGETS = {
	"boundary12-constexpr-value-model": "EvalResult carries the canonical TypeId and drops flat exact types",
	"boundary6-template-argument-identity": "TemplateTypeArg/TemplateArgInfo/TypeIndexArg/ResolvedAliasTypeInfo become canonical arguments",
	"flat-projection-field-deletion": "semantic results publish canonical facts and the compatibility projection fields are deleted",
}

# Compatibility path for each file that currently has counted reads.
FILE_REMOVAL_TARGETS = {
	"src/AggregateElementCursor.h": "flat-projection-field-deletion",
	"src/AstNodeTypes.cpp": "flat-projection-field-deletion",
	"src/AstToIr.h": "flat-projection-field-deletion",
	"src/CanonicalShapeTelemetry.h": "flat-projection-field-deletion",
	"src/ConstExprEvalHelpers.cpp": "boundary12-constexpr-value-model",
	"src/ConstExprEvaluator_Bindings.cpp": "boundary12-constexpr-value-model",
	"src/ConstExprEvaluator_Core.cpp": "boundary12-constexpr-value-model",
	"src/ConstExprEvaluator_Materialize.cpp": "boundary12-constexpr-value-model",
	"src/ConstExprEvaluator_MemberAccess.cpp": "boundary12-constexpr-value-model",
	"src/ExpressionSubstitutor.cpp": "boundary6-template-argument-identity",
	"src/IRConverter_ConvertMain.cpp": "flat-projection-field-deletion",
	"src/IRTypes_Core.h": "flat-projection-field-deletion",
	"src/IRTypes_Instructions.h": "flat-projection-field-deletion",
	"src/IrGenerator.h": "flat-projection-field-deletion",
	"src/IrGenerator_Call_Direct.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Call_Indirect.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Expr_Conversions.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Expr_Operators.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Expr_Primitives.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Helpers.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Lambdas.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_MemberAccess.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_NewDeleteCast.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Stmt_Control.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Stmt_Decl.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Visitors_Decl.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Visitors_Namespace.cpp": "flat-projection-field-deletion",
	"src/IrGenerator_Visitors_TypeInit.cpp": "flat-projection-field-deletion",
	"src/NameMangling.h": "flat-projection-field-deletion",
	"src/OverloadResolution.h": "flat-projection-field-deletion",
	"src/ParserTemplateClassShared.h": "boundary6-template-argument-identity",
	"src/ParserTemplateHelpers.h": "boundary6-template-argument-identity",
	"src/Parser_Core.cpp": "flat-projection-field-deletion",
	"src/Parser_Decl_DeclaratorCore.cpp": "flat-projection-field-deletion",
	"src/Parser_Decl_StructEnum.cpp": "flat-projection-field-deletion",
	"src/Parser_Decl_TypedefUsing.cpp": "flat-projection-field-deletion",
	"src/Parser_Expr_BinaryPrecedence.cpp": "flat-projection-field-deletion",
	"src/Parser_Expr_ControlFlowStmt.cpp": "flat-projection-field-deletion",
	"src/Parser_Expr_PrimaryExpr.cpp": "flat-projection-field-deletion",
	"src/Parser_Expr_PrimaryUnary.cpp": "flat-projection-field-deletion",
	"src/Parser_Expr_QualLookup.cpp": "flat-projection-field-deletion",
	"src/Parser_FunctionBodies.cpp": "flat-projection-field-deletion",
	"src/Parser_FunctionHeaders.cpp": "flat-projection-field-deletion",
	"src/Parser_Statements.cpp": "flat-projection-field-deletion",
	"src/Parser_Templates_Class.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Function.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Inst_ClassTemplate.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Inst_Deduction.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Inst_MemberFunc.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Inst_Substitution.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Lazy.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Params.cpp": "boundary6-template-argument-identity",
	"src/Parser_Templates_Substitution.cpp": "boundary6-template-argument-identity",
	"src/Parser_TypeSpecifiers.cpp": "boundary6-template-argument-identity",
	"src/SemanticAnalysis.cpp": "flat-projection-field-deletion",
	"src/SemanticTypes.h": "flat-projection-field-deletion",
	"src/SymbolTable.h": "flat-projection-field-deletion",
	"src/TargetABI.h": "flat-projection-field-deletion",
	"src/TemplateArgumentMaterialization.h": "boundary6-template-argument-identity",
	"src/TemplateConstraintSubsumption.h": "boundary6-template-argument-identity",
	"src/TemplateEnvironment.cpp": "boundary6-template-argument-identity",
	"src/TemplateFunctionSignatureShape.h": "boundary6-template-argument-identity",
	"src/TemplateRegistry_Lazy.h": "boundary6-template-argument-identity",
	"src/TemplateRegistry_Pattern.h": "boundary6-template-argument-identity",
	"src/TemplateRegistry_Types.h": "boundary6-template-argument-identity",
	"src/TemplateTypes.h": "boundary6-template-argument-identity",
	"src/TypeSizeQuery.h": "flat-projection-field-deletion",
	"src/TypeTraitEvaluator.cpp": "flat-projection-field-deletion",
}

# Canonical core modules: no compatibility projection may enter them.
MIGRATED_SCOPES = (
	"src/CanonicalArrayDecay.h",
	"src/CanonicalConstructorSelection.h",
	"src/CanonicalDefaultFacts.h",
	"src/CanonicalIdentityCompare.h",
	"src/CanonicalShapeQueries.h",
	"src/CanonicalTypeAdapter_NominalArray.cpp",
	"src/CanonicalTypeIdentityShape.h",
	"src/CanonicalTypes.cpp",
	"src/CanonicalTypes.h",
	"src/CanonicalTypeTraits.h",
	"src/MigrationStats.h",
)


@dataclasses.dataclass(frozen=True)
class Entry:
	count: int
	target: str


def normalize(text: str) -> str:
	return re.sub(r"\s+", " ", text.strip())


def default_inventory(root: pathlib.Path) -> pathlib.Path:
	return root / "tests" / "architecture" / INVENTORY_NAME


def build_inventory(root: pathlib.Path) -> dict[tuple[str, str], Entry]:
	grouped: collections.Counter[tuple[str, str]] = collections.Counter()
	for rel, items in reader.scan_reads(root).items():
		for _, text, _ in items:
			grouped[(rel, normalize(text))] += 1
	entries: dict[tuple[str, str], Entry] = {}
	for (rel, text), count in sorted(grouped.items()):
		target = FILE_REMOVAL_TARGETS.get(rel)
		if not target:
			raise SystemExit(f"No removal target registered for {rel}")
		entries[(rel, text)] = Entry(count, target)
	return entries


def write_inventory(entries: dict[tuple[str, str], Entry], path: pathlib.Path) -> None:
	lines = ["\t".join((rel, text, str(entry.count), entry.target)) for (rel, text), entry in sorted(entries.items())]
	path.write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")


def load_inventory(path: pathlib.Path) -> dict[tuple[str, str], Entry]:
	if not path.is_file():
		raise SystemExit(f"Missing flat-reader path inventory: {path}")
	entries: dict[tuple[str, str], Entry] = {}
	for raw in path.read_text(encoding="utf-8").splitlines():
		if not raw.strip() or raw.startswith("#"):
			continue
		parts = raw.split("\t")
		if len(parts) != 4:
			raise SystemExit(f"Malformed inventory row: {raw}")
		rel, text, count, target = parts
		key = (rel, text)
		if key in entries:
			raise SystemExit(f"Duplicate inventory row: {rel} {text}")
		entries[key] = Entry(int(count), target)
	return entries


def check(root: pathlib.Path, inventory_path: pathlib.Path) -> int:
	grouped: collections.Counter[tuple[str, str]] = collections.Counter()
	for rel, items in reader.scan_reads(root).items():
		for _, text, _ in items:
			grouped[(rel, normalize(text))] += 1
	inventory = load_inventory(inventory_path)
	failures: list[str] = []
	by_target: collections.Counter[str] = collections.Counter()
	improved: list[str] = []
	for scope in MIGRATED_SCOPES:
		reads = sum(count for (rel, _), count in grouped.items() if rel == scope)
		if reads:
			failures.append(f"MIGRATED_PATH_READ {scope}: {reads} flat reads")
	for key, entry in sorted(inventory.items()):
		if not entry.target or entry.target not in REMOVAL_TARGETS:
			failures.append(f"MISSING_REMOVAL_TARGET {key[0]}: {key[1]}")
	for (rel, text), count in sorted(grouped.items()):
		entry = inventory.get((rel, text))
		if entry is None:
			failures.append(f"UNCLASSIFIED_READ {rel}: {text} (no compatibility removal target)")
			continue
		expected = FILE_REMOVAL_TARGETS.get(rel)
		if not expected:
			failures.append(f"NO_REMOVAL_TARGET {rel}: {text}")
		elif entry.target != expected:
			failures.append(f"TARGET_MISMATCH {rel}: {text} ({entry.target} != {expected})")
		if count > entry.count:
			failures.append(f"INVENTORY_GROWTH {rel}: {count} > {entry.count}: {text}")
		elif count < entry.count:
			improved.append(f"{rel}: {entry.count} -> {count}: {text}")
		by_target[entry.target] += count
	print(f"Flat reader paths: reads={sum(grouped.values())} migrated_scopes={len(MIGRATED_SCOPES)} targets={len(REMOVAL_TARGETS)}")
	for target, description in REMOVAL_TARGETS.items():
		print(f"  {target}: {by_target[target]} ({description})")
	for failure in failures:
		print(f"ERROR {failure}", file=sys.stderr)
	if improved:
		print(f"Hint: {len(improved)} tracked sites decreased; review and refresh {inventory_path}:")
		for hint in improved:
			print(f"  {hint}")
	if failures:
		return 1
	print("RESULT: OK - all flat reads are compatibility reads with named removal targets")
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
