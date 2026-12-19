param(
    [Parameter(Mandatory = $true)]
    [string] $Validator,

    [Parameter(Mandatory = $true)]
    [string] $ValidManifest,

    [Parameter(Mandatory = $true)]
    [string] $FixtureDir
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. $Validator
if (-not (Get-Command Test-SuttyManifestXml -ErrorAction SilentlyContinue)) {
    throw "Test-SuttyManifestXml was not loaded from $Validator"
}

$cases = @(
    [pscustomobject]@{
        Name = 'valid-current'
        Path = $ValidManifest
        ExpectPass = $true
    },
    [pscustomobject]@{
        Name = 'dpiAware-false'
        Path = (Join-Path $FixtureDir 'dpiAware-false.manifest')
        ExpectPass = $false
    },
    [pscustomobject]@{
        Name = 'dpiAware-comment'
        Path = (Join-Path $FixtureDir 'dpiAware-comment.manifest')
        ExpectPass = $false
    },
    [pscustomobject]@{
        Name = 'dpiAware-wrong-element'
        Path = (Join-Path $FixtureDir 'dpiAware-wrong-element.manifest')
        ExpectPass = $false
    },
    [pscustomobject]@{
        Name = 'supportedOS-wrong-guid'
        Path = (Join-Path $FixtureDir 'supportedOS-wrong-guid.manifest')
        ExpectPass = $false
    },
    [pscustomobject]@{
        Name = 'malformed'
        Path = (Join-Path $FixtureDir 'malformed.manifest')
        ExpectPass = $false
    }
)

$failed = 0
foreach ($case in $cases) {
    $path = (Resolve-Path -LiteralPath $case.Path).Path
    $xml = [Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($path))
    try {
        Test-SuttyManifestXml -Xml $xml -Source $path | Out-Null
        $passed = $true
        $detail = 'ok'
    } catch {
        $passed = $false
        $detail = $_.Exception.Message
    }

    if ($passed -eq $case.ExpectPass) {
        $expected_text = if ($case.ExpectPass) { 'pass' } else { 'fail' }
        Write-Host "PASS case=$($case.Name) expected=$expected_text"
    } else {
        ++$failed
        $expected_text = if ($case.ExpectPass) { 'pass' } else { 'fail' }
        Write-Host "FAIL case=$($case.Name) expected=$expected_text detail=$detail"
    }
}

$exit_code = if ($failed -eq 0) { 0 } else { 1 }
Write-Host "manifest_validation cases=$($cases.Count) failed=$failed exit=$exit_code"
if ($failed -ne 0) {
    exit 1
}
