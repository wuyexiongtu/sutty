param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string[]] $Exe,
    [string[]] $AllowedImports = @(),
    [ValidateSet('CUI', 'GUI')]
    [string] $ExpectedSubsystem = 'CUI'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Read-AsciiZ {
    param(
        [byte[]] $Bytes,
        [int] $Offset,
        [int] $MaxLength
    )

    if ($Offset -lt 0 -or $Offset -ge $Bytes.Length) {
        throw "string offset out of range: $Offset"
    }

    $end = $Offset
    $limit = [Math]::Min($Bytes.Length, $Offset + $MaxLength)
    while ($end -lt $limit -and $Bytes[$end] -ne 0) {
        $end++
    }

    return [Text.Encoding]::ASCII.GetString($Bytes, $Offset, $end - $Offset)
}

function Convert-RvaToFileOffset {
    param(
        [byte[]] $Bytes,
        [object[]] $Sections,
        [uint32] $Rva,
        [uint32] $SizeOfHeaders
    )

    if ($Rva -lt $SizeOfHeaders) {
        return [int] $Rva
    }

    foreach ($section in $Sections) {
        # AUD-91: map only RVA ranges that are both inside the section's
        # virtual size and backed by raw file data. Using Max(VirtualSize,
        # RawSize) as the span let an RVA in the zero-filled tail fall into
        # the next section's raw bytes and return a garbage name.
        $delta = [int64] $Rva - [int64] $section.VirtualAddress
        $virtualSpan = if ($section.VirtualSize -gt 0) {
            [int64] $section.VirtualSize
        } else {
            [int64] $section.RawSize
        }
        if ($delta -ge 0 -and
            $delta -lt [int64] $section.RawSize -and
            $delta -lt $virtualSpan) {
            $offset = [int64] $section.RawPointer + $delta
            if ($offset -lt 0 -or $offset -ge $Bytes.Length) {
                return -1
            }
            return [int] $offset
        }
    }

    return -1
}

function Test-PeFile {
    param([string] $Path)

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "file not found: $Path"
    }

    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 0x40) {
        throw "file is too small to be a PE: $Path"
    }

    $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOffset -lt 0 -or ($peOffset + 24) -gt $bytes.Length) {
        throw "invalid e_lfanew: $peOffset"
    }

    $signature = [Text.Encoding]::ASCII.GetString($bytes, $peOffset, 4)
    if ($signature -ne "PE`0`0") {
        throw "missing PE signature"
    }

    $machine = [BitConverter]::ToUInt16($bytes, $peOffset + 4)
    $numberOfSections = [BitConverter]::ToUInt16($bytes, $peOffset + 6)
    $sizeOfOptionalHeader = [BitConverter]::ToUInt16($bytes, $peOffset + 20)
    $optionalOffset = $peOffset + 24

    if ($optionalOffset + $sizeOfOptionalHeader -gt $bytes.Length) {
        throw "optional header extends beyond EOF"
    }

    $magic = [BitConverter]::ToUInt16($bytes, $optionalOffset)
    $isPe32Plus = $false
    if ($magic -eq 0x20B) {
        $isPe32Plus = $true
        $format = 'PE32+'
    } elseif ($magic -eq 0x10B) {
        $format = 'PE32'
    } else {
        throw ("unsupported optional header magic: 0x{0:X4}" -f $magic)
    }

    $osMajor = [BitConverter]::ToUInt16($bytes, $optionalOffset + 40)
    $osMinor = [BitConverter]::ToUInt16($bytes, $optionalOffset + 42)
    $subsystemMajor = [BitConverter]::ToUInt16($bytes, $optionalOffset + 48)
    $subsystemMinor = [BitConverter]::ToUInt16($bytes, $optionalOffset + 50)
    $subsystem = [BitConverter]::ToUInt16($bytes, $optionalOffset + 68)
    $dllCharacteristics = [BitConverter]::ToUInt16($bytes, $optionalOffset + 70)
    $sizeOfHeaders = [BitConverter]::ToUInt32($bytes, $optionalOffset + 60)

    $dataDirectoryOffset = if ($isPe32Plus) {
        $optionalOffset + 112
    } else {
        $optionalOffset + 96
    }
    $numberOfRvaAndSizes = if ($isPe32Plus) {
        [BitConverter]::ToUInt32($bytes, $optionalOffset + 108)
    } else {
        [BitConverter]::ToUInt32($bytes, $optionalOffset + 92)
    }

    $importRva = [uint32] 0
    $importSize = [uint32] 0
    if ($numberOfRvaAndSizes -ge 2 -and
        ($dataDirectoryOffset + 16) -le $bytes.Length) {
        $importRva = [BitConverter]::ToUInt32($bytes, $dataDirectoryOffset + 8)
        $importSize = [BitConverter]::ToUInt32($bytes, $dataDirectoryOffset + 12)
    }

    $sections = @()
    $sectionTableOffset = $optionalOffset + $sizeOfOptionalHeader
    for ($index = 0; $index -lt $numberOfSections; $index++) {
        $offset = $sectionTableOffset + ($index * 40)
        if (($offset + 40) -gt $bytes.Length) {
            throw "section table extends beyond EOF"
        }
        $sections += [pscustomobject] @{
            Name = Read-AsciiZ -Bytes $bytes -Offset $offset -MaxLength 8
            VirtualSize = [BitConverter]::ToUInt32($bytes, $offset + 8)
            VirtualAddress = [BitConverter]::ToUInt32($bytes, $offset + 12)
            RawSize = [BitConverter]::ToUInt32($bytes, $offset + 16)
            RawPointer = [BitConverter]::ToUInt32($bytes, $offset + 20)
        }
    }

    $imports = @()
    # AUD-91: a non-zero import directory RVA with a size smaller than one
    # IMAGE_IMPORT_DESCRIPTOR must fail loudly instead of silently parsing an
    # empty import list (which would let a forbidden CRT import slip through).
    if ($importRva -ne 0 -and $importSize -lt 20) {
        throw ("import directory RVA 0x{0:X} has invalid size {1}" -f $importRva, $importSize)
    }
    if ($importRva -ne 0) {
        $importOffset = Convert-RvaToFileOffset -Bytes $bytes -Sections $sections `
            -Rva $importRva -SizeOfHeaders $sizeOfHeaders
        if ($importOffset -lt 0) {
            throw "cannot map import directory RVA 0x$('{0:X}' -f $importRva)"
        }

        for ($index = 0; ($index + 20) -le $importSize; $index += 20) {
            $descriptorOffset = $importOffset + $index
            if (($descriptorOffset + 20) -gt $bytes.Length) {
                throw "import descriptor extends beyond EOF"
            }
            if ([BitConverter]::ToUInt32($bytes, $descriptorOffset) -eq 0 -and
                [BitConverter]::ToUInt32($bytes, $descriptorOffset + 4) -eq 0 -and
                [BitConverter]::ToUInt32($bytes, $descriptorOffset + 8) -eq 0 -and
                [BitConverter]::ToUInt32($bytes, $descriptorOffset + 12) -eq 0 -and
                [BitConverter]::ToUInt32($bytes, $descriptorOffset + 16) -eq 0) {
                break
            }

            $nameRva = [BitConverter]::ToUInt32($bytes, $descriptorOffset + 12)
            if ($nameRva -eq 0) {
                continue
            }
            $nameOffset = Convert-RvaToFileOffset -Bytes $bytes -Sections $sections `
                -Rva $nameRva -SizeOfHeaders $sizeOfHeaders
            if ($nameOffset -lt 0) {
                throw "cannot map import name RVA 0x$('{0:X}' -f $nameRva)"
            }
            $imports += Read-AsciiZ -Bytes $bytes -Offset $nameOffset -MaxLength 512
        }
    }

    return [pscustomobject] @{
        Path = (Resolve-Path -LiteralPath $Path).Path
        Machine = $machine
        Format = $format
        OsVersion = "$osMajor.$osMinor"
        SubsystemVersion = "$subsystemMajor.$subsystemMinor"
        Subsystem = $subsystem
        DllCharacteristics = $dllCharacteristics
        Imports = @($imports | Sort-Object -Unique)
    }
}

$allowPatterns = @()
foreach ($value in $AllowedImports) {
    $allowPatterns += ($value -split ',') | ForEach-Object { $_.Trim().ToLowerInvariant() }
}
$allowPatterns = @($allowPatterns | Where-Object { $_ })

$forbiddenPatterns = @(
    'vcruntime',
    'msvcp',
    'ucrtbase',
    'api-ms-win-crt',
    'msvcrt.dll'
)

$expectedSubsystemValue = if ($ExpectedSubsystem -eq 'CUI') { 3 } else { 2 }
$failed = $false

foreach ($path in $Exe) {
    try {
        $info = Test-PeFile -Path $path
        $errors = @()

        if ($info.Machine -ne 0x8664) {
            $errors += ("machine is 0x{0:X4}, expected 0x8664 (x64)" -f $info.Machine)
        }
        if ($info.Format -ne 'PE32+') {
            $errors += "format is $($info.Format), expected PE32+"
        }
        if ($info.OsVersion -ne '6.1') {
            $errors += "OS version is $($info.OsVersion), expected 6.1"
        }
        if ($info.SubsystemVersion -ne '6.1') {
            $errors += "subsystem version is $($info.SubsystemVersion), expected 6.1"
        }
        if ($info.Subsystem -ne $expectedSubsystemValue) {
            $errors += "subsystem is $($info.Subsystem), expected $ExpectedSubsystem ($expectedSubsystemValue)"
        }
        if (($info.DllCharacteristics -band 0x0040) -eq 0) {
            $errors += "DYNAMICBASE is not set"
        }
        if (($info.DllCharacteristics -band 0x0100) -eq 0) {
            $errors += "NXCOMPAT is not set"
        }

        foreach ($import in $info.Imports) {
            $lower = $import.ToLowerInvariant()
            foreach ($pattern in $forbiddenPatterns) {
                if ($lower.Contains($pattern)) {
                    $errors += "forbidden runtime import: $import"
                }
            }
            if ($allowPatterns.Count -gt 0 -and $allowPatterns -notcontains $lower) {
                $errors += "unexpected import: $import"
            }
        }

        $summary = "machine=x64 format=$($info.Format) os=$($info.OsVersion) " +
            "subsystem=$($info.SubsystemVersion)/$ExpectedSubsystem " +
            ("dll=0x{0:X4} imports={1}" -f $info.DllCharacteristics,
                (($info.Imports | Sort-Object) -join ','))

        if ($errors.Count -gt 0) {
            Write-Host "FAIL $($info.Path)"
            Write-Host "  $summary"
            $errors | ForEach-Object { Write-Host "  - $_" }
            $failed = $true
        } else {
            Write-Host "PASS $($info.Path)"
            Write-Host "  $summary"
        }
    } catch {
        Write-Host "FAIL $path"
        Write-Host "  - $($_.Exception.Message)"
        $failed = $true
    }
}

if ($failed) {
    exit 1
}
exit 0
