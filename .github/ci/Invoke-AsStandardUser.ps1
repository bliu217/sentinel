<#
Runs a script as a standard user, because GitHub-hosted runners run everything as an administrator with UAC off.
The first call creates the account; it exists only on the runner, which GitHub discards after the job. Each call
gives it a new random password, which never leaves this process.
#>
param([Parameter(Mandatory)][string]$Script, [string]$Arguments = '')
$ErrorActionPreference = 'Stop'

if ($env:GITHUB_ACTIONS -ne 'true' -or $env:RUNNER_ENVIRONMENT -ne 'github-hosted') {
    Write-Host 'Refused: this creates a Windows account, so it runs only on a GitHub-hosted runner'
    exit 1
}

$account = 'sentinel-ci'  # Test-ProductionOwner.ps1 runs as this account only.
$bytes = New-Object byte[] 32
$random = [Security.Cryptography.RandomNumberGenerator]::Create()
$random.GetBytes($bytes)
$random.Dispose()
$plainPassword = 'aA1!' + [Convert]::ToBase64String($bytes)  # The prefix satisfies any complexity policy.
Write-Host "::add-mask::$plainPassword"
$password = ConvertTo-SecureString $plainPassword -AsPlainText -Force

if (Get-LocalUser $account -ErrorAction SilentlyContinue) {
    Set-LocalUser $account -Password $password
} else {
    New-LocalUser $account -Password $password | Out-Null
    Add-LocalGroupMember -SID 'S-1-5-32-545' -Member $account  # Users
    icacls $env:GITHUB_WORKSPACE /grant "${account}:(OI)(CI)M" /Q
    if ($LASTEXITCODE -ne 0) { exit 1 }
}

$start = New-Object Diagnostics.ProcessStartInfo
$start.FileName = "$PSHOME\powershell.exe"
$start.Arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$(Resolve-Path $Script)`" $Arguments"
$start.WorkingDirectory = $env:GITHUB_WORKSPACE
$start.UserName = $account
$start.Domain = $env:COMPUTERNAME
$start.Password = $password
# With its profile, and with the environment left alone here, it gets its own folders and none of this job's variables.
$start.LoadUserProfile = $true
$start.UseShellExecute = $false
$start.RedirectStandardOutput = $true
$start.RedirectStandardError = $true
$process = [Diagnostics.Process]::Start($start)
$errors = $process.StandardError.ReadToEndAsync()
while ($null -ne ($line = $process.StandardOutput.ReadLine())) { Write-Host $line }
$process.WaitForExit()
if ($errors.Result) { Write-Host $errors.Result }
exit $process.ExitCode
