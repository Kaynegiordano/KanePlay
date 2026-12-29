# SPDX-License-Identifier: GPL-3.0-only
# Downloads the untouched official NVIDIA Maxine VFX 1.3.0 DLL (nvVFXVideoFrameGeneration.dll)
# directly from NVIDIA's public PyPI index using HTTP Range + Deflate streaming, verifies its
# exact SHA-256 hash, and installs it into %LOCALAPPDATA%\KaneMode\vfg for Veyra VFG.
param(
    [string]$TargetDir = (Join-Path $env:LOCALAPPDATA 'KaneMode\vfg')
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.Net.Http

$WheelUrl = 'https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp311-cp311-win_amd64.whl'
$ExpectedDllSha256 = '270CF4FFF9329908F9770D306CB51B910EE04323AF5520CD02A98A2E22ABA795'
$DllName = 'nvVFXVideoFrameGeneration.dll'

New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
$DstPath = Join-Path $TargetDir $DllName
$PartPath = "$DstPath.part"

if ((Test-Path $DstPath) -and ((Get-FileHash -Algorithm SHA256 $DstPath).Hash -eq $ExpectedDllSha256)) {
    Write-Output 'PROGRESS 100'
    Write-Output "DONE $DstPath"
    exit 0
}

[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12 -bor 3072
$client = New-Object System.Net.Http.HttpClient
$client.Timeout = [TimeSpan]::FromMinutes(15)

try {
    Write-Output 'PROGRESS 1'
    # 1) Probe total size and locate the ZIP Central Directory
    $headReq = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Head, $WheelUrl)
    $headResp = $client.SendAsync($headReq).GetAwaiter().GetResult()
    $headResp.EnsureSuccessStatusCode() | Out-Null
    $totalSize = [long]$headResp.Content.Headers.ContentLength
    $headResp.Dispose()

    $tailLen = [Math]::Min([long]65536, $totalSize)
    $tailReq = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $WheelUrl)
    $tailReq.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue(($totalSize - $tailLen), ($totalSize - 1))
    $tailResp = $client.SendAsync($tailReq).GetAwaiter().GetResult()
    $tailResp.EnsureSuccessStatusCode() | Out-Null
    $tail = $tailResp.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult()
    $tailResp.Dispose()

    $eocd = -1
    for ($i = $tail.Length - 22; $i -ge 0; $i--) {
        if ($tail[$i] -eq 0x50 -and $tail[$i+1] -eq 0x4B -and $tail[$i+2] -eq 0x05 -and $tail[$i+3] -eq 0x06) {
            $eocd = $i
            break
        }
    }
    if ($eocd -lt 0) { throw 'Invalid wheel archive (EOCD not found)' }
    $cdSize = [long][BitConverter]::ToUInt32($tail, $eocd + 12)
    $cdOff  = [long][BitConverter]::ToUInt32($tail, $eocd + 16)

    $cdReq = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $WheelUrl)
    $cdReq.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue($cdOff, ($cdOff + $cdSize - 1))
    $cdResp = $client.SendAsync($cdReq).GetAwaiter().GetResult()
    $cdResp.EnsureSuccessStatusCode() | Out-Null
    $cd = $cdResp.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult()
    $cdResp.Dispose()

    $pos = 0
    $compSize = [long]0
    $uncompSize = [long]0
    $lfhOff = [long]0
    $found = $false
    while ($pos + 46 -le $cd.Length) {
        if ([BitConverter]::ToUInt32($cd, $pos) -ne 0x02014B50) { break }
        $compSize   = [long][BitConverter]::ToUInt32($cd, $pos + 20)
        $uncompSize = [long][BitConverter]::ToUInt32($cd, $pos + 24)
        $nameLen    = [int][BitConverter]::ToUInt16($cd, $pos + 28)
        $extraLen   = [int][BitConverter]::ToUInt16($cd, $pos + 30)
        $commLen    = [int][BitConverter]::ToUInt16($cd, $pos + 32)
        $lfhOff     = [long][BitConverter]::ToUInt32($cd, $pos + 42)
        $name = [Text.Encoding]::UTF8.GetString($cd, $pos + 46, $nameLen)
        if ($name -eq "nvvfx/libs/$DllName") {
            $found = $true
            break
        }
        $pos += 46 + $nameLen + $extraLen + $commLen
    }
    if (-not $found) { throw "$DllName not found in NVIDIA wheel" }

    # 2) Read 30-byte Local File Header to get exact deflated stream offset
    $lfhReq = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $WheelUrl)
    $lfhReq.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue($lfhOff, ($lfhOff + 29))
    $lfhResp = $client.SendAsync($lfhReq).GetAwaiter().GetResult()
    $lfhResp.EnsureSuccessStatusCode() | Out-Null
    $lfh = $lfhResp.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult()
    $lfhResp.Dispose()

    $lfhNameLen  = [int][BitConverter]::ToUInt16($lfh, 26)
    $lfhExtraLen = [int][BitConverter]::ToUInt16($lfh, 28)
    $dataStart   = $lfhOff + 30 + $lfhNameLen + $lfhExtraLen
    $dataEnd     = $dataStart + $compSize - 1

    # 3) Stream-decompress nvVFXVideoFrameGeneration.dll directly to disk and hash on the fly
    $dlReq = New-Object System.Net.Http.HttpRequestMessage([System.Net.Http.HttpMethod]::Get, $WheelUrl)
    $dlReq.Headers.Range = New-Object System.Net.Http.Headers.RangeHeaderValue($dataStart, $dataEnd)
    $dlResp = $client.SendAsync($dlReq, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead).GetAwaiter().GetResult()
    $dlResp.EnsureSuccessStatusCode() | Out-Null

    $netStream = $dlResp.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
    $deflate = New-Object System.IO.Compression.DeflateStream($netStream, [System.IO.Compression.CompressionMode]::Decompress)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $outFile = [System.IO.File]::Create($PartPath)
    $buf = New-Object byte[] (262144)
    $written = [long]0
    $lastPct = 1

    try {
        while (($read = $deflate.Read($buf, 0, $buf.Length)) -gt 0) {
            $outFile.Write($buf, 0, $read)
            $sha.TransformBlock($buf, 0, $read, $null, 0) | Out-Null
            $written += $read
            if ($uncompSize -gt 0) {
                $pct = [Math]::Min(99, [Math]::Max(2, [int](($written * 98) / $uncompSize) + 1))
                if ($pct -ge $lastPct + 2) {
                    $lastPct = $pct
                    Write-Output "PROGRESS $pct"
                }
            }
        }
        $sha.TransformFinalBlock($buf, 0, 0) | Out-Null
    } finally {
        $outFile.Dispose()
        $deflate.Dispose()
        $netStream.Dispose()
        $dlResp.Dispose()
    }

    $actualSha = ([BitConverter]::ToString($sha.Hash) -replace '-', '').ToUpperInvariant()
    $sha.Dispose()
    if ($actualSha -ne $ExpectedDllSha256) {
        Remove-Item $PartPath -Force -ErrorAction SilentlyContinue
        throw "SHA-256 mismatch: expected $ExpectedDllSha256, got $actualSha"
    }

    Move-Item $PartPath $DstPath -Force
    Write-Output 'PROGRESS 100'
    Write-Output "DONE $DstPath"
} finally {
    $client.Dispose()
}
