$ErrorActionPreference = 'Stop'

$Organization = "moonlight-stream"
$PrebuiltRepo = "moonlight-qt-deps"
$TargetDir = Join-Path $PSScriptRoot "libs\windows"
$Assets = @("windows-x64.zip", "windows-ARM64.zip")
$Tag = "v23"

if (Test-Path $TargetDir) {
    Write-Host "Cleaning target directory..." -ForegroundColor Cyan
    Remove-Item -Path "$TargetDir\*" -Recurse -Force
} else {
    New-Item -ItemType Directory -Path $TargetDir | Out-Null
}

foreach ($AssetName in $Assets) {
    $Url = "https://github.com/$Organization/$PrebuiltRepo/releases/download/$Tag/$AssetName"
    $ArchivePath = Join-Path $env:TEMP $AssetName

    Write-Host "Downloading $AssetName..." -ForegroundColor Cyan
    curl.exe -s -L -f -o "$ArchivePath" "$Url"
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }

    Write-Host "Extracting $AssetName..." -ForegroundColor Cyan
    Expand-Archive -Path $ArchivePath -DestinationPath $TargetDir -Force
    Remove-Item $ArchivePath
}

# Signed AMD FidelityFX SDK v2.4.0 DX12 runtime DLLs (MIT license) for built-in FSR 3.1 Frame Generation
$FfxTag = "v2.4.0"
$FfxDlls = @{
    "amd_fidelityfx_loader_dx12.dll"          = "E2191D3C0828BE45EB8AFFD4E3EC0378F2293ADC345B772A7170EDCF3B021ECB"
    "amd_fidelityfx_framegeneration_dx12.dll" = "E6843252F58B0341A0D80F6A20BC0D840643EE95BC48C22CAC08745344577BB6"
}
$X64LibDir = Join-Path $TargetDir "lib\x64"
New-Item -ItemType Directory -Force -Path $X64LibDir | Out-Null
foreach ($kv in $FfxDlls.GetEnumerator()) {
    $Dst = Join-Path $X64LibDir $kv.Key
    $Url = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/$FfxTag/Kits/FidelityFX/signedbin/$($kv.Key)"
    Write-Host "Downloading $($kv.Key) (FidelityFX $FfxTag)..." -ForegroundColor Cyan
    curl.exe -s -L -f -o "$Dst" "$Url"
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
    $Hash = (Get-FileHash -Algorithm SHA256 $Dst).Hash
    if ($Hash -ne $kv.Value) {
        Remove-Item $Dst -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch for $($kv.Key): expected $($kv.Value), got $Hash"
    }
}

Write-Host "Dependencies successfully deployed" -ForegroundColor Green