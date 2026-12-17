# Static inventory of the remaining process-global flat class-template storage.
#
# Every remaining read or write of TemplateRegistry::specializations_ and
# instantiations_ is inventoried with a boundary-6 removal target. Counts may
# only ratchet downward, a new site fails the check, and reintroducing the
# retired process-global InstantiationQueue or its flat key fails as well.
#
# Usage:
#   pwsh tests/run_flat_template_storage.ps1
#   pwsh tests/run_flat_template_storage.ps1 -UpdateBaseline

param(
	[switch]$UpdateBaseline = $false
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $scriptDir
Set-Location $repoRoot

$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) {
	$python = Get-Command python3 -ErrorAction SilentlyContinue
}
if (-not $python) {
	Write-Host "ERROR: python not found" -ForegroundColor Red
	exit 1
}

$arguments = @("tests/architecture/check_flat_template_storage.py")
if ($UpdateBaseline) {
	$arguments += "--update-baseline"
}
& $python.Source @arguments
exit $LASTEXITCODE
