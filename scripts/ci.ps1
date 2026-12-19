param(
    [ValidateSet('Release', 'Debug', 'Both')]
    [string] $Configuration = 'Both',
    [string] $DepsRoot = $env:SUTTY_DEPS_ROOT,
    [switch] $SourceOnly,
    [string] $PresetPrefix = 'win7-x64'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$powerShellCommand = Get-Command pwsh.exe -ErrorAction SilentlyContinue
if ($null -eq $powerShellCommand) {
    $powerShellCommand = Get-Command powershell.exe -ErrorAction Stop
}
$powerShell = $powerShellCommand.Source

$dependencyCheck = Join-Path $repoRoot 'third_party\check-deps.ps1'
$buildScript = Join-Path $repoRoot 'scripts\build.ps1'

$checkArguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $dependencyCheck)
if (-not [string]::IsNullOrWhiteSpace($DepsRoot)) {
    $checkArguments += @('-DepsRoot', $DepsRoot)
}
if ($SourceOnly) {
    $checkArguments += '-SourceOnly'
}

& $powerShell @checkArguments
if ($LASTEXITCODE -ne 0) {
    throw 'dependency hash check failed'
}

$buildArguments = @(
    '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $buildScript,
    '-Configuration', $Configuration, '-Test', '-CheckPe',
    '-PresetPrefix', $PresetPrefix
)
if (-not [string]::IsNullOrWhiteSpace($DepsRoot)) {
    $buildArguments += @('-DepsRoot', $DepsRoot)
}

& $powerShell @buildArguments
if ($LASTEXITCODE -ne 0) {
    throw 'build/test/PE pipeline failed'
}

Write-Host 'sutty CI: OK'
