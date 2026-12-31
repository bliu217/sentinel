<#
Starts the real sentinel.exe owner on the production channel, reads its status, and stops it. CI only: on a
developer's machine this would reach their own monitoring owner and telemetry, so it refuses to run as any account
but the one Invoke-AsStandardUser.ps1 creates on a runner.
#>
param([Parameter(Mandatory)][string]$BuildDirectory)
$ErrorActionPreference = 'Stop'

$identity = [Security.Principal.WindowsIdentity]::GetCurrent().Name
if ($identity.Split('\')[-1] -ne 'sentinel-ci') {
    Write-Host "Refused: this uses the production channel of $identity, so it runs only as the CI account"
    exit 1
}

$sentinel = Join-Path (Resolve-Path $BuildDirectory) 'sentinel.exe'
$log = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'Sentinel\diagnostics.log'

function Invoke-Sentinel([string[]]$Arguments, [int]$ExpectedExitCode) {
    $ErrorActionPreference = 'Continue'  # Windows PowerShell makes an error of a program's standard error.
    $output = (& $sentinel $Arguments 2>&1 | ForEach-Object { "$_" }) -join "`n"
    Write-Host "> sentinel $Arguments`n$output`n(exit code $LASTEXITCODE)"
    if ($LASTEXITCODE -ne $ExpectedExitCode) {
        throw "sentinel $Arguments ended with $LASTEXITCODE instead of $ExpectedExitCode"
    }
    $output
}

try {
    Invoke-Sentinel 'status' 1 | Out-Null  # No owner yet.
    Invoke-Sentinel 'start', '--background' 0 | Out-Null

    $deadline = (Get-Date).AddSeconds(30)
    do {
        Start-Sleep -Seconds 1
        $status = (Invoke-Sentinel 'status' 0 | ConvertFrom-Json).result
        $isMonitoring = $status.health.state -eq 'Operating' -and $status.snapshot
    } until ($isMonitoring -or (Get-Date) -gt $deadline)
    if (-not $isMonitoring) { throw 'The owner saved no sampling pass within 30 seconds' }

    Invoke-Sentinel 'stop' 0 | Out-Null
    Invoke-Sentinel 'status' 1 | Out-Null
    if (Get-Process sentinel-background -ErrorAction SilentlyContinue) { throw 'The owner process is still running' }
    $diagnostics = Get-Content -Raw $log
    if ($diagnostics -notmatch 'Monitoring stopped cooperatively') { throw 'The owner did not record a clean stop' }
    if ($diagnostics -match 'record stop') { throw 'The owner failed to save its clean stop' }
    Write-Host 'The production owner started, reported its status, and stopped cleanly'
} catch {
    Write-Host "Failed: $_"
    if (Test-Path $log) { Write-Host "diagnostics.log:`n$(Get-Content -Raw $log)" }
    exit 1
}
