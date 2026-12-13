"""Tests for the flat-reader path classification check."""
from __future__ import annotations

import contextlib
import io
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import check_flat_reader_paths as paths  # noqa: E402
import run_flat_projection_reader as reader  # noqa: E402


COMPAT_SOURCE = "void f(const TypeSpecifierNode& t) { (void)t.array_dimensions().empty(); }\n"
COMPAT_FILE = "src/Parser_Core.cpp"
INVENTORY_ROW = (
	f"{COMPAT_FILE}\t"
	"void f(const TypeSpecifierNode& t) { (void)t.array_dimensions().empty(); }\t"
	"1\tflat-projection-field-deletion\n"
)


class FlatReaderPathTests(unittest.TestCase):
	def setUp(self) -> None:
		self.temp = tempfile.TemporaryDirectory(prefix="flat-reader-paths-")
		self.root = pathlib.Path(self.temp.name)
		(self.root / "src").mkdir()
		(self.root / "tests" / "architecture").mkdir(parents=True)
		(self.root / COMPAT_FILE).write_text(COMPAT_SOURCE, encoding="utf-8")
		(self.root / "src" / "CanonicalShapeQueries.h").write_text("inline void canonical_only() {}\n", encoding="utf-8")
		self.inventory = paths.default_inventory(self.root)
		self.inventory.write_text(INVENTORY_ROW, encoding="utf-8")

	def tearDown(self) -> None:
		self.temp.cleanup()

	def run_check(self) -> tuple[int, str]:
		out = io.StringIO()
		with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
			result = paths.check(self.root, self.inventory)
		return result, out.getvalue()

	def test_baseline_passes(self) -> None:
		result, output = self.run_check()
		self.assertEqual(result, 0, output)
		self.assertIn("all flat reads are compatibility reads", output)

	def test_declaration_bound_expressions_are_not_type_shape_reads(self) -> None:
		source = (
			"void f(DeclarationNode* member_decl, DeclarationNode& decl_node, const TypeSpecifierNode* type_spec) {\n"
			"\t(void)member_decl->array_dimensions().empty();\n"
			"\t(void)decl_node.array_dimensions().empty();\n"
			"\t(void)type_spec->array_dimensions().empty();\n"
			"}\n"
		)
		reads = reader.collect_projection_reads("src/Parser_Core.cpp", source)
		self.assertEqual(len(reads), 1)
		self.assertIn("type_spec->array_dimensions()", reads[0][1])

	def test_declarator_exclusion_moves_with_function(self) -> None:
		source = (
			"spec.set_array_dimensions(type.array_dimensions);\n"
			"static std::string readableFunctionDeclarator(const TypeSpecifierNode& node) {\n"
			"\t(void)node.pointer_levels();\n"
			"}\n"
			"spec.set_pointee_array_dimensions(type.array_dimensions);\n"
		)
		for offset in (0, 2269, 2400):
			reads = reader.collect_projection_reads("src/AstNodeTypes.cpp", "\n" * offset + source)
			self.assertEqual([line for line, _, _ in reads], [offset + 1, offset + 5])

	def test_new_read_on_migrated_path_fails(self) -> None:
		(self.root / "src" / "CanonicalShapeQueries.h").write_text(COMPAT_SOURCE, encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("MIGRATED_PATH_READ src/CanonicalShapeQueries.h", output)

	def test_new_unclassified_read_fails(self) -> None:
		source = COMPAT_SOURCE + "void g(const TypeSpecifierNode& t) { (void)t.pointer_depth(); }\n"
		(self.root / COMPAT_FILE).write_text(source, encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("UNCLASSIFIED_READ src/Parser_Core.cpp", output)

	def test_lost_removal_target_fails(self) -> None:
		self.inventory.write_text(INVENTORY_ROW.rsplit("\t", 1)[0] + "\t\n", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("MISSING_REMOVAL_TARGET src/Parser_Core.cpp", output)

	def test_new_read_above_tracked_count_fails(self) -> None:
		(self.root / COMPAT_FILE).write_text(COMPAT_SOURCE * 2, encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("INVENTORY_GROWTH", output)


if __name__ == "__main__":
	unittest.main()
