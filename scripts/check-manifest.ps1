[CmdletBinding(DefaultParameterSetName = 'Exe')]
param(
    [Parameter(Mandatory = $true, ParameterSetName = 'Exe', Position = 0)]
    [string] $Exe,

    [Parameter(Mandatory = $true, ParameterSetName = 'ManifestPath')]
    [string] $ManifestPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot 'manifest-validation.ps1')

if ($PSCmdlet.ParameterSetName -eq 'ManifestPath') {
    $path = (Resolve-Path -LiteralPath $ManifestPath).Path
    $manifest = [Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($path))
    Test-SuttyManifestXml -Xml $manifest -Source $path | Out-Null

    Write-Host "PASS $path"
    Write-Host "  manifest=RT_MANIFEST dpiAware=true supportedOS=Win7"
    return
}

if (-not ('Sutty.Native' -as [type])) {
    Add-Type -Namespace Sutty -Name Native -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern IntPtr LoadLibraryExW(string fileName, IntPtr file, uint flags);

[DllImport("kernel32.dll", SetLastError = true)]
public static extern IntPtr FindResourceW(IntPtr module, IntPtr name, IntPtr type);

[DllImport("kernel32.dll", SetLastError = true)]
public static extern uint SizeofResource(IntPtr module, IntPtr resourceInfo);

[DllImport("kernel32.dll", SetLastError = true)]
public static extern IntPtr LoadResource(IntPtr module, IntPtr resourceInfo);

[DllImport("kernel32.dll", SetLastError = true)]
public static extern IntPtr LockResource(IntPtr resourceData);

[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool FreeLibrary(IntPtr module);
'@
}

$path = (Resolve-Path -LiteralPath $Exe).Path
$module = [Sutty.Native]::LoadLibraryExW($path, [IntPtr]::Zero, 0x2)
if ($module -eq [IntPtr]::Zero) {
    throw "LoadLibraryExW failed for $path (error $([Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
}

try {
    $resource = [Sutty.Native]::FindResourceW($module, [IntPtr]1, [IntPtr]24)
    if ($resource -eq [IntPtr]::Zero) {
        throw "RT_MANIFEST resource 1 not found in $path"
    }

    $size = [Sutty.Native]::SizeofResource($module, $resource)
    if ($size -eq 0) {
        throw "RT_MANIFEST resource 1 is empty in $path"
    }

    $loaded = [Sutty.Native]::LoadResource($module, $resource)
    $data = [Sutty.Native]::LockResource($loaded)
    if ($data -eq [IntPtr]::Zero) {
        throw "LockResource failed for $path"
    }

    $bytes = New-Object byte[] $size
    [Runtime.InteropServices.Marshal]::Copy($data, $bytes, 0, $size)
    $manifest = [Text.Encoding]::UTF8.GetString($bytes)

    Test-SuttyManifestXml -Xml $manifest -Source $path | Out-Null

    Write-Host "PASS $path"
    Write-Host "  manifest=RT_MANIFEST dpiAware=true supportedOS=Win7"
} finally {
    [Sutty.Native]::FreeLibrary($module) | Out-Null
}
