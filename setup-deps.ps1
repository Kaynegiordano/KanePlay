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

# Microsoft DirectML 1.15.4 redistributable runtime DLL for built-in VFG (Veyra Frame Generation)
$DmlVersion = "1.15.4"
$DmlNupkgUrl = "https://www.nuget.org/api/v2/package/Microsoft.AI.DirectML/$DmlVersion"
$DmlExpectedDllHash = "9C9E6D822561C6C41B90E6994B3E8857CF1D66DBFB1E0C4C799C7C89B4E92DA1"
$X64LibDir = Join-Path $TargetDir "lib\x64"
New-Item -ItemType Directory -Force -Path $X64LibDir | Out-Null
$DmlArchive = Join-Path $env:TEMP "microsoft.ai.directml.$DmlVersion.nupkg"
$DmlExtract = Join-Path $env:TEMP "directml-$DmlVersion-extract"
Write-Host "Downloading DirectML.dll (Microsoft.AI.DirectML $DmlVersion)..." -ForegroundColor Cyan
curl.exe -s -L -f -o "$DmlArchive" "$DmlNupkgUrl"
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
if (Test-Path $DmlExtract) { Remove-Item $DmlExtract -Recurse -Force }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::ExtractToDirectory($DmlArchive, $DmlExtract)
$DmlDst = Join-Path $X64LibDir "DirectML.dll"
Copy-Item (Join-Path $DmlExtract "bin\x64-win\DirectML.dll") $DmlDst -Force
Remove-Item $DmlExtract -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item $DmlArchive -Force -ErrorAction SilentlyContinue
$Hash = (Get-FileHash -Algorithm SHA256 $DmlDst).Hash
if ($Hash -ne $DmlExpectedDllHash) {
    Remove-Item $DmlDst -Force -ErrorAction SilentlyContinue
    throw "SHA-256 mismatch for DirectML.dll: expected $DmlExpectedDllHash, got $Hash"
}

Write-Host "Dependencies successfully deployed" -ForegroundColor Green