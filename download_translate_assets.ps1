$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$root = "c:\Users\LEGION\Desktop\截图工具\YGShot"
$assetsDir = Join-Path $root "assets"
$stageDir  = Join-Path $assetsDir "_translate_stage"
$pkgRoot   = Join-Path $stageDir "translate"
$outZip    = Join-Path $assetsDir "translate_zh_en.zip"

New-Item -ItemType Directory -Force -Path $assetsDir | Out-Null
if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
New-Item -ItemType Directory -Force -Path $pkgRoot | Out-Null

function Download-File($url, $dest) {
    Write-Output "Downloading: $url"
    Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing
    $sz = (Get-Item $dest).Length
    Write-Output "  -> $([Math]::Round($sz / 1MB, 2)) MB"
}

function Gunzip-File($gzPath, $outPath) {
    $fs = [IO.File]::OpenRead($gzPath)
    $gz = New-Object IO.Compression.GzipStream($fs, [IO.Compression.CompressionMode]::Decompress)
    $os = [IO.File]::Create($outPath)
    $gz.CopyTo($os)
    $os.Close(); $gz.Close(); $fs.Close()
    Remove-Item -Force $gzPath
}

# 1. 下载 BergamotTranslatorSharp 0.5.1 并提取 win-x64 native DLL
$nupkgPath = Join-Path $stageDir "bergamot.nupkg"
Download-File "https://api.nuget.org/v3-flatcontainer/bergamottranslatorsharp/0.5.1/bergamottranslatorsharp.0.5.1.nupkg" $nupkgPath

Add-Type -AssemblyName System.IO.Compression.FileSystem
$z = [System.IO.Compression.ZipFile]::OpenRead($nupkgPath)
foreach ($e in $z.Entries) {
    if ($e.FullName -like "runtimes/win-x64/native/*" -and -not [string]::IsNullOrEmpty($e.Name)) {
        $dst = Join-Path $pkgRoot $e.Name
        [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, $dst, $true)
        Write-Output "Extracted native: $($e.Name) ($([Math]::Round($e.Length / 1MB, 2)) MB)"
    }
}
$z.Dispose()
Remove-Item -Force $nupkgPath

if (!(Test-Path (Join-Path $pkgRoot "bergamot.dll"))) {
    throw "bergamot.dll not found in win-x64 native!"
}

# 2. 下载 Mozilla Firefox Translations 官方 INT8 中英双向模型
$gcsBase = "https://storage.googleapis.com/moz-fx-translations-data--303e-prod-translations-data/"
$pairs = @(
    @{
        id    = "zh-en"
        dir   = "models/zh-en/cjk_icu_base_LQeOIbF7Sbq3XA8lsRPotw/exported"
        stem  = "zhen"
        split = $false
    },
    @{
        id    = "en-zh"
        dir   = "models/en-zh/llmaat_finetune10M_qe8_f2_ByQcSxGXQRqGi-UTxYE43g/exported"
        stem  = "enzh"
        split = $true
    }
)

foreach ($p in $pairs) {
    $pairDir = Join-Path $pkgRoot ("models\" + $p.id)
    New-Item -ItemType Directory -Force -Path $pairDir | Out-Null

    $files = @(
        "model.$($p.stem).intgemm.alphas.bin.gz",
        "lex.50.50.$($p.stem).s2t.bin.gz"
    )
    if ($p.split) {
        $files += "srcvocab.$($p.stem).spm.gz"
        $files += "trgvocab.$($p.stem).spm.gz"
    } else {
        $files += "vocab.$($p.stem).spm.gz"
    }

    foreach ($fn in $files) {
        $gzPath  = Join-Path $pairDir $fn
        $outPath = Join-Path $pairDir ($fn -replace '\.gz$', '')
        Download-File ($gcsBase + $p.dir + "/" + $fn) $gzPath
        Gunzip-File $gzPath $outPath
    }

    $v0 = if ($p.split) { "srcvocab.$($p.stem).spm" } else { "vocab.$($p.stem).spm" }
    $v1 = if ($p.split) { "trgvocab.$($p.stem).spm" } else { "vocab.$($p.stem).spm" }
    $yml = @"
relative-paths: true
models:
- model.$($p.stem).intgemm.alphas.bin
vocabs:
- $v0
- $v1
shortlist:
- lex.50.50.$($p.stem).s2t.bin
- false
beam-size: 1
normalize: 1.0
word-penalty: 0
max-length-break: 128
mini-batch-words: 1024
workspace: 128
max-length-factor: 2.0
skip-cost: true
cpu-threads: 0
quiet: true
quiet-translation: true
gemm-precision: int8shiftAlphaAll
alignment: soft
"@
    [IO.File]::WriteAllText((Join-Path $pairDir "config.intgemm8bitalpha.yml"), $yml, (New-Object System.Text.UTF8Encoding($false)))
    Write-Output "Prepared pair [$($p.id)]"
}

# 3. 打包成标准 Deflate ZIP（统一包含顶层 translate/ 目录，匹配 overlay_pack 解压规则）
if (Test-Path $outZip) { Remove-Item -Force $outZip }
[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $outZip, [System.IO.Compression.CompressionLevel]::Optimal, $false)
Remove-Item -Recurse -Force $stageDir

$fi = Get-Item $outZip
Write-Output "[OK] Created translate asset pack: $($fi.FullName) ($([Math]::Round($fi.Length / 1MB, 2)) MB)"
