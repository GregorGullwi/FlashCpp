"""Guard canonical constructibility's deleted same-type candidate decision.

Run from the repository root:

    python tests/architecture/check_canonical_deleted_constructibility.py
    python tests/architecture/check_canonical_deleted_constructibility.py --mutations

The positive check pins the authoritative deleted best-match rules (exact
identity and own-type reference binding) and the class-fallback deferral in
src/TypeTraitEvaluator.cpp, plus the shared deduced-parameter viability gates
in src/OverloadResolution.h and src/SemanticAnalysis.cpp. ``--mutations``
compiles each of the 18 behavioral mutations (15 MUTATIONS + 3
OVERLAY_MUTATIONS) into a scratch binary (only the unity shard containing
TypeTraitEvaluator.cpp is rebuilt against the baseline objects) and checks that
the relevant regressions catch each bypass. Encoded negative regressions must
match their exact emitted DiagnosticId multiset and source-rejection exit code,
mirroring RunnerCommon.ps1, so late IR failures cannot masquerade as contracts.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TARGET = "src/TypeTraitEvaluator.cpp"
UNITY_SHARD = "src/UnitySupport.cpp"
OBJ_DIR = "FlashCppMSVC/x64/Sharded"

# (relative path, kind, needle): kind "has" requires the text, "absent" forbids it.
INVARIANTS = (
	(TARGET, "has", "static bool hasAuthoritativeDeletedBestMatch(CanonicalTypeTable& table, TypeId target, TypeId exact_argument)"),
	(TARGET, "has", "\tconst TypeId argument_object = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, exact_argument)).first;"),
	(TARGET, "has", "\tif (argument_object != target) {"),
	(TARGET, "has", "\t\tif (!hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted)) {\n"
		"\t\t\treturn false;\n"
		"\t\t}\n"
		"\t\tdeleted_best_match = true;"),
	(TARGET, "has", "\treturn deleted_best_match;"),
	(TARGET, "has", "static CanonicalOwnReferenceBinding canonicalOwnReferenceBinding(CanonicalTypeTable& table, TypeId parameter, TypeId target,\n"
		"\tbool argument_is_lvalue, CVQualifier argument_cv)"),
	(TARGET, "has", "\tif ((argument_cv_bits & ~cv_bits) != 0) {"),
	(TARGET, "has", "\t} else if (!argument_is_lvalue && cv_bits != static_cast<uint8_t>(CVQualifier::Const)) {"),
	(TARGET, "has", "static bool canonicalOwnReferenceBindingBetter(CanonicalOwnReferenceBinding lhs, "
		"CanonicalOwnReferenceBinding rhs, bool argument_is_lvalue) {"),
	(TARGET, "has", "\tif (!argument_is_lvalue && lhs.rvalue_reference != rhs.rvalue_reference) {\n"
		"\t\treturn lhs.rvalue_reference;\n"
		"\t}"),
	(TARGET, "has", "static bool hasAuthoritativeDeletedReferenceBestMatch(CanonicalTypeTable& table, const TypeSpecifierNode& target_syntax,\n"
		"\tTypeId target, TypeId argument, TypeId exact_argument)"),
	(TARGET, "has", "\t\tif (parameter == exact_argument) {\n"
		"\t\t\tcontinue;  // exact identity belongs to hasAuthoritativeDeletedBestMatch\n"
		"\t\t}"),
	(TARGET, "has", "\tconst auto [argument_object, argument_cv] = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, argument));\n"
		"\tif (argument_object != target) {"),
	(TARGET, "has", "\t\tif (binding.viable && !canonicalOwnReferenceBindingBetter(deleted_binding, binding, argument_is_lvalue)) {\n"
		"\t\t\treturn false;  // non-deleted constructor binds at least as well\n"
		"\t\t}"),
	(TARGET, "has", "\t\tif (binding.viable && canonicalOwnReferenceBindingBetter(binding, deleted_binding, argument_is_lvalue)) {\n"
		"\t\t\treturn false;  // constructor template has a strictly better reference binding\n"
		"\t\t}"),
	(TARGET, "has", "\t\tif (!constructor.has_template_parameters()) {\n"
		"\t\t\tif ((constructor.explicit_condition() || constructor.has_requires_clause()) &&\n"
		"\t\t\t\tcountMinRequiredArgs(constructor) <= 1 && !constructor.parameter_nodes().empty()) {\n"
		"\t\t\t\treturn false;  // deferred non-template condition cannot be ranked here\n"
		"\t\t\t}\n"
		"\t\t\tcontinue;\n"
		"\t\t}"),
	(TARGET, "has", "\tif (!targetStructInfoMatchesCanonical(table, target_syntax, struct_info, target)) {"),
	(TARGET, "has", "\t\tCanonicalTypeImport imported_argument = importCanonicalType(table, argument);"),
	(TARGET, "has", "\t\t\timported_argument = importCanonicalStructuralTraitOperand(table, argument);"),
	(TARGET, "has", "\tif (selection_arguments.size() == 1 &&\n"
		"\t\t(hasAuthoritativeDeletedBestMatch(table, imported.type, selection_arguments.front().type) ||\n"
		"\t\t\thasAuthoritativeDeletedReferenceBestMatch(table, target, imported.type, selection_arguments.front().type,\n"
		"\t\t\t\tselection_arguments.front().type))) {\n"
		"\t\treturn TypeTraitResult::success_false();\n"
		"\t}"),
	(TARGET, "has", "\tif (uses_class_fallback_argument) {\n"
		"\t\treturn std::nullopt;\n"
		"\t}"),
	(TARGET, "absent", "\tfor (const TypeSpecifierNode& argument : arguments) {\n"
		"\t\tconst std::optional<TypeId> imported_argument = tryImportSupportedCanonical(table, argument);"),
	(TARGET, "has", "\t\t\t\tif (canonicalCtorTemplateArgumentBindingViable(constructor, parameter_type, arguments[index], nullptr) == false) {"),
	(TARGET, "has", "\tif (binding.has_value() && !binding->is_valid) {\n"
		"\t\treturn ArgumentConversionInfo{ConversionRank::NoMatch, &parameter_type, false};\n"
		"\t}"),
	(TARGET, "has", "\tfor (size_t index = 0; index < parameter_index; ++index) {\n"
		"\t\tsubstitution_arguments.push_back(table.templateParameter(local_env, static_cast<uint32_t>(index)));\n"
		"\t}"),
	(TARGET, "has", "\t\treturn canonicalByValueClassParameterViable(table, argument_object, imported_argument.type, argument, active);"),
	(TARGET, "has", "\tif (argument_is_prvalue && stripCanonicalTopCv(table, argument).first == parameter_class) {\n"
		"\t\treturn true;\n"
		"\t}"),
	(TARGET, "has", "\t\tif (!declval_argument.is_reference() && !declval_argument.is_rvalue_reference()) {\n"
		"\t\t\tdeclval_argument.set_reference_qualifier(ReferenceQualifier::RValueReference);\n"
		"\t\t}"),
	("src/OverloadResolution.h", "has", "inline bool isCanonicalCtorTemplateArgumentsViable(const ConstructorDeclarationNode& ctor, "
		"std::span<const TypeSpecifierNode> argument_types) {"),
	("src/OverloadResolution.h", "has", "inline bool hasCanonicalRejectedCtorTemplate(const StructTypeInfo& struct_info, "
		"std::span<const TypeSpecifierNode> argument_types) {"),
	("src/OverloadResolution.h", "has", "\tif (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, argument_types)) {\n"
		"\t\treturn false;\n"
		"\t}"),
	("src/OverloadResolution.h", "has", "\treturn isCanonicalCtorTemplateArgumentsViable(ctor, argument_types);"),
	("src/SemanticAnalysis.cpp", "has", "\t\tif (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, "
		"std::span<const TypeSpecifierNode>(&arg_type, 1))) {\n"
		"\t\t\tcontinue;\n"
		"\t\t}"),
	("src/SemanticAnalysis.cpp", "has", "\t\t\t\t\thasCanonicalRejectedCtorTemplate(*member_struct_info, "
		"std::span<const TypeSpecifierNode>(&*arg_type, 1))) {"),
	("src/SemanticAnalysis.cpp", "has", "\t\t(is_brace_init_call || hasCanonicalRejectedCtorTemplate(*struct_info, arg_types));"),
)

# Each mutation must build cleanly and then fail every listed regression.
MUTATIONS = (
	(
		"restore_strict_argument_importer",
		"\t\t\tuses_class_fallback_argument = true;\n"
		"\t\t\timported_argument = importCanonicalStructuralTraitOperand(table, argument);",
		"\t\t\tuses_class_fallback_argument = true;\n"
		"\t\t\timported_argument = importCanonicalType(table, argument);",
		("tests/test_canonical_constructible_deleted_copy_specialization_ret0.cpp",),
	),
	(
		"bypass_deleted_exact_match",
		"\treturn deleted_best_match;",
		"\treturn false;",
		("tests/test_canonical_constructible_deleted_copy_specialization_ret0.cpp",),
	),
	(
		"drop_deleted_flag_gate",
		"\t\tif (!hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Deleted)) {\n"
		"\t\t\treturn false;\n"
		"\t\t}",
		"\t\tif (false) {\n"
		"\t\t\treturn false;\n"
		"\t\t}",
		("tests/test_canonical_constructible_deleted_copy_specialization_ret0.cpp",),
	),
	(
		"bypass_fallback_deferral",
		"\tif (uses_class_fallback_argument) {\n"
		"\t\treturn std::nullopt;\n"
		"\t}",
		"\tif (uses_class_fallback_argument) {\n"
		"\t}",
		("tests/implicit_copy_ctor_cv_deep_ret0.cpp", "tests/test_member_partial_shared_pattern_deleted_ctor_ret0.cpp"),
	),
	(
		"bypass_non_deleted_binding_veto",
		"\t\tif (binding.viable && !canonicalOwnReferenceBindingBetter(deleted_binding, binding, argument_is_lvalue)) {\n"
		"\t\t\treturn false;  // non-deleted constructor binds at least as well\n"
		"\t\t}",
		"\t\tif (false) {\n"
		"\t\t\treturn false;  // non-deleted constructor binds at least as well\n"
		"\t\t}",
		("tests/test_canonical_constructible_deleted_const_ref_ret0.cpp",),
	),
	(
		"bypass_constructor_template_binding_veto",
		"\t\tif (binding.viable && canonicalOwnReferenceBindingBetter(binding, deleted_binding, argument_is_lvalue)) {\n"
		"\t\t\treturn false;  // constructor template has a strictly better reference binding\n"
		"\t\t}",
		"\t\tif (false) {\n"
		"\t\t\treturn false;  // constructor template has a strictly better reference binding\n"
		"\t\t}",
		("tests/test_canonical_constructible_deleted_const_ref_ret0.cpp",),
	),
	(
		"drop_reference_owner_check",
		"\tconst auto [argument_object, argument_cv] = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, argument));\n"
		"\tif (argument_object != target) {",
		"\tconst auto [argument_object, argument_cv] = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, argument));\n"
		"\tif (false) {",
		("tests/test_canonical_constructible_deleted_copy_specialization_ret0.cpp",),
	),
	(
		"ignore_reference_cv_viability",
		"\tif ((argument_cv_bits & ~cv_bits) != 0) {\n"
		"\t\treturn {false, false, 0};  // the reference must preserve the source's cv\n"
		"\t}",
		"\tif (false) {\n"
		"\t\treturn {false, false, 0};  // the reference must preserve the source's cv\n"
		"\t}",
		("tests/test_canonical_constructible_deleted_copy_specialization_ret0.cpp",),
	),
	(
		"ignore_rvalue_reference_binding_rank",
		"\tif (!argument_is_lvalue && lhs.rvalue_reference != rhs.rvalue_reference) {\n"
		"\t\treturn lhs.rvalue_reference;\n"
		"\t}",
		"\tif (false) {\n"
		"\t\treturn lhs.rvalue_reference;\n"
		"\t}",
		("tests/test_canonical_constructible_deleted_const_ref_ret0.cpp",),
	),
	(
		"bypass_ctor_template_volatile_rvalue_viability",
		"\t\t\t\tif (canonicalCtorTemplateArgumentBindingViable(constructor, parameter_type, arguments[index], nullptr) == false) {",
		"\t\t\t\tif (false) {",
		("tests/test_canonical_constructible_volatile_rvalue_ret0.cpp",),
	),
	(
		"bypass_canonical_reference_viability_gate",
		"\tif (binding.has_value() && !binding->is_valid) {\n"
		"\t\treturn ArgumentConversionInfo{ConversionRank::NoMatch, &parameter_type, false};\n"
		"\t}",
		"\tif (false) {\n"
		"\t\treturn ArgumentConversionInfo{ConversionRank::NoMatch, &parameter_type, false};\n"
		"\t}",
		("tests/test_canonical_constructible_volatile_rvalue_ret0.cpp",),
	),
	(
		"restore_single_template_argument_span",
		"\tFlashCpp::InlineVector<TypeId, FlashCpp::InlineVectorSpillFamily::OverloadResolution, 4> substitution_arguments;\n"
		"\tsubstitution_arguments.reserve(parameter_index + 1);\n"
		"\tfor (size_t index = 0; index < parameter_index; ++index) {\n"
		"\t\tsubstitution_arguments.push_back(table.templateParameter(local_env, static_cast<uint32_t>(index)));\n"
		"\t}\n"
		"\tsubstitution_arguments.push_back(deduced);\n"
		"\tconst TypeId substituted = table.substitute(imported_parameter.type, local_env, substitution_arguments);",
		"\tconst TypeId substituted = table.substitute(imported_parameter.type, local_env, std::span<const TypeId>(&deduced, 1));",
		("tests/test_canonical_constructible_volatile_rvalue_ret0.cpp",),
	),
	(
		"bypass_byvalue_ctor_template_copy_viability",
		"\t\treturn canonicalByValueClassParameterViable(table, argument_object, imported_argument.type, argument, active);",
		"\t\treturn true;",
		("tests/test_byvalue_ctor_template_volatile_rvalue_ret0.cpp",),
	),
	(
		"bypass_prvalue_elision_in_byvalue_viability",
		"\tif (argument_is_prvalue && stripCanonicalTopCv(table, argument).first == parameter_class) {\n"
		"\t\treturn true;\n"
		"\t}",
		"\tif (false) {\n"
		"\t\treturn true;\n"
		"\t}",
		("tests/test_byvalue_ctor_template_prvalue_elision_ret0.cpp",),
	),
	(
		"bypass_constructibility_declval_xvalue",
		"\t\tif (!declval_argument.is_reference() && !declval_argument.is_rvalue_reference()) {\n"
		"\t\t\tdeclval_argument.set_reference_qualifier(ReferenceQualifier::RValueReference);\n"
		"\t\t}",
		"\t\tif (false) {\n"
		"\t\t\tdeclval_argument.set_reference_qualifier(ReferenceQualifier::RValueReference);\n"
		"\t\t}",
		("tests/test_byvalue_ctor_template_prvalue_elision_ret0.cpp",),
	),
)

# Overlay mutations touch shared headers/sema sources included by the unity
# shard. "accept" expects the negative regression to compile cleanly on the
# mutated compiler (proving that the bypassed gate is load-bearing); "reject"
# expects the regression to fail its contract, including the emitted
# DiagnosticId multiset for encoded negative names.
OVERLAY_MUTATIONS = (
	(
		"bypass_shared_ctor_template_viability_gate",
		"src/OverloadResolution.h",
		"\tif (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, argument_types)) {\n"
		"\t\treturn false;\n"
		"\t}",
		"\tif (false) {\n"
		"\t\treturn false;\n"
		"\t}",
		("tests/test_byvalue_ctor_template_copy_init_volatile_e1508.cpp",),
		"accept",
	),
	(
		"bypass_member_init_sema_rejection",
		"src/SemanticAnalysis.cpp",
		"\t\t\t\t\thasCanonicalRejectedCtorTemplate(*member_struct_info, "
		"std::span<const TypeSpecifierNode>(&*arg_type, 1))) {",
		"\t\t\t\t\tfalse) {",
		("tests/test_byvalue_ctor_template_member_init_volatile_e1508.cpp",),
		"accept",
	),
	(
		"bypass_nondirect_sema_rejection_classifier",
		"src/SemanticAnalysis.cpp",
		"\t\t(is_brace_init_call || hasCanonicalRejectedCtorTemplate(*struct_info, arg_types));",
		"\t\t(is_brace_init_call || false);",
		("tests/test_byvalue_ctor_template_return_volatile_e1508.cpp",),
		"reject",
	),
)


def expected_diagnostic_ids(file_name: str) -> list[str]:
	"""Mirror Get-FlashCppNegativeNameInfo in RunnerCommon.ps1."""
	if not file_name.endswith(".cpp"):
		return []
	work = file_name[:-4]
	ids = []
	while True:
		match = re.search(r"_e([1-9][0-9]*)$", work)
		if match is None:
			break
		ids.insert(0, match.group(1))
		work = work[:match.start()]
	return ids if ids and work else []


def emitted_diagnostic_ids(compiler_output: str) -> list[str]:
	"""Mirror Get-FlashCppPlainDiagnosticIds in RunnerCommon.ps1."""
	ids = []
	for line in compiler_output.splitlines():
		if not line.strip():
			continue
		first = line.lstrip()[0]
		if first == "\x1b" or first == "[":
			continue
		match = re.search(r"^.*\[[A-Za-z][A-Za-z0-9_]*#(\d+)\]\s*$", line)
		if match is not None:
			ids.append(match.group(1))
	return ids


def check_test_contract(file_name: str, returncode: int, compiler_output: str, obj_path: Path) -> str | None:
	"""Return None when the outcome satisfies the test's contract, else the mismatch."""
	expected = expected_diagnostic_ids(file_name)
	if expected:
		if returncode != 1 or obj_path.exists():
			return f"exit {returncode} (expected source rejection exit 1 and no object)"
		emitted = emitted_diagnostic_ids(compiler_output)
		if Counter(emitted) != Counter(expected):
			return f"diagnostic mismatch: expected {expected}, emitted {emitted}"
		return None
	return None if returncode == 0 else f"exit {returncode}"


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


def msvc_environment():
	if sys.platform != "win32":
		raise RuntimeError("mutation build requires Windows MSVC")
	program_files = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
	vswhere = Path(program_files) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
	if vswhere.exists():
		found = subprocess.run(
			[str(vswhere), "-latest", "-products", "*", "-find", r"VC\Auxiliary\Build\vcvars64.bat"],
			capture_output=True, text=True, check=True).stdout.splitlines()
		vcvars = Path(found[0].strip()) if found else None
	else:
		vcvars = None
	if vcvars is None or not vcvars.exists():
		vcvars = Path(r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat")
	if not vcvars.exists():
		raise RuntimeError("vcvars64.bat not found")
	listing = subprocess.run(["cmd", "/c", str(vcvars), "&&", "set"], capture_output=True, text=True, check=True).stdout
	env = dict(os.environ)
	for line in listing.splitlines():
		if "=" in line:
			key, value = line.split("=", 1)
			env[key] = value
	tools = Path(env["VCToolsInstallDir"]) / "bin" / "Hostx64" / "x64"
	cl, link = tools / "cl.exe", tools / "link.exe"
	if not cl.exists() or not link.exists():
		raise RuntimeError("MSVC cl.exe/link.exe not found under " + str(tools))
	return env, cl, link


def link_baseline_objects(scratch: Path) -> list[str]:
	baseline = ROOT / OBJ_DIR
	objects = sorted(baseline.glob("*.obj"))
	if not objects:
		raise RuntimeError("baseline objects missing; run .\\build_flashcpp.bat first")
	linked = []
	for obj in objects:
		if obj.name == "UnitySupport.obj":
			continue
		destination = scratch / obj.name
		try:
			os.link(obj, destination)
		except OSError:
			shutil.copy2(obj, destination)
		linked.append(str(destination))
	return linked


def run_mutation(name: str, before: str, after: str, tests: tuple[str, ...], env, cl: Path, link: Path,
	scratch_root: Path, src_cache: Path, relative: str = TARGET, expected: str = "reject") -> str | None:
	text = read_text(ROOT, relative)
	if text.count(before) != 1:
		return f"anchor count is {text.count(before)}"
	scratch = scratch_root / name
	scratch.mkdir()
	src = scratch / "src"
	src.mkdir()
	for item in src_cache.iterdir():
		destination = src / item.name
		if item.is_dir():
			shutil.copytree(item, destination, copy_function=os.link)
		else:
			os.link(item, destination)
	mutated = scratch / relative
	mutated.unlink()
	mutated.write_text(text.replace(before, after), encoding="utf-8")
	objects = link_baseline_objects(scratch)
	unity_obj = scratch / "UnitySupport.obj"
	compile_cmd = [
		str(cl), "/c", f"/I{src}", f"/I{ROOT / 'external'}",
		f"/I{ROOT / 'tests/external/doctest'}", "/Zi", "/nologo", "/W1", "/WX-",
		"/diagnostics:column", "/MP", "/Od", "/D", "_CRT_SECURE_NO_WARNINGS",
		"/D", "_SILENCE_ALL_CXX17_DEPRECATION_WARNINGS", "/Gm-", "/EHsc", "/MD",
		"/GS", "/fp:precise", "/Zc:wchar_t", "/Zc:forScope", "/Zc:inline",
		"/std:c++20", f"/Fo{unity_obj}", f"/Fd{scratch / 'vc143.pdb'}",
		"/external:W1", "/Gd", "/TP", "/FC", "/errorReport:queue", "/bigobj",
		str(src / Path(UNITY_SHARD).name),
	]
	compiled = subprocess.run(compile_cmd, cwd=ROOT, env=env, capture_output=True, text=True)
	if compiled.returncode != 0:
		return "mutated compiler failed to build: " + compiled.stdout.strip()[-300:]
	exe = scratch / "FlashCppMut.exe"
	link_cmd = [
		str(link), "/ERRORREPORT:QUEUE", f"/OUT:{exe}", "/NOLOGO",
		"ws2_32.lib", "kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib",
		"comdlg32.lib", "advapi32.lib", "shell32.lib", "ole32.lib", "oleaut32.lib",
		"uuid.lib", "odbc32.lib", "odbccp32.lib",
		"/DEBUG:FULL", f"/PDB:{scratch / 'FlashCppMut.pdb'}", "/STACK:33554432",
		"/TLBID:1", "/DYNAMICBASE", "/NXCOMPAT", f"/IMPLIB:{scratch / 'FlashCppMut.lib'}",
		"/MACHINE:X64", str(unity_obj),
	] + objects
	linked_exe = subprocess.run(link_cmd, cwd=ROOT, env=env, capture_output=True, text=True)
	if linked_exe.returncode != 0:
		return "mutated compiler failed to link: " + linked_exe.stdout.strip()[-300:]
	for test in tests:
		obj_path = scratch / (Path(test).stem + ".obj")
		if obj_path.exists():
			obj_path.unlink()
		regressed = subprocess.run(
			[str(exe), "-o", str(obj_path), str(ROOT / test)],
			cwd=ROOT, capture_output=True, text=True)
		output = regressed.stdout + regressed.stderr
		contract_error = check_test_contract(Path(test).name, regressed.returncode, output, obj_path)
		if expected == "accept" and regressed.returncode != 0:
			return f"{test} rejected the mutation (expected clean acceptance): {output.strip()[-200:]}"
		if expected == "reject" and contract_error is None:
			return f"{test} satisfied its contract despite the mutation"
	return None


def run_mutations() -> int:
	env, cl, link = msvc_environment()
	failed = 0
	with tempfile.TemporaryDirectory(prefix="flashcpp-deleted-ctor-") as scratch_root:
		root = Path(scratch_root)
		src_cache = root / "src_cache"
		shutil.copytree(ROOT / "src", src_cache)
		for name, before, after, tests in MUTATIONS:
			reason = run_mutation(name, before, after, tests, env, cl, link, root, src_cache)
			if reason is None:
				print(f"OK   {name}: regressions detected the mutation", flush=True)
			else:
				print(f"FAIL {name}: {reason}", flush=True)
				failed += 1
		for name, relative, before, after, tests, expected in OVERLAY_MUTATIONS:
			reason = run_mutation(name, before, after, tests, env, cl, link, root, src_cache, relative, expected)
			if reason is None:
				print(f"OK   {name}: regressions detected the mutation", flush=True)
			else:
				print(f"FAIL {name}: {reason}", flush=True)
				failed += 1
	return failed


def main() -> int:
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("--mutations", action="store_true", help="verify that bypasses are rejected by the regression")
	options = parser.parse_args()
	failures = check_tree(ROOT)
	for failure in failures:
		print("FAIL", failure)
	if failures:
		return 1
	print("OK   canonical deleted same-type constructibility ownership")
	if options.mutations:
		return run_mutations()
	return 0


if __name__ == "__main__":
	sys.exit(main())
