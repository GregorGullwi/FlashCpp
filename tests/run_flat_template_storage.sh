#!/usr/bin/env bash
# Static inventory of the remaining process-global flat class-template storage.
#
# Every remaining read or write of TemplateRegistry::specializations_ and
# instantiations_ is inventoried with a boundary-6 removal target. Counts may
# only ratchet downward, a new site fails the check, and reintroducing the
# retired process-global InstantiationQueue or its flat key fails as well.
#
# Usage:
#   bash tests/run_flat_template_storage.sh
#   bash tests/run_flat_template_storage.sh --update-baseline

set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$script_dir/.." && pwd)"
cd "$repo_root"

python_bin=""
if command -v python3 >/dev/null 2>&1; then
	python_bin=python3
elif command -v python >/dev/null 2>&1; then
	python_bin=python
else
	echo "ERROR: python not found" >&2
	exit 1
fi

args=(tests/architecture/check_flat_template_storage.py)
if [[ "${1:-}" == "--update-baseline" ]]; then
	args+=(--update-baseline)
fi
"$python_bin" "${args[@]}"
