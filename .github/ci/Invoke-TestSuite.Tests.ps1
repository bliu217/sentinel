# Runs Invoke-TestSuite.ps1 on small CTest projects and checks which outcomes it accepts. Needs only
# ctest and a prompt that is not elevated, because that script refuses to run elevated.
$ErrorActionPreference = 'Stop'

$coverageTest = 'ProcessCollector.ReadsSubstantiallyAllRunningProcessesWithoutElevation'
$wslTest = 'ProcessCollector.ReportsTheWslHostAsTheWslGroupWhenItRuns'
$wslNotRunning = 'The WSL virtual machine host is not running'

# Each writes a batch file to the directory and returns the lines of CTestTestfile.cmake for the test that runs it.
function Add-FakeTest($directory, $name, $commands) {
    [IO.File]::WriteAllLines((Join-Path $directory "$name.cmd"), [string[]](@('@echo off') + $commands))
    "add_test([[$name]] [[$($directory -replace '\\', '/')/$name.cmd]])"
}
function Add-PassingTest($directory, $name) { Add-FakeTest $directory $name 'echo fine' }
function Add-FailingTest($directory, $name) { Add-FakeTest $directory $name 'echo why it failed', 'exit /b 1' }
# As gtest_discover_tests declares its tests, and as GoogleTest reports a skip.
function Add-SkippingTest($directory, $name, $reason) {
    Add-FakeTest $directory $name "echo $reason", "echo [  SKIPPED ] $name"
    "set_tests_properties([[$name]] PROPERTIES SKIP_REGULAR_EXPRESSION [==[\[  SKIPPED \]]==])"
}

$cases = @(
    @{ Name = 'every test passing is accepted'; Succeeds = $true; Says = '2 of 2 tests ran'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-PassingTest $directory 'Other.Test') } }
    @{ Name = 'the WSL host test may skip because WSL is not running'; Succeeds = $true; Says = 'allowed skip'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-SkippingTest $directory $wslTest $wslNotRunning) } }
    @{ Name = 'a failed test is refused and its output shown'; Succeeds = $false; Says = 'why it failed'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-FailingTest $directory 'Other.Test') } }
    @{ Name = 'an unexpected skip is refused with its reason'; Succeeds = $false; Says = 'A monitoring owner already exists'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-SkippingTest $directory 'Other.Test' 'A monitoring owner already exists') } }
    @{ Name = 'the WSL host test skipping for another reason is refused'; Succeeds = $false; Says = 'needs a non-elevated test run'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-SkippingTest $directory $wslTest 'Visibility without elevation needs a non-elevated test run') } }
    @{ Name = 'the process coverage test skipping is refused'; Succeeds = $false; Says = "$coverageTest skipped unexpectedly"
        Tests = { param($directory) (Add-SkippingTest $directory $coverageTest 'Coverage without elevation needs a non-elevated test run'); (Add-PassingTest $directory 'Other.Test') } }
    @{ Name = 'a suite without the process coverage test is refused'; Succeeds = $false; Says = "$coverageTest is not in the suite"
        Tests = { param($directory) (Add-PassingTest $directory 'Other.Test') } }
    @{ Name = 'a disabled test is refused'; Succeeds = $false; Says = 'Other.Test did not run'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); (Add-PassingTest $directory 'Other.Test'); 'set_tests_properties([[Other.Test]] PROPERTIES DISABLED TRUE)' } }
    @{ Name = 'a test whose executable is missing is refused'; Succeeds = $false; Says = 'Other.Test did not run'
        Tests = { param($directory) (Add-PassingTest $directory $coverageTest); 'add_test([[Other.Test]] no-such-program.exe)' } }
    @{ Name = 'a suite without tests is refused'; Succeeds = $false; Says = 'No tests'; Tests = { @() } }
)

$failures = 0
foreach ($case in $cases) {
    $directory = Join-Path ([IO.Path]::GetTempPath()) "sentinel-ci-$([guid]::NewGuid())"
    New-Item -ItemType Directory $directory | Out-Null
    try {
        [IO.File]::WriteAllLines((Join-Path $directory 'CTestTestfile.cmake'), [string[]]@(& $case.Tests $directory))
        $ErrorActionPreference = 'Continue'  # Windows PowerShell makes an error of a program's standard error.
        $output = & powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\Invoke-TestSuite.ps1" `
            -BuildDirectory $directory 2>&1 | Out-String -Width 1000
        $succeeded = $LASTEXITCODE -eq 0
        $ErrorActionPreference = 'Stop'
        if ($succeeded -eq $case.Succeeds -and $output.Contains($case.Says)) {
            Write-Host "ok      $($case.Name)"
        } else {
            $failures++
            Write-Host "FAILED  $($case.Name): succeeded is $succeeded; expected $($case.Succeeds) and '$($case.Says)' in:"
            Write-Host $output
        }
    } finally {
        Remove-Item -Recurse -Force $directory
    }
}
if ($failures -gt 0) { Write-Host "$failures of $($cases.Count) cases failed"; exit 1 }
Write-Host "All $($cases.Count) cases passed"
