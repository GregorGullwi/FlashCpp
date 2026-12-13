#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
. "$SCRIPT_DIR/runner_common.sh"

failures=0
assert_runner() {
	if "$1"; then printf 'PASS: %s\n' "$2"; else printf 'FAIL: %s\n' "$2"; failures=$((failures + 1)); fi
}

temp_root=$(mktemp -d)
trap 'rm -rf "$temp_root"' EXIT
mkdir -p "$temp_root/repo/src"
printf 'binary\n' > "$temp_root/repo/FlashCpp"
printf 'source\n' > "$temp_root/repo/src/source.cpp"
touch -t 202608240100 "$temp_root/repo/FlashCpp"
touch -t 202608240101 "$temp_root/repo/src/source.cpp"
if runner_binary_is_fresh "$temp_root/repo/FlashCpp" "$temp_root/repo"; then stale_ok=false; else stale_ok=true; fi
assert_runner "$stale_ok" "stale compiler timestamps are rejected"

[ "$(runner_test_kind test_compile_only.cpp "$SCRIPT_DIR/fixtures/invalid_multi_tu/runner_self_skipped_ret0/only_support.cpp" "" "" "")" = "compile-only" ] && kind_ok=true || kind_ok=false
assert_runner "$kind_ok" "eligible sources without main are scheduled as compile-only"

[ "$(runner_test_kind sample_e1001.cpp "$SCRIPT_DIR/fixtures/invalid_multi_tu/runner_self_skipped_ret0/only_support.cpp" "" "" "")" = "compile-failure" ] && encoded_kind_ok=true || encoded_kind_ok=false
assert_runner "$encoded_kind_ok" "encoded negative names are classified before main detection"

malformed_name_ok=true
for malformed_candidate in sample_e01.cpp sample_e0.cpp sample_e+1.cpp sample_e.cpp sample_e1001_e01.cpp; do
	runner_classify_negative_name "$malformed_candidate"
	[ "$RUNNER_NEGATIVE_NAME_KIND" = "malformed" ] || malformed_name_ok=false
done
assert_runner "$malformed_name_ok" "malformed diagnostic-looking terminal names are rejected"

expected_ids=$(runner_expected_diagnostic_ids sample_e1001_e1001_e1051.cpp)
if [ "$expected_ids" = $'1001\n1001\n1051' ]; then repeated_ids_ok=true; else repeated_ids_ok=false; fi
assert_runner "$repeated_ids_ok" "filename extraction preserves repeated diagnostic IDs"

if runner_linux_return_is_valid test_invalid_ret256.cpp; then range_ok=false; else range_ok=true; fi
assert_runner "$range_ok" "Linux return encodings above 255 are rejected"

diag_file="$temp_root/diag_output.txt"
printf '%s\n' \
	$(printf '\033[31m[ERROR][Parser] C:\\src\\t.cpp:3:7: error: decorated copy [SomeDiagnostic#1001]\033[0m') \
	'C:\src\t.cpp:3:7: error: plain primary [SomeDiagnostic#1001]' \
	'C:\src\t.cpp:4:2: warning: plain repeated diagnostic [OtherName#1001]' \
	'C:\src\t.cpp:5:9: error: plain note-role replacement [SomeNote#1051]' \
	"  in instantiation of 'X' requested here" \
	'[Progress] Preprocessing complete: 9 lines' > "$diag_file"
emitted_ids=$(runner_plain_emitted_diagnostic_ids "$(cat "$diag_file")")
if [ "$emitted_ids" = $'1001\n1001\n1051' ]; then
	emission_ok=true
else
	emission_ok=false
fi
assert_runner "$emission_ok" "plain diagnostics contribute only ID numbers while decorated copies are excluded"

runner_compare_diagnostic_id_multisets "$expected_ids" "$emitted_ids"
[ "$RUNNER_DIAG_COMPARISON" = "match" ] && match_ok=true || match_ok=false
assert_runner "$match_ok" "identical diagnostic ID multisets match"

runner_compare_diagnostic_id_multisets "$expected_ids" $'1001\n1051\n1051'
if [ "$RUNNER_DIAG_COMPARISON" = "mismatch" ] &&
	printf '%s' "$RUNNER_DIAG_DETAIL" | grep -qF 'missing 1001 x1' &&
	printf '%s' "$RUNNER_DIAG_DETAIL" | grep -qF 'excess 1051 x1'; then
	multiset_mismatch_ok=true
else
	multiset_mismatch_ok=false
fi
assert_runner "$multiset_mismatch_ok" "missing and excess diagnostic occurrences are counted"

runner_evaluate_negative_result sample_e1001_e1001_e1051.cpp "$RUNNER_INTERNAL_FAILURE_EXIT" no "$(cat "$diag_file")"
[ "$RUNNER_NEGATIVE_RESULT" = "bad" ] && printf '%s' "$RUNNER_NEGATIVE_DETAIL" | grep -qF 'internal failure'
internal_status_ok=$?
[ "$internal_status_ok" -eq 0 ] && internal_guard_ok=true || internal_guard_ok=false
assert_runner "$internal_guard_ok" "internal compiler status cannot pass even when expected IDs were emitted"

runner_evaluate_negative_result sample_e1001_e1001_e1051.cpp "$RUNNER_SOURCE_REJECTION_EXIT" no "$(cat "$diag_file")"
[ "$RUNNER_NEGATIVE_RESULT" = "ok" ] && clean_negative_ok=true || clean_negative_ok=false
assert_runner "$clean_negative_ok" "clean source rejection with the exact ID multiset passes"

if runner_validate_negative_names "$REPO_ROOT"; then
	inventory_ok=true
else
	inventory_ok=false
fi
assert_runner "$inventory_ok" "diagnostic filenames contain no malformed or legacy _fail.cpp names"

mkdir -p "$temp_root/legacy_name_repo/tests"
touch "$temp_root/legacy_name_repo/tests/old_fail.cpp"
if runner_validate_negative_names "$temp_root/legacy_name_repo"; then
	legacy_name_ok=false
else
	printf '%s' "$RUNNER_NEGATIVE_NAME_ERROR" | grep -qF 'classification was removed' && legacy_name_ok=true || legacy_name_ok=false
fi
assert_runner "$legacy_name_ok" "legacy _fail.cpp names are rejected after the inventory removal"

mkdir -p "$temp_root/manifest_tests"
touch "$temp_root/manifest_tests/positive_ret0.cpp"
manifest="$temp_root/expected_failures.tsv"
printf 'test\tstage\tremoval_boundary\treason\npositive_ret0.cpp\tcompile\tboundary-3\tknown compiler defect\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests" &&
	[ "${RUNNER_EXPECTED_STAGE_BY_NAME[positive_ret0.cpp]}" = "compile" ]; then
	manifest_ok=true
else
	manifest_ok=false
fi
assert_runner "$manifest_ok" "a well-formed positive expected-failure manifest loads"

if runner_validate_expected_failure_schedule ""; then
	manifest_schedule_ok=true
else
	manifest_schedule_ok=false
fi
assert_runner "$manifest_schedule_ok" "a manifest entry for a scheduled regular test is accepted"

if runner_validate_expected_failure_schedule "positive_ret0.cpp"; then
	unscheduled_manifest_ok=false
else
	printf '%s' "$RUNNER_EXPECTED_FAILURE_ERROR" | grep -qF 'not a scheduled regular test' && unscheduled_manifest_ok=true || unscheduled_manifest_ok=false
fi
assert_runner "$unscheduled_manifest_ok" "manifest entries for excluded or support sources are rejected"

printf 'test\tstage\tremoval_boundary\treason\npositive_ret0.cpp\tcompile\tboundary-3\tfirst\npositive_ret0.cpp\tlink\tboundary-4\tduplicate\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests"; then duplicate_manifest_ok=false; else duplicate_manifest_ok=true; fi
assert_runner "$duplicate_manifest_ok" "duplicate expected-failure rows are rejected"

printf 'test\tstage\tremoval_boundary\treason\npositive_ret0.cpp\tparse\tboundary-3\tbad stage\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests"; then bad_stage_ok=false; else bad_stage_ok=true; fi
assert_runner "$bad_stage_ok" "invalid expected-failure stages are rejected"

printf 'test\tstage\tremoval_boundary\treason\nmissing.cpp\tcompile\tboundary-3\tmissing file\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests"; then missing_manifest_file_ok=false; else missing_manifest_file_ok=true; fi
assert_runner "$missing_manifest_file_ok" "expected-failure rows for missing tests are rejected"

touch "$temp_root/manifest_tests/negative_e1001.cpp"
printf 'test\tstage\tremoval_boundary\treason\nnegative_e1001.cpp\tcompile\tboundary-3\tnegative test\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests"; then negative_manifest_ok=false; else negative_manifest_ok=true; fi
assert_runner "$negative_manifest_ok" "negative tests cannot enter the positive expected-failure manifest"

printf 'test\tstage\tremoval_boundary\treason\npositive_ret0.cpp\tcompile\tboundary-3\n' > "$manifest"
if runner_validate_expected_failures "$manifest" "$temp_root/manifest_tests"; then malformed_manifest_ok=false; else malformed_manifest_ok=true; fi
assert_runner "$malformed_manifest_ok" "malformed expected-failure rows are rejected"

runner_evaluate_expected_stage compile success
[ "$RUNNER_EXPECTATION_RESULT" = "stale" ] && stale_success_ok=true || stale_success_ok=false
assert_runner "$stale_success_ok" "expected failure followed by success is stale"

runner_evaluate_expected_stage compile link
[ "$RUNNER_EXPECTATION_RESULT" = "stale" ] && wrong_stage_ok=true || wrong_stage_ok=false
assert_runner "$wrong_stage_ok" "a different terminal failure stage is stale"

runner_evaluate_expected_stage compile compile
[ "$RUNNER_EXPECTATION_RESULT" = "expected" ] && expected_stage_ok=true || expected_stage_ok=false
assert_runner "$expected_stage_ok" "the exact expected terminal stage matches"

FLASHCPP_PIE_MODE=supported
[ "$(runner_pie_mode)" = supported ] && pie_supported_ok=true || pie_supported_ok=false
assert_runner "$pie_supported_ok" "PIE supported gate is explicit and testable"
FLASHCPP_PIE_MODE=unsupported
[ "$(runner_pie_mode)" = unsupported ] && pie_unsupported_ok=true || pie_unsupported_ok=false
assert_runner "$pie_unsupported_ok" "PIE unsupported gate is explicit and testable"
unset FLASHCPP_PIE_MODE

ci_path="$temp_root/runner.tsv"
runner_ci_init "$ci_path"
runner_ci_record "$ci_path" test fixture failed $'line one\nline two'
[ "$(wc -l < "$ci_path")" -eq 2 ] && grep -q $'^flashcpp-runner-v1\ttest\tfixture\tfailed\tline one line two$' "$ci_path" && ci_ok=true || ci_ok=false
assert_runner "$ci_ok" "CI records use the stable tab-separated schema"

if command -v clang++ >/dev/null 2>&1 && timeout --version 2>/dev/null | grep -q 'GNU coreutils'; then
	success_ci="$temp_root/success.tsv"
	success_output="$temp_root/success.out"
	bash "$REPO_ROOT/tests/run_all_tests.sh" --clang --multi-tu-root "$SCRIPT_DIR/fixtures/multi_tu_success" --ci-output "$success_ci" runner_self_multi_ret42 >"$success_output" 2>&1
	[ $? -eq 0 ] &&
		grep -q $'flashcpp-runner-v1\tsummary\tall\tsuccess' "$success_ci" &&
		grep -q 'link mode: no-pie' "$success_output" &&
		multi_success_ok=true || multi_success_ok=false
	assert_runner "$multi_success_ok" "successful multi-TU fixture compiles, links, and runs"

	if [ "$(runner_pie_mode)" = "supported" ]; then
		pie_ci="$temp_root/pie.tsv"
		pie_output="$temp_root/pie.out"
		bash "$REPO_ROOT/tests/run_all_tests.sh" --clang --pie --multi-tu-root "$SCRIPT_DIR/fixtures/multi_tu_success" --ci-output "$pie_ci" runner_self_multi_ret42 >"$pie_output" 2>&1
		[ $? -eq 0 ] && grep -q $'flashcpp-runner-v1\tsummary\tall\tsuccess' "$pie_ci" && grep -q 'link mode: pie' "$pie_output" && pie_functional_ok=true || pie_functional_ok=false
		assert_runner "$pie_functional_ok" "PIE multi-TU fixture links and runs when ELF PIE is supported"
	fi

	failure_ci="$temp_root/failure.tsv"
	FLASHCPP_RERUN_PHASE=1 bash "$REPO_ROOT/tests/run_all_tests.sh" --clang --multi-tu-root "$SCRIPT_DIR/fixtures/multi_tu_failure" --ci-output "$failure_ci" runner_self_multi_link_fail_ret0 >/dev/null 2>&1
	[ $? -ne 0 ] && grep -q $'\tlink-failed\t' "$failure_ci" && multi_failure_ok=true || multi_failure_ok=false
	assert_runner "$multi_failure_ok" "failing multi-TU fixture reports a machine-readable link failure"

	invalid_ci="$temp_root/invalid.tsv"
	bash "$REPO_ROOT/tests/run_all_tests.sh" --clang --multi-tu-root "$SCRIPT_DIR/fixtures/invalid_multi_tu" --ci-output "$invalid_ci" runner_self_skipped_ret0 >/dev/null 2>&1
	[ $? -ne 0 ] && grep -q $'\tinvalid-multi-tu\t' "$invalid_ci" && skipped_ok=true || skipped_ok=false
	assert_runner "$skipped_ok" "discovered but unschedulable multi-TU sources fail discovery"

	return_ci="$temp_root/return.tsv"
	# The encoded-return preflight is Linux-only by contract (Windows exit
	# statuses are not truncated to 0-255), so its self-test must be too.
	if [ "$(uname -s 2>/dev/null)" = "Linux" ]; then
		bash "$REPO_ROOT/tests/run_all_tests.sh" --clang --multi-tu-root "$SCRIPT_DIR/fixtures/invalid_return" --ci-output "$return_ci" runner_self_ret256 >/dev/null 2>&1
		[ $? -ne 0 ] && grep -q $'\tinvalid-return\t' "$return_ci" && invalid_return_ok=true || invalid_return_ok=false
		assert_runner "$invalid_return_ok" "runner preflight rejects encoded Linux returns above 255"
	else
		printf 'SKIP: encoded-return preflight check requires Linux\n'
	fi
else
	printf 'SKIP: functional multi-TU and PIE checks require clang++ and timeout\n'
fi

migration_output=$'Diagnostics emitted outside DiagnosticEngine: 1\n'
migration_output+=$'Token replays: 2\n'
migration_output+=$'Post-parse parser typing queries: 3\n'
migration_output+=$'AST-to-IR semantic queries: 4\n'
migration_output+=$'Codegen-to-parser callbacks: 5\n'
migration_output+=$'TemplateEngine old-engine routes: 6\n'
migration_output+=$'Dollar identity recoveries: 7\n'
migration_output+=$'DeclarationBuilder publishes: 8\n'
migration_output+=$'Unscoped-enum TypeIndex fallbacks: 9\n'
migration_output+=$'Canonical structural trait fallbacks: 10\n'
migration_output+=$'Canonical TypeIndex EntityId import recoveries: 12\n'
migration_output+=$'Lazy-constraint trait fallbacks: 11\n'
migration_output+=$'Partial-pattern name-lookup fallbacks: 13\n'
migration_output+=$'Canonical shape import gaps: 0\n'
migration_output+=$'Canonical conversion compatibility fallbacks: 14\n'
migration_output+=$'Class integral reconstructions member_owner: 17\n'
migration_output+=$'Class integral reconstructions type_info: 16\n'
migration_output+=$'Class integral reconstructions declaration: 15\n'
declare -A RUNNER_MIGRATION_COUNTER_VALUES=()
if runner_parse_migration_counter_values "$migration_output" &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[outside_engine]}" = 1 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[unscoped_enum_typeindex_fallback]}" = 9 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[canonical_structural_trait_fallback]}" = 10 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[canonical_type_entity_import_recovery]}" = 12 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[lazy_constraint_trait_fallback]}" = 11 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[partial_pattern_name_fallback]}" = 13 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[canonical_shape_import_gap]}" = 0 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[canonical_conversion_compatibility_fallback]}" = 14 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[class_integral_declaration]}" = 15 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[class_integral_type_info]}" = 16 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[class_integral_member_owner]}" = 17 ] &&
	[ "${RUNNER_MIGRATION_COUNTER_VALUES[template_old_engine]}" = 6 ]; then
	migration_parse_ok=true
else
	migration_parse_ok=false
fi
assert_runner "$migration_parse_ok" "migration telemetry parses every supported counter line"

if runner_parse_migration_counter_values 'compiler crashed without telemetry'; then
	missing_migration_ok=false
else
	missing_migration_ok=true
fi
assert_runner "$missing_migration_ok" "output missing migration telemetry yields no values"

[ "$(runner_migration_counter_baseline_status 3 3)" = Ok ] && counter_ok_status=true || counter_ok_status=false
[ "$(runner_migration_counter_baseline_status 2 3)" = Improved ] && counter_improved_status=true || counter_improved_status=false
[ "$(runner_migration_counter_baseline_status 4 3)" = Regressed ] && counter_regressed_status=true || counter_regressed_status=false
assert_runner "$counter_ok_status" "counts equal to the baseline pass"
assert_runner "$counter_improved_status" "counts below the baseline ratchet down without failing"
assert_runner "$counter_regressed_status" "counts above the baseline are regressions"

resolve_root="$temp_root/resolve_repo"
mkdir -p "$resolve_root/x64/Sharded" "$resolve_root/x64/Debug"
printf 'linux\n' > "$resolve_root/x64/Sharded/FlashCpp"
printf 'windows\n' > "$resolve_root/x64/Debug/FlashCpp.exe"
touch -t 202608240200 "$resolve_root/x64/Sharded/FlashCpp"
touch -t 202608240100 "$resolve_root/x64/Debug/FlashCpp.exe"
if runner_resolve_flashcpp_compiler_path "$resolve_root" &&
	[ "$RUNNER_FLASHCPP_COMPILER_PATH" = "$resolve_root/x64/Sharded/FlashCpp" ]; then
	resolve_compiler_ok=true
else
	resolve_compiler_ok=false
fi
assert_runner "$resolve_compiler_ok" "runner_resolve_flashcpp_compiler_path selects the newest FlashCpp binary under x64"

[ "$failures" -eq 0 ] || exit 1
printf 'Runner self-tests passed\n'
