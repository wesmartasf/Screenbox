param(
    [Parameter(Mandatory = $false)]
    [string]$AssetsDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "Screenbox/Assets"),

    [Parameter(Mandatory = $false)]
    [string]$OutputPath = (Join-Path (Split-Path -Parent $PSScriptRoot) "Screenbox/Assets/Screenbox.ico")
)

$ErrorActionPreference = 'Stop'

$sizes = @(16, 24, 32, 48, 256)
$entries = @()

foreach ($size in $sizes) {
    $candidates = @(
        (Join-Path $AssetsDir "Square44x44Logo.targetsize-${size}_altform-unplated.png"),
        (Join-Path $AssetsDir "Square44x44Logo.targetsize-${size}.png")
    )

    $pngPath = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $pngPath) {
        throw "Could not find Square44x44Logo targetsize=${size} PNG in $AssetsDir"
    }

    $bytes = [System.IO.File]::ReadAllBytes($pngPath)
    if ($bytes.Length -lt 24 -or $bytes[0] -ne 0x89 -or $bytes[1] -ne 0x50 -or $bytes[2] -ne 0x4E -or $bytes[3] -ne 0x47) {
        throw "File is not a valid PNG: $pngPath"
    }

    # Read actual dimensions from PNG IHDR chunk (big-endian uint32 at offsets 16 and 20)
    $width = ($bytes[16] -shl 24) -bor ($bytes[17] -shl 16) -bor ($bytes[18] -shl 8) -bor $bytes[19]
    $height = ($bytes[20] -shl 24) -bor ($bytes[21] -shl 16) -bor ($bytes[22] -shl 8) -bor $bytes[23]
    if ($width -gt 256 -or $height -gt 256) {
        throw "Icon dimension ${width}x${height} exceeds 256x256 in $pngPath"
    }

    $entries += [PSCustomObject]@{
        Width  = if ($width -eq 256) { 0 } else { [byte]$width }
        Height = if ($height -eq 256) { 0 } else { [byte]$height }
        Bytes  = $bytes
    }
}

$outputDir = Split-Path -Parent $OutputPath
if ($outputDir -and -not (Test-Path $outputDir)) {
    New-Item -ItemType Directory -Path $outputDir -Force | Out-Null
}

$fs = [System.IO.File]::Open($OutputPath, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write)
$bw = New-Object System.IO.BinaryWriter($fs)

try {
    # ICONDIR header
    $bw.Write([uint16]0)              # Reserved
    $bw.Write([uint16]1)              # Image type: 1 = icon
    $bw.Write([uint16]$entries.Count) # Number of images

    $offset = [uint32](6 + (16 * $entries.Count))

    # ICONDIRENTRY table
    foreach ($entry in $entries) {
        $bw.Write([byte]$entry.Width)
        $bw.Write([byte]$entry.Height)
        $bw.Write([byte]0)                  # Color count (0 for >=8bpp)
        $bw.Write([byte]0)                  # Reserved
        $bw.Write([uint16]1)                # Color planes
        $bw.Write([uint16]32)               # Bits per pixel
        $bw.Write([uint32]$entry.Bytes.Length)
        $bw.Write([uint32]$offset)
        $offset += [uint32]$entry.Bytes.Length
    }

    # Image payloads (raw PNG)
    foreach ($entry in $entries) {
        $bw.Write($entry.Bytes)
    }
}
finally {
    $bw.Dispose()
    $fs.Dispose()
}

Write-Host "Generated $OutputPath with $($entries.Count) PNG sizes ($((Get-Item $OutputPath).Length) bytes)."
