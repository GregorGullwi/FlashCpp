"""Guard boundary-4 ownership of rewritten comparisons.

Run from the repository root:

    python tests/architecture/check_comparison_rewrite_fact.py
    python tests/architecture/check_comparison_rewrite_fact.py --mutations

The positive check pins the single sema writer and the fail-closed lowering
reader. ``--mutations`` copies the source tree to a scratch directory, applies
edits that bypass the published fact or restore the deleted members, and
requires each mutated tree to fail the same check.
"""

import argparse
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

SOURCES = (
    "src/SemanticTypes.h",
    "src/FrontendContext.h",
    "src/Globals.cpp",
    "src/SemanticAnalysis.h",
    "src/SemanticAnalysis.cpp",
    "src/SemanticFactsDump.h",
    "src/Parser_Decl_StructEnum.cpp",
    "src/IrGenerator_Visitors_Decl.cpp",
    "src/IrGenerator_Expr_Operators.cpp",
)

# (relative path, kind, needle): kind "has" requires the text, "absent" forbids it.
INVARIANTS = (
    ("src/SemanticTypes.h", "has", "struct SemanticComparisonRewriteFact"),
    ("src/SemanticTypes.h", "has", "class SemanticComparisonRewriteFactsTable"),
    ("src/SemanticTypes.h", "has", "IsComparisonRewritePublished = 1 << 6"),
    ("src/FrontendContext.h", "has", "comparisonRewriteFacts()"),
    ("src/Globals.cpp", "has", "context.comparisonRewriteFacts().eraseAfter(semantic_mark)"),
    ("src/SemanticAnalysis.cpp", "has", "void SemanticAnalysis::publishComparisonRewriteResult("),
    ("src/SemanticAnalysis.cpp", "has", "publishComparisonRewriteResult(expr, *binary_expression)"),
    ("src/SemanticAnalysis.cpp", "has", "requireFrontendContext().comparisonRewriteFacts().eraseAfter(mark)"),
    ("src/SemanticAnalysis.cpp", "has", "requireFrontendContext().comparisonRewriteFacts().erase(id)"),
    ("src/SemanticAnalysis.cpp", "has", "if (!selection.has_match && !selection.is_ambiguous) {"),
    ("src/SemanticAnalysis.cpp", "has",
     "\tif (function->is_deleted()) {\n"
     "\t\tthrow makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedOperatorFunction, DiagnosticSeverity::Error,\n"
     "\t\t\tSourceLocation::fromToken(bin_op.get_token()), \"Call to deleted function 'operator<=>'\", {});"),
    ("src/IrGenerator_Expr_Operators.cpp", "has", "sema_.getPublishedComparisonRewrite(expression_node)"),
    ("src/IrGenerator_Expr_Operators.cpp", "has", 'throw InternalError("rewritten comparison reached lowering without a published rewrite fact")'),
    ("src/Parser_Decl_StructEnum.cpp", "absent", "has_user_defined_spaceship"),
    ("src/Parser_Decl_StructEnum.cpp", "absent", "Generate comparison operators from operator<=> if defined"),
    ("src/IrGenerator_Visitors_Decl.cpp", "absent", "synthesized_cmp_opcode"),
    ("src/IrGenerator_Visitors_Decl.cpp", "absent", "StringHandle spaceship_mangled;"),
)

# Each mutation must make check_tree fail. These bypass the published fact at
# lowering and publication, flip selection logic, or restore deleted authorities.
MUTATIONS = (
    (
        "bypass_published_fact_in_lowering",
        "src/IrGenerator_Expr_Operators.cpp",
        "if (const SemanticComparisonRewriteFact* rewrite = sema_.getPublishedComparisonRewrite(expression_node)) {",
        "if (const SemanticComparisonRewriteFact* rewrite = nullptr) {",
    ),
    (
        "skip_semantic_publication",
        "src/SemanticAnalysis.cpp",
        "publishComparisonRewriteResult(expr, *binary_expression);",
        "(void)binary_expression;",
    ),
    (
        "restore_parser_synthesized_members",
        "src/Parser_Decl_StructEnum.cpp",
        "bool has_user_defined_destructor = false;",
        "bool has_user_defined_destructor = false;\n\tbool has_user_defined_spaceship = false;",
    ),
    (
        "restore_codegen_spaceship_lookup",
        "src/IrGenerator_Visitors_Decl.cpp",
        "if (node.is_implicit() && function_operator_kind == OverloadableOperator::Equal) {",
        "std::optional<IrOpcode> synthesized_cmp_opcode;\n\tif (node.is_implicit() && function_operator_kind == OverloadableOperator::Equal) {",
    ),
    (
        "drop_rewrite_rollback",
        "src/Globals.cpp",
        "context.comparisonRewriteFacts().eraseAfter(semantic_mark);",
        "(void)semantic_mark;",
    ),
    (
        "flip_reversed_fallback",
        "src/SemanticAnalysis.cpp",
        "if (!selection.has_match && !selection.is_ambiguous) {",
        "if (selection.has_match && !selection.is_ambiguous) {",
    ),
    (
        "drop_deleted_spaceship_check",
        "src/SemanticAnalysis.cpp",
        "\tif (function->is_deleted()) {\n"
        "\t\tthrow makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedOperatorFunction, DiagnosticSeverity::Error,\n"
        "\t\t\tSourceLocation::fromToken(bin_op.get_token()), \"Call to deleted function 'operator<=>'\", {});",
        "\tif (false && function->is_deleted()) {\n"
        "\t\tthrow makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedOperatorFunction, DiagnosticSeverity::Error,\n"
        "\t\t\tSourceLocation::fromToken(bin_op.get_token()), \"Call to deleted function 'operator<=>'\", {});",
    ),
)


def read_text(root: Path, relative: str) -> str:
    return (root / relative).read_text(encoding="utf-8")


def check_tree(root: Path) -> list[str]:
    failures = []
    for relative, kind, needle in INVARIANTS:
        text = read_text(root, relative)
        present = needle in text
        if kind == "has" and not present:
            failures.append(f"{relative}: missing {needle!r}")
        if kind == "absent" and present:
            failures.append(f"{relative}: forbidden {needle!r}")
    return failures


def run_mutations() -> int:
    failed = 0
    for name, relative, before, after in MUTATIONS:
        with tempfile.TemporaryDirectory(prefix="flashcpp-rewrite-mutation-") as scratch:
            root = Path(scratch)
            for source in SOURCES:
                destination = root / source
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / source, destination)
            text = read_text(root, relative)
            if text.count(before) != 1:
                print(f"FAIL {name}: mutation anchor count is {text.count(before)}")
                failed += 1
                continue
            (root / relative).write_text(text.replace(before, after), encoding="utf-8")
            if check_tree(root):
                print(f"OK   {name}: guard rejected the mutation")
            else:
                print(f"FAIL {name}: guard accepted the mutation")
                failed += 1
    return failed


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutations", action="store_true", help="verify that bypasses are rejected")
    options = parser.parse_args()
    failures = check_tree(ROOT)
    for failure in failures:
        print("FAIL", failure)
    if failures:
        return 1
    print("OK   comparison rewrite fact ownership")
    if options.mutations:
        return run_mutations()
    return 0


if __name__ == "__main__":
    sys.exit(main())
