#!/usr/bin/env bash
# Migration counter baseline check for FlashCpp (bash)
#
# Enforces directional compatibility counters over a fixed corpus
# (front-end rearchitecture, architecture boundaries 0 and 4). Counts may
# only ratchet downward; an increase fails the run.
#
# Usage:
#   bash tests/run_migration_counters.sh
#   bash tests/run_migration_counters.sh --update-baseline

set -euo pipefail

update_baseline=0
if [ "${1:-}" = '--update-baseline' ]; then
	update_baseline=1
elif [ "$#" -ne 0 ]; then
	printf 'Usage: %s [--update-baseline]\n' "$0" >&2
	exit 1
fi

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)
# shellcheck source=runner/runner_common.sh
. "$script_dir/runner/runner_common.sh"

declare -A RUNNER_MIGRATION_COUNTER_VALUES=()

baseline_path="$script_dir/migration_counters/corpus_baseline.tsv"
temp_dir=$(mktemp -d /tmp/flashcpp_counters_XXXXXX)
trap 'rm -rf "$temp_dir"' EXIT

cd "$repo_root"

printf '==============================================\n'
printf 'FlashCpp Migration Counter Check\n'
printf '==============================================\n\n'

if ! runner_resolve_flashcpp_compiler_path "$repo_root"; then
	printf 'ERROR: FlashCpp compiler not found under x64/. Run make sharded or .\\build_flashcpp.bat first.\n' >&2
	exit 1
fi
flashcpp_bin="$RUNNER_FLASHCPP_COMPILER_PATH"

if ! runner_binary_is_fresh "$flashcpp_bin" "$repo_root"; then
	printf 'ERROR: Compiler binary is older than %s. Rebuild the compiler and retry.\n' "$RUNNER_NEWEST_SOURCE" >&2
	exit 1
fi

if [ ! -f "$baseline_path" ]; then
	printf 'ERROR: Baseline file not found: %s\n' "$baseline_path" >&2
	exit 1
fi

declare -a entry_paths=()
declare -a entry_counters=()
declare -a entry_baselines=()
declare -a baseline_lines=()
declare -a entry_line_indices=()
declare -A unique_paths=()
declare -A entry_index_by_line=()
while IFS= read -r line || [ -n "${line:-}" ]; do
	baseline_lines+=("$line")
	[ -z "${line:-}" ] && continue
	[[ "$line" == \#* ]] && continue
	IFS=$'\t' read -r path counter baseline <<< "$line"
	if ! [[ "$baseline" =~ ^[0-9]+$ ]]; then
		printf 'ERROR: Malformed baseline line (expected path, counter, count): %s\t%s\t%s\n' "$path" "$counter" "$baseline" >&2
		exit 1
	fi
	entry_paths+=("$path")
	entry_counters+=("$counter")
	entry_baselines+=("$baseline")
	entry_line_indices+=( $(( ${#baseline_lines[@]} - 1 )) )
	entry_index_by_line[${entry_line_indices[-1]}]=$(( ${#entry_paths[@]} - 1 ))
	unique_paths["$path"]=1
done < "$baseline_path"

if [ "${#entry_paths[@]}" -eq 0 ]; then
	printf 'ERROR: Baseline file contains no corpus entries.\n' >&2
	exit 1
fi

declare -A compiled_values=()
declare -A integral_totals=([class_integral_declaration]=0 [class_integral_type_info]=0 [class_integral_member_owner]=0)
declare -a unmeasurable=()
declare -a regressions=()
declare -a improvements=()
index=0

for path in $(printf '%s\n' "${!unique_paths[@]}" | sort); do
	source_path="$repo_root/$path"
	if [ ! -f "$source_path" ]; then
		unmeasurable+=("$path (missing source file)")
		continue
	fi
	index=$((index + 1))
	obj_path="$temp_dir/corpus_$index.obj"
	output=$("$flashcpp_bin" --perf-stats -o "$obj_path" "$source_path" 2>&1 || true)
	if ! runner_parse_migration_counter_values "$output"; then
		unmeasurable+=("$path (missing telemetry; compiler crashed or exited early)")
		continue
	fi
	for counter in "${!RUNNER_MIGRATION_COUNTER_VALUES[@]}"; do
		compiled_values["$path"$'\t'"$counter"]="${RUNNER_MIGRATION_COUNTER_VALUES[$counter]}"
		if [[ "$counter" == class_integral_* && "${RUNNER_MIGRATION_COUNTER_VALUES[$counter]}" != 0 ]]; then
			integral_totals[$counter]=$((integral_totals[$counter] + RUNNER_MIGRATION_COUNTER_VALUES[$counter]))
			printf 'Unbound integral reconstruction: %s %s=%s\n' "$path" "$counter" "${RUNNER_MIGRATION_COUNTER_VALUES[$counter]}"
		fi
	done
done
for counter in "${!integral_totals[@]}"; do
	printf 'Migration corpus total %s=%s\n' "$counter" "${integral_totals[$counter]}"
done

for i in "${!entry_paths[@]}"; do
	path="${entry_paths[$i]}"
	counter="${entry_counters[$i]}"
	baseline="${entry_baselines[$i]}"
	key="$path"$'\t'"$counter"
	actual="${compiled_values[$key]-}"
	if [ -z "$actual" ]; then
		unmeasurable+=("$path ($counter telemetry missing)")
		continue
	fi
	status=$(runner_migration_counter_baseline_status "$actual" "$baseline")
	printf '%s  %s=%s  baseline=%s  [%s]\n' "$path" "$counter" "$actual" "$baseline" "$status"
	case "$status" in
		Regressed) regressions+=("$path [$counter]: baseline $baseline, now $actual") ;;
		Improved) improvements+=("$path [$counter]: baseline $baseline, now $actual") ;;
	esac
done

if [ "$update_baseline" -eq 1 ]; then
	if [ "${#unmeasurable[@]}" -gt 0 ]; then
		printf 'Refusing to update the baseline while corpus entries are unmeasurable:\n' >&2
		printf '  %s\n' "${unmeasurable[@]}" >&2
		exit 1
	fi
	# Ratchet in place: only lower values that improved. Rewriting the whole file
	# from measurements reorders rows, drops hand-written comments and duplicates,
	# and produces an unreadable diff for what is usually a handful of changes.
	declare -A updated_line_values=()
	lowered=0
	for i in "${!entry_paths[@]}"; do
		key="${entry_paths[$i]}"$'\t'"${entry_counters[$i]}"
		actual="${compiled_values[$key]-}"
		if [ -n "$actual" ] && [ "$actual" -lt "${entry_baselines[$i]}" ]; then
			updated_line_values[${entry_line_indices[$i]}]="$actual"
			lowered=$((lowered + 1))
		fi
	done
	{
		for i in "${!baseline_lines[@]}"; do
			if [[ -v updated_line_values[$i] ]]; then
				line_index=$i
				entry_index=-1
				for e in "${!entry_line_indices[@]}"; do
					if [ "${entry_line_indices[$e]}" -eq "$line_index" ]; then
						entry_index=$e
						break
					fi
				done
				printf '%s\t%s\t%s\n' "${entry_paths[$entry_index]}" "${entry_counters[$entry_index]}" "${updated_line_values[$i]}"
			else
				printf '%s\n' "${baseline_lines[$i]}"
			fi
		done
	} > "$baseline_path"
	printf 'Baseline updated: %s (%s value(s) lowered)\n' "$baseline_path" "$lowered"
	exit 0
fi

printf '\n'
if [ "${#unmeasurable[@]}" -gt 0 ]; then
	printf '=== Unmeasurable corpus entries ===\n'
	printf '  %s\n' "${unmeasurable[@]}"
fi
if [ "${#regressions[@]}" -gt 0 ]; then
	printf '=== Counter regressions ===\n'
	printf '  %s\n' "${regressions[@]}"
fi
if [ "${#improvements[@]}" -gt 0 ]; then
	printf 'Improvements recorded (lower the baseline with --update-baseline):\n'
	printf '  %s\n' "${improvements[@]}"
fi

if [ "${#regressions[@]}" -gt 0 ] || [ "${#unmeasurable[@]}" -gt 0 ]; then
	printf '\nRESULT: FAILED - migration counters moved in the wrong direction or became unmeasurable\n'
	exit 1
fi
printf 'RESULT: OK - all migration counters within baseline\n'
