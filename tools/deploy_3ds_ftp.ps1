# Upload PrincessCrownRecomp.3dsx + optional fastboot_3ds.bin to a 3DS running ftpd.
# Example: .\tools\deploy_3ds_ftp.ps1 -HostIp <3DS_IP> -Port 5000
param(
    [Parameter(Mandatory = $true)][string]$HostIp,
    [int]$Port = 5000,
    [switch]$SkipFastboot
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

function Send-FtpFile([string]$LocalPath, [string]$RemotePath) {
    if (-not (Test-Path -LiteralPath $LocalPath)) { throw "Missing local file: $LocalPath" }
    $uri = "ftp://${HostIp}:${Port}${RemotePath}"
    $req = [System.Net.FtpWebRequest]::Create($uri)
    $req.Method = [System.Net.WebRequestMethods+Ftp]::UploadFile
    $req.UseBinary = $true
    $req.UsePassive = $true
    $req.KeepAlive = $false
    $req.Timeout = 60000
    $bytes = [System.IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $LocalPath).Path)
    $req.ContentLength = $bytes.Length
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $rs = $req.GetRequestStream()
    $rs.Write($bytes, 0, $bytes.Length)
    $rs.Close()
    $resp = $req.GetResponse()
    $status = $resp.StatusDescription.Trim()
    $resp.Close()
    $sw.Stop()
    Write-Output ("Uploaded {0} ({1:N2} MB) in {2:N1}s -> {3}" -f $RemotePath, ($bytes.Length / 1MB), $sw.Elapsed.TotalSeconds, $status)
}

Send-FtpFile 'out/3ds/PrincessCrownRecomp.3dsx' '/3ds/PrincessCrownRecomp/PrincessCrownRecomp.3dsx'
if (-not $SkipFastboot -and (Test-Path -LiteralPath 'out/3ds/fastboot_3ds.bin')) {
    Send-FtpFile 'out/3ds/fastboot_3ds.bin' '/3ds/PrincessCrownRecomp/fastboot_3ds.bin'
}
Write-Output 'FTP deploy complete!'
