$script:FlashCppSourceRejectionExit = 1
$script:FlashCppInternalFailureExit = 2

function Get-FlashCppRelevantSourceFiles {
	param([string]$RepoRoot)

	$files = @(
		Get-ChildItem -LiteralPath (Join-Path $RepoRoot "src") -Recurse -File -ErrorAction SilentlyContinue |
			Where-Object { $_.Extension -in ".cpp", ".h", ".hpp" }
	)
	foreach ($relativePath in @("FlashCpp.vcxproj", "FlashCppMSVC.vcxproj", "Makefile", "build_flashcpp.bat")) {
		$path = Join-Path $RepoRoot $relativePath
		if (Test-Path -LiteralPath $path -PathType Leaf) {
			$files += Get-Item -LiteralPath $path
		}
	}
	return $files
}

function Test-FlashCppBinaryFreshness {
	param(
		[string]$BinaryPath,
		[System.IO.FileInfo[]]$SourceFiles
	)

	$binary = Get-Item -LiteralPath $BinaryPath
	$newestSource = $SourceFiles | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
	if ($null -eq $newestSource -or $binary.LastWriteTimeUtc -ge $newestSource.LastWriteTimeUtc) {
		return [pscustomobject]@{ IsFresh = $true; NewestSource = $null }
	}
	return [pscustomobject]@{ IsFresh = $false; NewestSource = $newestSource.FullName }
}

function Resolve-FlashCppCompilerPath {
	param([string]$RepoRoot)

	$x64Root = Join-Path $RepoRoot "x64"
	if (-not (Test-Path -LiteralPath $x64Root -PathType Container)) {
		return $null
	}

	$allowedNames = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
	foreach ($name in @("FlashCpp.exe", "FlashCppMSVC.exe")) {
		[void]$allowedNames.Add($name)
	}

	$candidates = @(Get-ChildItem -Path $x64Root -Recurse -File -ErrorAction SilentlyContinue |
		Where-Object { $allowedNames.Contains($_.Name) })
	if ($candidates.Count -eq 0) {
		return $null
	}

	return ($candidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
}

function Get-FlashCppNegativeNameInfo {
	param([string]$FileName)

	$result = [pscustomobject]@{
		Kind = "Other"
		Stem = ""
		ExpectedIds = @()
	}
	if (-not $FileName.EndsWith(".cpp", [StringComparison]::Ordinal)) {
		return $result
	}

	$work = $FileName.Substring(0, $FileName.Length - 4)
	$ids = [System.Collections.Generic.List[string]]::new()
	while ($true) {
		$match = [regex]::Match($work, '_e([1-9][0-9]*)$', [Text.RegularExpressions.RegexOptions]::CultureInvariant)
		if (-not $match.Success) { break }
		$ids.Insert(0, $match.Groups[1].Value)
		$work = $work.Substring(0, $match.Index)
	}
	if ($ids.Count -gt 0 -and $work.Length -gt 0) {
		if ([regex]::IsMatch($work, '_e[0-9]', [Text.RegularExpressions.RegexOptions]::CultureInvariant) -or
			[regex]::IsMatch($work, '_e[+-][0-9]', [Text.RegularExpressions.RegexOptions]::CultureInvariant) -or
			[regex]::IsMatch($work, '_e(_[A-Za-z0-9_]*)?$', [Text.RegularExpressions.RegexOptions]::CultureInvariant)) {
			$result.Kind = "Malformed"
			return $result
		}
		return [pscustomobject]@{
			Kind = "Encoded"
			Stem = $work
			ExpectedIds = @($ids)
		}
	}

	$withoutExtension = $FileName.Substring(0, $FileName.Length - 4)
	if ([regex]::IsMatch($withoutExtension, '_e[0-9]', [Text.RegularExpressions.RegexOptions]::CultureInvariant) -or
		[regex]::IsMatch($withoutExtension, '_e[+-][0-9]', [Text.RegularExpressions.RegexOptions]::CultureInvariant) -or
		[regex]::IsMatch($withoutExtension, '_e(_[A-Za-z0-9_]*)?$', [Text.RegularExpressions.RegexOptions]::CultureInvariant)) {
		$result.Kind = "Malformed"
	}
	return $result
}

function Get-FlashCppTestKind {
	param(
		[string]$FileName,
		[string]$SourceContent,
		[string[]]$PlatformExclusions,
		[string[]]$SupportSources,
		[string[]]$CompileOnlyOverrides
	)

	$negativeName = Get-FlashCppNegativeNameInfo -FileName $FileName
	if ($negativeName.Kind -eq "Malformed") { return "MalformedNegative" }
	if ($negativeName.Kind -eq "Encoded") { return "CompileFailure" }
	if ($PlatformExclusions -contains $FileName) { return "PlatformExcluded" }
	if ($SupportSources -contains $FileName) { return "SupportSource" }
	if ($CompileOnlyOverrides -contains $FileName) { return "CompileOnly" }
	if ($SourceContent -match '\b(?:int|void)\s+main\s*\(') { return "Runnable" }
	return "CompileOnly"
}

function Get-FlashCppExpectedReturnValue {
	param([string]$Name)

	if ($Name -match '_ret(\d+)(?:\.cpp)?$') {
		return [long]$matches[1]
	}
	return 0L
}

function Test-FlashCppLinuxReturnValue {
	param([string]$Name)

	$value = Get-FlashCppExpectedReturnValue -Name $Name
	return [pscustomobject]@{
		IsValid = $value -ge 0 -and $value -le 255
		Value = $value
	}
}

function Get-FlashCppMultiTuCases {
	param([string]$Root)

	if (-not (Test-Path -LiteralPath $Root -PathType Container)) { return @() }
	$cases = @()
	foreach ($directory in Get-ChildItem -LiteralPath $Root -Directory | Sort-Object Name) {
		$sources = @(Get-ChildItem -LiteralPath $directory.FullName -File -Filter "*.cpp" | Sort-Object Name)
		if ($sources.Count -eq 0) {
			$cases += [pscustomobject]@{ Name = $directory.Name; Directory = $directory.FullName; Sources = @(); Error = "no .cpp translation units" }
			continue
		}
		$mainCount = @($sources | Where-Object { (Get-Content -LiteralPath $_.FullName -Raw) -match '\b(?:int|void)\s+main\s*\(' }).Count
		$error = if ($mainCount -eq 1) { $null } else { "expected exactly one translation unit containing main, found $mainCount" }
		$cases += [pscustomobject]@{ Name = $directory.Name; Directory = $directory.FullName; Sources = $sources; Error = $error }
	}
	return $cases
}

function Get-FlashCppExpectedSymbolDefs {
	param(
		[string]$DumpbinPath,
		[string[]]$ObjectFiles,
		[string[]]$ExpectedNames
	)

	$defined = @{}
	foreach ($name in $ExpectedNames) {
		$defined[$name] = [pscustomobject]@{ Found = $false; ComdatIn = @() }
	}

	foreach ($objFile in $ObjectFiles) {
		$symbolOutput = & $DumpbinPath /SYMBOLS $objFile 2>&1 | Out-String
		$sectIsComdat = @{}
		$currentSect = $null
		foreach ($line in ($symbolOutput -split "`r?`n")) {
			if ($line -match '\b(SECT[0-9A-F]+)\b.*\bStatic\b') {
				$currentSect = $Matches[1]
			}
			if ($currentSect -and $line -match 'selection.*pick any') {
				$sectIsComdat[$currentSect] = $true
			}
			if ($line -match '\b(SECT[0-9A-F]+)\b.*\bExternal\b.*\|\s+(\S+)') {
				$sect = $Matches[1]
				$name = $Matches[2]
				if (-not $defined.ContainsKey($name)) {
					continue
				}
				$defined[$name].Found = $true
				if ($sectIsComdat.ContainsKey($sect)) {
					$defined[$name].ComdatIn += [System.IO.Path]::GetFileName($objFile)
				}
			}
		}
	}
	return $defined
}

function Read-FlashCppExpectSymbolFile {
	param([string]$ExpectFile)

	if (-not (Test-Path -LiteralPath $ExpectFile)) {
		return @()
	}
	return @(
		Get-Content -LiteralPath $ExpectFile |
			ForEach-Object { $_.Trim() } |
			Where-Object { $_ -ne "" -and -not $_.StartsWith("#") }
	)
}

function Test-FlashCppExpectStrongDefs {
	param(
		[string]$DumpbinPath,
		[string[]]$ObjectFiles,
		[string]$ExpectFile
	)

	$expectedNames = @(Read-FlashCppExpectSymbolFile -ExpectFile $ExpectFile)
	if ($expectedNames.Count -eq 0) {
		return $null
	}
	if (-not (Test-Path -LiteralPath $DumpbinPath)) {
		return "dumpbin.exe not found next to the MSVC linker"
	}

	$defined = Get-FlashCppExpectedSymbolDefs -DumpbinPath $DumpbinPath -ObjectFiles $ObjectFiles -ExpectedNames $expectedNames
	$failures = @()
	foreach ($name in $expectedNames) {
		$info = $defined[$name]
		if (-not $info.Found) {
			$failures += "missing strong definition $name"
		} elseif ($info.ComdatIn.Count -gt 0) {
			$failures += "$name is SELECT_ANY COMDAT in $($info.ComdatIn -join ', ')"
		}
	}
	if ($failures.Count -eq 0) {
		return $null
	}
	return ($failures -join "; ")
}

function Test-FlashCppExpectComdatDefs {
	param(
		[string]$DumpbinPath,
		[string[]]$ObjectFiles,
		[string]$ExpectFile
	)

	$expectedNames = @(Read-FlashCppExpectSymbolFile -ExpectFile $ExpectFile)
	if ($expectedNames.Count -eq 0) {
		return $null
	}
	if (-not (Test-Path -LiteralPath $DumpbinPath)) {
		return "dumpbin.exe not found next to the MSVC linker"
	}

	$defined = Get-FlashCppExpectedSymbolDefs -DumpbinPath $DumpbinPath -ObjectFiles $ObjectFiles -ExpectedNames $expectedNames
	$failures = @()
	foreach ($name in $expectedNames) {
		$info = $defined[$name]
		if (-not $info.Found) {
			$failures += "missing External definition $name"
		} elseif ($info.ComdatIn.Count -eq 0) {
			$failures += "$name is a strong External def, not SELECT_ANY COMDAT"
		}
	}
	if ($failures.Count -eq 0) {
		return $null
	}
	return ($failures -join "; ")
}

function Test-FlashCppExpectNoInt3InUnifiedText {
	param(
		[string]$DumpbinPath,
		[string[]]$ObjectFiles
	)

	if (-not (Test-Path -LiteralPath $DumpbinPath)) {
		return "dumpbin.exe not found next to the MSVC linker"
	}

	$failures = @()
	foreach ($objFile in $ObjectFiles) {
		$headerOutput = & $DumpbinPath /HEADERS $objFile 2>&1 | Out-String
		if ($headerOutput -notmatch '(?m)^\s*\.text\$') {
			continue
		}
		$rawOutput = & $DumpbinPath /RAWDATA /SECTION:.text $objFile 2>&1 | Out-String
		$hexBytes = [regex]::Matches($rawOutput, '(?m)^\s+[0-9A-F]{8}:((?:\s+[0-9A-F]{2})+)') |
			ForEach-Object { $_.Groups[1].Value }
		$joined = ($hexBytes -join ' ').ToUpperInvariant()
		if ($joined -match '(?:^|\s)(?:CC\s+){15}CC(?:\s|$)') {
			$failures += "$(Split-Path -Leaf $objFile): unified .text still contains INT3 leftover copies"
		}
	}
	if ($failures.Count -eq 0) {
		return $null
	}
	return ($failures -join "; ")
}

function Initialize-FlashCppCiOutput {
	param([string]$Path)

	if ([string]::IsNullOrWhiteSpace($Path)) { return }
	$parent = Split-Path -Parent $Path
	if ($parent -and -not (Test-Path -LiteralPath $parent)) {
		New-Item -ItemType Directory -Path $parent -Force | Out-Null
	}
	[System.IO.File]::WriteAllText($Path, "flashcpp-runner-v1`tmeta`tschema`t1$([Environment]::NewLine)", [System.Text.UTF8Encoding]::new($false))
}

function Get-FlashCppOutsideEngineDiagnosticCount {
	param([string]$CompilerOutput)

	$match = [regex]::Match($CompilerOutput, 'Diagnostics emitted outside DiagnosticEngine:\s*(\d+)')
	if (-not $match.Success) { return $null }
	return [long]$match.Groups[1].Value
}

function Get-FlashCppMigrationCounterValues {
	param([string]$CompilerOutput)

	# Every counter printed by printMigrationTelemetry must appear here and in the
	# sample telemetry of tests/runner/run_runner_self_tests.ps1. A missing match
	# returns $null for the whole output, which reports every corpus entry as
	# unmeasurable rather than silently skipping the counter.
	$patterns = [ordered]@{
		outside_engine = 'Diagnostics emitted outside DiagnosticEngine:\s*(\d+)'
		token_replay = 'Token replays:\s*(\d+)'
		post_parse_typing = 'Post-parse parser typing queries:\s*(\d+)'
		ast_to_ir_semantic = 'AST-to-IR semantic queries:\s*(\d+)'
		codegen_to_parser = 'Codegen-to-parser callbacks:\s*(\d+)'
		template_old_engine = 'TemplateEngine old-engine routes:\s*(\d+)'
		dollar_identity = 'Dollar identity recoveries:\s*(\d+)'
		declaration_builder_publish = 'DeclarationBuilder publishes:\s*(\d+)'
		unscoped_enum_typeindex_fallback = 'Unscoped-enum TypeIndex fallbacks:\s*(\d+)'
		canonical_structural_trait_fallback = 'Canonical structural trait fallbacks:\s*(\d+)'
		lazy_constraint_trait_fallback = 'Lazy-constraint trait fallbacks:\s*(\d+)'
		canonical_type_entity_import_recovery = 'Canonical TypeIndex EntityId import recoveries:\s*(\d+)'
		partial_pattern_name_fallback = 'Partial-pattern name-lookup fallbacks:\s*(\d+)'
		canonical_shape_import_gap = 'Canonical shape import gaps:\s*(\d+)'
		class_integral_declaration = 'Class integral reconstructions declaration:\s*(\d+)'
		class_integral_type_info = 'Class integral reconstructions type_info:\s*(\d+)'
		class_integral_member_owner = 'Class integral reconstructions member_owner:\s*(\d+)'
		canonical_conversion_compatibility_fallback = 'Canonical conversion compatibility fallbacks:\s*(\d+)'
	}
	$values = @{}
	foreach ($entry in $patterns.GetEnumerator()) {
		$match = [regex]::Match($CompilerOutput, $entry.Value)
		if (-not $match.Success) {
			return $null
		}
		$values[$entry.Key] = [long]$match.Groups[1].Value
	}
	return $values
}

function Test-FlashCppMigrationCounterBaseline {
	param(
		[long]$ActualCount,
		[Nullable[long]]$BaselineCount
	)

	if ($null -eq $BaselineCount) { return "MissingBaseline" }
	if ($ActualCount -gt $BaselineCount) { return "Regressed" }
	if ($ActualCount -lt $BaselineCount) { return "Improved" }
	return "Ok"
}

function Get-FlashCppPlainDiagnosticIds {
	param([string]$CompilerOutput)

	$ids = @()
	foreach ($line in ($CompilerOutput -split "`r?`n")) {
		if ([string]::IsNullOrWhiteSpace($line)) { continue }
		$first = $line.TrimStart()[0]
		if ($first -eq [char]0x1b -or $first -eq '[') { continue }
		$match = [regex]::Match(
			$line,
			'^.*\[[A-Za-z][A-Za-z0-9_]*#(\d+)\]\s*$',
			[Text.RegularExpressions.RegexOptions]::CultureInvariant)
		if ($match.Success) {
			$ids += $match.Groups[1].Value
		}
	}
	return $ids
}

function Compare-FlashCppDiagnosticIdMultisets {
	param(
		[string[]]$Expected,
		[string[]]$Emitted
	)

	$expectedCounts = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::Ordinal)
	$emittedCounts = [System.Collections.Generic.Dictionary[string, int]]::new([StringComparer]::Ordinal)
	foreach ($id in @($Expected)) {
		if ($expectedCounts.ContainsKey($id)) {
			$expectedCounts[$id]++
		} else {
			$expectedCounts.Add($id, 1)
		}
	}
	foreach ($id in @($Emitted)) {
		if ($emittedCounts.ContainsKey($id)) {
			$emittedCounts[$id]++
		} else {
			$emittedCounts.Add($id, 1)
		}
	}
	$missing = @()
	$excess = @()
	foreach ($id in @($expectedCounts.Keys | Sort-Object)) {
		$actual = if ($emittedCounts.ContainsKey($id)) { $emittedCounts[$id] } else { 0 }
		if ($expectedCounts[$id] -gt $actual) {
			$missing += "$id x$($expectedCounts[$id] - $actual)"
		}
	}
	foreach ($id in @($emittedCounts.Keys | Sort-Object)) {
		$wanted = if ($expectedCounts.ContainsKey($id)) { $expectedCounts[$id] } else { 0 }
		if ($emittedCounts[$id] -gt $wanted) {
			$excess += "$id x$($emittedCounts[$id] - $wanted)"
		}
	}
	return [pscustomobject]@{
		Matched = ($missing.Count -eq 0 -and $excess.Count -eq 0)
		Missing = $missing
		Excess = $excess
	}
}

function Test-FlashCppNegativeCompileResult {
	param(
		[string]$FileName,
		[bool]$Started,
		[bool]$TimedOut,
		[Nullable[int]]$ExitCode,
		[bool]$ObjectExists,
		[string]$CompilerOutput,
		[int]$SourceRejectionExit,
		[int]$InternalFailureExit
	)

	if (-not $Started) {
		return [pscustomobject]@{ Status = "Bad"; Detail = "compiler could not start: $CompilerOutput" }
	}
	if ($TimedOut) {
		return [pscustomobject]@{ Status = "Bad"; Detail = "compiler timed out" }
	}
	if ($ExitCode -eq $InternalFailureExit) {
		return [pscustomobject]@{ Status = "Bad"; Detail = "compiler reported internal failure" }
	}
	if ($ExitCode -eq 0 -and $ObjectExists) {
		return [pscustomobject]@{ Status = "Bad"; Detail = "should have failed" }
	}
	if ($ExitCode -ne $SourceRejectionExit -or $ObjectExists) {
		return [pscustomobject]@{ Status = "Bad"; Detail = "inconsistent compiler result (exit: $ExitCode, object: $ObjectExists)" }
	}

	$negativeName = Get-FlashCppNegativeNameInfo -FileName $FileName
	if ($negativeName.Kind -eq "Encoded") {
		$emitted = @(Get-FlashCppPlainDiagnosticIds -CompilerOutput $CompilerOutput)
		$comparison = Compare-FlashCppDiagnosticIdMultisets -Expected $negativeName.ExpectedIds -Emitted $emitted
		if (-not $comparison.Matched) {
			$problems = @()
			foreach ($entry in $comparison.Missing) { $problems += "missing $entry" }
			foreach ($entry in $comparison.Excess) { $problems += "excess $entry" }
			return [pscustomobject]@{ Status = "DiagnosticMismatch"; Detail = $problems -join "; " }
		}
	}
	return [pscustomobject]@{ Status = "Ok"; Detail = "" }
}

function Test-FlashCppNegativeNames {
	param([string]$RepoRoot)

	foreach ($file in Get-ChildItem -LiteralPath (Join-Path $RepoRoot "tests") -File -Filter "*.cpp") {
		if ($file.Name.EndsWith("_fail.cpp", [StringComparison]::Ordinal)) {
			return [pscustomobject]@{ Valid = $false; Error = "legacy _fail.cpp classification was removed: $($file.Name)" }
		}
		$info = Get-FlashCppNegativeNameInfo -FileName $file.Name
		if ($info.Kind -eq "Malformed") {
			return [pscustomobject]@{ Valid = $false; Error = "malformed diagnostic filename: $($file.Name)" }
		}
	}
	return [pscustomobject]@{ Valid = $true; Error = "" }
}

function Read-FlashCppExpectedFailures {
	param(
		[string]$ManifestPath,
		[string]$TestsRoot
	)

	$stages = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
	$boundaries = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
	$reasons = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
	if (-not (Test-Path -LiteralPath $ManifestPath -PathType Leaf)) {
		return [pscustomobject]@{ Valid = $false; Error = "expected-failure manifest is missing: $ManifestPath"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
	}
	$lines = @([IO.File]::ReadAllLines($ManifestPath, [Text.Encoding]::UTF8))
	if ($lines.Count -eq 0 -or $lines[0] -cne "test`tstage`tremoval_boundary`treason") {
		return [pscustomobject]@{ Valid = $false; Error = "invalid expected-failure header"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
	}
	for ($lineIndex = 1; $lineIndex -lt $lines.Count; $lineIndex++) {
		$fields = $lines[$lineIndex].Split(@([char]"`t"), [StringSplitOptions]::None)
		$row = $lineIndex + 1
		if ($fields.Count -ne 4) {
			return [pscustomobject]@{ Valid = $false; Error = "expected-failure row $row must contain exactly four tab-separated fields"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		$name, $stage, $boundary, $reason = $fields
		if ($name.Length -eq 0 -or $boundary.Length -eq 0 -or $reason.Length -eq 0) {
			return [pscustomobject]@{ Valid = $false; Error = "expected-failure row $row has an empty required field"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		if ($stage -cnotin @("compile", "link", "run")) {
			return [pscustomobject]@{ Valid = $false; Error = "expected-failure row $row has invalid stage: $stage"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		if (-not [regex]::IsMatch($name, '^[A-Za-z0-9_.+-]+\.cpp$', [Text.RegularExpressions.RegexOptions]::CultureInvariant)) {
			return [pscustomobject]@{ Valid = $false; Error = "invalid expected-failure test name: $name"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		$negativeName = Get-FlashCppNegativeNameInfo -FileName $name
		if ($name.EndsWith("_fail.cpp", [StringComparison]::Ordinal) -or $negativeName.Kind -ne "Other") {
			return [pscustomobject]@{ Valid = $false; Error = "negative test cannot enter expected-failure manifest: $name"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		if (-not (Test-Path -LiteralPath (Join-Path $TestsRoot $name) -PathType Leaf)) {
			return [pscustomobject]@{ Valid = $false; Error = "expected-failure test does not exist: $name"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		if ($stages.ContainsKey($name)) {
			return [pscustomobject]@{ Valid = $false; Error = "duplicate expected-failure test: $name"; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
		}
		$stages.Add($name, $stage)
		$boundaries.Add($name, $boundary)
		$reasons.Add($name, $reason)
	}
	return [pscustomobject]@{ Valid = $true; Error = ""; Stages = $stages; Boundaries = $boundaries; Reasons = $reasons }
}

function Test-FlashCppExpectedFailureSchedule {
	param(
		$ExpectedFailures,
		[string[]]$ScheduledNames
	)

	foreach ($name in $ExpectedFailures.Stages.Keys) {
		if ($ScheduledNames -cnotcontains $name) {
			return [pscustomobject]@{
				Valid = $false
				Error = "expected-failure test is not a scheduled regular test: $name"
			}
		}
	}
	return [pscustomobject]@{ Valid = $true; Error = "" }
}

function Compare-FlashCppExpectedStage {
	param(
		[string]$ExpectedStage,
		[string]$ActualStage
	)

	if ([string]::IsNullOrEmpty($ExpectedStage)) {
		return [pscustomobject]@{ Result = "None"; Detail = "" }
	}
	if ($ActualStage -cin @("compile", "link", "run")) {
		if ($ActualStage -ceq $ExpectedStage) {
			return [pscustomobject]@{ Result = "Expected"; Detail = "" }
		}
		return [pscustomobject]@{ Result = "Stale"; Detail = "expected $ExpectedStage failure, observed $ActualStage failure" }
	}
	if ($ActualStage -ceq "success") {
		return [pscustomobject]@{ Result = "Stale"; Detail = "expected $ExpectedStage failure, observed success" }
	}
	return [pscustomobject]@{ Result = "NonWaivable"; Detail = "expected $ExpectedStage failure, observed non-waivable $ActualStage" }
}

function Invoke-FlashCppCompilerProcess {
	param(
		[string]$FilePath,
		[string[]]$Arguments,
		[int]$TimeoutSeconds
	)

	$quoteArgument = {
		param([string]$Argument)

		if ($Argument.Length -gt 0 -and $Argument -notmatch '[\s"]') {
			return $Argument
		}

		$quoted = [Text.StringBuilder]::new()
		[void]$quoted.Append('"')
		$backslashCount = 0
		foreach ($character in $Argument.ToCharArray()) {
			if ($character -eq '\') {
				$backslashCount++
				continue
			}
			if ($character -eq '"') {
				[void]$quoted.Append([char]'\', ($backslashCount * 2) + 1)
				[void]$quoted.Append('"')
				$backslashCount = 0
				continue
			}
			if ($backslashCount -gt 0) {
				[void]$quoted.Append([char]'\', $backslashCount)
				$backslashCount = 0
			}
			[void]$quoted.Append($character)
		}
		if ($backslashCount -gt 0) {
			[void]$quoted.Append([char]'\', $backslashCount * 2)
		}
		[void]$quoted.Append('"')
		return $quoted.ToString()
	}

	$startInfo = [Diagnostics.ProcessStartInfo]::new()
	$startInfo.FileName = $FilePath
	$startInfo.UseShellExecute = $false
	$startInfo.CreateNoWindow = $true
	$startInfo.RedirectStandardOutput = $true
	$startInfo.RedirectStandardError = $true
	$startInfo.Arguments = (($Arguments | ForEach-Object { & $quoteArgument $_ }) -join ' ')

	$process = [Diagnostics.Process]::new()
	$process.StartInfo = $startInfo
	try {
		if (-not $process.Start()) {
			return [pscustomobject]@{ Started = $false; TimedOut = $false; ExitCode = $null; Output = "compiler process did not start" }
		}
		$stdoutTask = $process.StandardOutput.ReadToEndAsync()
		$stderrTask = $process.StandardError.ReadToEndAsync()
		if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
			$process.Kill()
			$process.WaitForExit()
			return [pscustomobject]@{
				Started = $true
				TimedOut = $true
				ExitCode = $process.ExitCode
				Output = $stdoutTask.Result + [Environment]::NewLine + $stderrTask.Result
			}
		}
		$process.WaitForExit()
		return [pscustomobject]@{
			Started = $true
			TimedOut = $false
			ExitCode = $process.ExitCode
			Output = $stdoutTask.Result + [Environment]::NewLine + $stderrTask.Result
		}
	} catch {
		return [pscustomobject]@{ Started = $false; TimedOut = $false; ExitCode = $null; Output = [string]$_ }
	} finally {
		$process.Dispose()
	}
}

function Write-FlashCppCiRecord {
	param(
		[string]$Path,
		[string]$Kind,
		[string]$Name,
		[string]$Status,
		[string]$Detail
	)

	$fields = @($Kind, $Name, $Status, $Detail) | ForEach-Object { ([string]$_) -replace "[`t`r`n]", " " }
	$record = "flashcpp-runner-v1`t" + ($fields -join "`t")
	if ([string]::IsNullOrWhiteSpace($Path)) {
		Write-Host $record
	} else {
		[System.IO.File]::AppendAllText($Path, "$record$([Environment]::NewLine)", [System.Text.UTF8Encoding]::new($false))
	}
}
