"""Tests for the const-void key table inventory check."""
from __future__ import annotations

import contextlib
import io
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import check_const_void_key_tables as guard  # noqa: E402


TRACKED_SOURCE = "std::unordered_set<const void*> tracked_nodes_;\n"
TRACKED_FILE = "src/Parser_Core.cpp"
INVENTORY_ROW = (
	f"{TRACKED_FILE}\t"
	"std::unordered_set<const void*> tracked_nodes_;\t"
	"1\tlegacy-parser-memo\tstable-node-identity\n"
)


class ConstVoidKeyTableTests(unittest.TestCase):
	def setUp(self) -> None:
		self.temp = tempfile.TemporaryDirectory(prefix="const-void-key-tables-")
		self.root = pathlib.Path(self.temp.name)
		(self.root / "src").mkdir()
		(self.root / "tests" / "architecture").mkdir(parents=True)
		(self.root / TRACKED_FILE).write_text(TRACKED_SOURCE, encoding="utf-8")
		self.inventory = guard.default_inventory(self.root)
		self.inventory.write_text(INVENTORY_ROW, encoding="utf-8")

	def tearDown(self) -> None:
		self.temp.cleanup()

	def run_check(self) -> tuple[int, str]:
		out = io.StringIO()
		with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
			result = guard.check(self.root, self.inventory)
		return result, out.getvalue()

	def test_baseline_passes(self) -> None:
		result, output = self.run_check()
		self.assertEqual(result, 0, output)
		self.assertIn("every pointer-keyed table is tracked", output)

	def test_new_table_fails(self) -> None:
		path = self.root / "src" / "NewTable.cpp"
		path.write_text("std::unordered_map<const void*, int> new_facts;\n", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("NEW_POINTER_KEY_TABLE src/NewTable.cpp:1", output)

	def test_growth_fails(self) -> None:
		(self.root / TRACKED_FILE).write_text(TRACKED_SOURCE * 2, encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("INVENTORY_GROWTH", output)

	def test_decrease_passes_with_hint(self) -> None:
		(self.root / TRACKED_FILE).write_text("", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 0, output)
		self.assertIn("tracked sites decreased", output)

	def test_canonical_scope_fails(self) -> None:
		(self.root / "src" / "CanonicalTypes.h").write_text(TRACKED_SOURCE, encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("CANONICAL_SCOPE_POINTER_KEY src/CanonicalTypes.h:1", output)

	def test_invalid_classification_and_target_fail(self) -> None:
		self.inventory.write_text(INVENTORY_ROW.replace("legacy-parser-memo", "invented").replace("stable-node-identity", "invented"), encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("BAD_CLASSIFICATION", output)
		self.assertIn("BAD_REMOVAL_TARGET", output)

	def test_comments_are_not_tables(self) -> None:
		path = self.root / "src" / "Commented.cpp"
		path.write_text("// std::unordered_map<const void*, int> is banned.\n/* std::unordered_set<const void*> too. */\n", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 0, output)

	def test_plain_void_star_key_is_detected(self) -> None:
		path = self.root / "src" / "PlainVoid.cpp"
		path.write_text("std::unordered_map<void*, int> plain_nodes;\n", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("NEW_POINTER_KEY_TABLE src/PlainVoid.cpp:1", output)

	def test_pointer_alias_key_is_detected(self) -> None:
		(self.root / "src" / "Alias.h").write_text("using NodeKey = const void*;\n", encoding="utf-8")
		path = self.root / "src" / "AliasTable.cpp"
		path.write_text("std::unordered_map<NodeKey, int> alias_facts;\n", encoding="utf-8")
		result, output = self.run_check()
		self.assertEqual(result, 1)
		self.assertIn("NEW_POINTER_KEY_TABLE src/AliasTable.cpp:1", output)

	def test_multiline_declaration_is_one_site(self) -> None:
		path = self.root / "src" / "Wrapped.cpp"
		path.write_text("std::unordered_map<const void*,\n\tint> wrapped;\n", encoding="utf-8")
		tables = guard.collect_tables("src/Wrapped.cpp", path.read_text(encoding="utf-8"), frozenset())
		self.assertEqual(tables, [(1, "std::unordered_map<const void*, int> wrapped;")])


if __name__ == "__main__":
	unittest.main()
