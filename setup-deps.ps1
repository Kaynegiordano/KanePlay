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

# Intel XeSS SDK 3.0.2 runtime DLLs (libxess_fg.dll + libxell.dll) & C headers for Intel XeSS-FG
$XessVersion = "3.0.2"
$XessZipUrl = "https://github.com/intel/xess/releases/download/v$XessVersion/XeSS_SDK_$XessVersion.zip"
$XessFgExpectedHash = "EC5E0C65E075570C6EDE72618BB666D0BE0C2E10B2EA9762C0FE8CB8E375AB27"
$XellExpectedHash = "D2030DCD694FDA8F2EC7E044B13E6DB8F0B56D4BA9113A5EFAD334E3F3DED8C7"
$XessArchive = Join-Path $env:TEMP "XeSS_SDK_$XessVersion.zip"
$XessExtract = Join-Path $env:TEMP "xess-sdk-$XessVersion-extract"
Write-Host "Downloading Intel XeSS SDK $XessVersion (libxess_fg.dll + libxell.dll)..." -ForegroundColor Cyan
curl.exe -s -L -f -o "$XessArchive" "$XessZipUrl"
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
if (Test-Path $XessExtract) { Remove-Item $XessExtract -Recurse -Force }
[System.IO.Compression.ZipFile]::ExtractToDirectory($XessArchive, $XessExtract)
$XessFgDst = Join-Path $X64LibDir "libxess_fg.dll"
$XellDst = Join-Path $X64LibDir "libxell.dll"
Copy-Item (Join-Path $XessExtract "bin\libxess_fg.dll") $XessFgDst -Force
Copy-Item (Join-Path $XessExtract "bin\libxell.dll") $XellDst -Force
$X64IncDir = Join-Path $TargetDir "include\x64"
New-Item -ItemType Directory -Force -Path (Join-Path $X64IncDir "xess_fg") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $X64IncDir "xell") | Out-Null
Copy-Item (Join-Path $XessExtract "inc\xess_fg\*.h") (Join-Path $X64IncDir "xess_fg\") -Force
Copy-Item (Join-Path $XessExtract "inc\xell\*.h") (Join-Path $X64IncDir "xell\") -Force
Remove-Item $XessExtract -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item $XessArchive -Force -ErrorAction SilentlyContinue
$FgHash = (Get-FileHash -Algorithm SHA256 $XessFgDst).Hash
if ($FgHash -ne $XessFgExpectedHash) {
    Remove-Item $XessFgDst -Force -ErrorAction SilentlyContinue
    throw "SHA-256 mismatch for libxess_fg.dll: expected $XessFgExpectedHash, got $FgHash"
}
$LlHash = (Get-FileHash -Algorithm SHA256 $XellDst).Hash
if ($LlHash -ne $XellExpectedHash) {
    Remove-Item $XellDst -Force -ErrorAction SilentlyContinue
    throw "SHA-256 mismatch for libxell.dll: expected $XellExpectedHash, got $LlHash"
}

Write-Host "Dependencies successfully deployed" -ForegroundColor Green