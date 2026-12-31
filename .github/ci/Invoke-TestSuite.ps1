<#
Runs every CTest test of a build and fails unless each one ran and passed, except that the live WSL host test may
skip when WSL is not running. CTest alone also succeeds when tests skip, so this reads CTest's own report. Fails when
elevated, which would skip what only a standard user can check.
#>
param([Parameter(Mandatory)][string]$BuildDirectory)
$ErrorActionPreference = 'Stop'

# Without this test, nothing checks that Sentinel reads other users' processes without elevation.
$requiredTest = 'ProcessCollector.ReadsSubstantiallyAllRunningProcessesWithoutElevation'
# The only test that may skip, and the only reason it may skip for.
$skippableTest = 'ProcessCollector.ReportsTheWslHostAsTheWslGroupWhenItRuns'
$skippableReason = 'The WSL virtual machine host is not running'

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$isElevated = ([Security.Principal.WindowsPrincipal]$identity).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
Write-Host "Running the suite as $($identity.Name); elevated: $isElevated"
if ($isElevated) { Write-Host 'The suite must run without elevation'; exit 1 }

$listed = @((ctest --test-dir $BuildDirectory --show-only=json-v1 | Out-String | ConvertFrom-Json).tests.name)
if ($LASTEXITCODE -ne 0) { Write-Host 'CTest cannot list the tests'; exit 1 }
Write-Host "CTest lists $($listed.Count) tests"

$report = Join-Path ([IO.Path]::GetTempPath()) "sentinel-tests-$([guid]::NewGuid()).xml"
# A test that hangs is ended while there is still time to show its output.
ctest --test-dir $BuildDirectory --output-on-failure --timeout 300 --output-junit $report
$ctestExitCode = $LASTEXITCODE
if (-not (Test-Path $report)) { Write-Host "No tests ran; CTest ended with $ctestExitCode"; exit 1 }
$results = @(([xml](Get-Content -Raw -Encoding UTF8 $report)).testsuite.testcase | Where-Object { $_ })
Remove-Item $report

$problems = @()
if ($ctestExitCode -ne 0) { $problems += "CTest ended with $ctestExitCode" }
if ($results.Count -eq 0) { $problems += 'No tests ran' }
if ($listed -notcontains $requiredTest) { $problems += "$requiredTest is not in the suite" }
foreach ($name in $listed) {
    if ($name -and $results.name -notcontains $name) { $problems += "$name is not in CTest's report" }
}
$ran = 0
foreach ($result in $results) {
    $output = "$($result.'system-out')".Trim()
    if ($result.status -eq 'run') {
        $ran++
    } elseif ($result.status -eq 'fail') {
        $ran++
        $problems += "$($result.name) failed"
    } elseif ($output -notmatch '\[  SKIPPED \]') {
        $problems += "$($result.name) did not run: $output"
    } elseif ($result.name -eq $skippableTest -and $output.Contains($skippableReason)) {
        Write-Host "allowed skip: $($result.name): $skippableReason"
    } else {
        $problems += "$($result.name) skipped unexpectedly:`n$output"
    }
}
Write-Host "$ran of $($listed.Count) tests ran"
foreach ($problem in $problems) { Write-Host "Refused: $problem" }
if ($problems.Count -gt 0) { exit 1 }
