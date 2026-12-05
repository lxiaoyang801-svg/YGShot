param(
    [string]$BaseExe = ""
)

$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BaseExe)) {
    $BaseExe = Join-Path $root "build\YGShot.exe"
}
if (!(Test-Path $BaseExe)) { throw "Base EXE not found: $BaseExe" }

function New-SingleExeBundle([string]$baseExePath, [string]$outExePath, [hashtable]$packs) {
    $baseBytes = [System.IO.File]::ReadAllBytes($baseExePath)
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write($baseBytes)

    $sha = [System.Security.Cryptography.SHA256]::Create()
    $entries = @()

    foreach ($name in $packs.Keys) {
        $zipPath = $packs[$name]
        if (!(Test-Path $zipPath)) { throw "Pack ZIP not found: $zipPath" }
        $zipBytes = [System.IO.File]::ReadAllBytes($zipPath)
        $offset = [uint64]$ms.Position
        $bw.Write($zipBytes)
        $hash = $sha.ComputeHash($zipBytes)
        $entries += [PSCustomObject]@{
            Name   = $name
            Offset = $offset
            Size   = [uint64]$zipBytes.Length
            Sha256 = $hash
        }
        Write-Output "  Packed [$name]: $([Math]::Round($zipBytes.Length / 1MB, 2)) MB at offset $offset"
    }

    $tableOffset = [uint64]$ms.Position
    foreach ($e in $entries) {
        $nameBuf = New-Object byte[] 16
        $nameRaw = [System.Text.Encoding]::ASCII.GetBytes($e.Name)
        [Array]::Copy($nameRaw, $nameBuf, [Math]::Min($nameRaw.Length, 15))
        $bw.Write($nameBuf)
        $bw.Write([uint64]$e.Offset)
        $bw.Write([uint64]$e.Size)
        $bw.Write($e.Sha256)
    }

    # OverlayFooter (24 bytes): magic[8] + entryCount(u32) + reserved(u32) + tableOffset(u64)
    $bw.Write([System.Text.Encoding]::ASCII.GetBytes("YGPK0001"))
    $bw.Write([uint32]$entries.Count)
    $bw.Write([uint32]0)
    $bw.Write([uint64]$tableOffset)
    $bw.Flush()

    [System.IO.File]::WriteAllBytes($outExePath, $ms.ToArray())
    $bw.Dispose(); $ms.Dispose(); $sha.Dispose()

    $fi = Get-Item $outExePath
    Write-Output "[OK] Created single-EXE: $($fi.FullName) ($([Math]::Round($fi.Length / 1MB, 2)) MB)"
}

$ocrZip   = Join-Path $root "assets\ocr_pack.zip"
$transZip = Join-Path $root "assets\translate_zh_en.zip"
$distDir  = Join-Path $root "dist"
$outExe   = Join-Path $distDir "YGShot.exe"
$transDir = Join-Path $distDir "translate"

New-Item -ItemType Directory -Force -Path $distDir | Out-Null

# 清理旧版本多 EXE / 旧中文名产物，只保留干净单一成品到 dist\YGShot.exe
foreach ($legacy in @(
    (Join-Path $distDir "YG截图.exe"),
    (Join-Path $root "build\YG截图.exe"),
    (Join-Path $root "build\YG截图_OCR.exe"),
    (Join-Path $root "build\YG截图_全功能离线版.exe")
)) {
    if (Test-Path $legacy) { Remove-Item -LiteralPath $legacy -Force -ErrorAction SilentlyContinue }
}

Write-Output "Building single OCR-bundled EXE -> dist\YGShot.exe..."
New-SingleExeBundle $BaseExe $outExe @{ "ocr" = $ocrZip }

# 若存在本地离线翻译包，同步释放到同目录 dist\translate\ 作为即放即用外置依赖
if ((Test-Path $transZip) -and !(Test-Path (Join-Path $transDir "bergamot.dll"))) {
    Write-Output "Extracting external translate plugin -> dist\translate\..."
    Expand-Archive -LiteralPath $transZip -DestinationPath $distDir -Force
}
if (Test-Path (Join-Path $transDir "bergamot.dll")) {
    Write-Output "[OK] External translate folder ready: $transDir"
}
