# Over-the-air (OTA) deployment script: pushes BOOTX64.EFI over Gigabit Ethernet
# to /boot/efi/EFI/BOOT/BOOTX64.EFI on vega-llm, verifies SHA-256, and optionally reboots.
param(
    [string]$HostIp = "192.168.128.8",
    [string]$EfiPath = "$PSScriptRoot\..\EFI\BOOT\BOOTX64.EFI",
    [switch]$Reboot
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $EfiPath)) { throw "EFI binary not found: $EfiPath" }
$expectedHash = (Get-FileHash $EfiPath -Algorithm SHA256).Hash.ToLower()
Write-Host "Deploying $EfiPath (SHA-256: $expectedHash) to $HostIp..." -ForegroundColor Cyan

function Invoke-VegaCmd($cmd, $waitSec = 10, $marker = "CMD_DONE") {
    $c = New-Object System.Net.Sockets.TcpClient($HostIp, 23)
    $s = $c.GetStream(); $s.ReadTimeout = 2000; Start-Sleep -Milliseconds 300
    $buf = New-Object byte[] 32768
    while ($s.DataAvailable) { $null = $s.Read($buf, 0, $buf.Length) }
    $b = [System.Text.Encoding]::ASCII.GetBytes($cmd + "`r`necho $marker`r`nexit`r`n")
    $s.Write($b, 0, $b.Length); $s.Flush()
    $out = ""
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $waitSec) {
        if ($s.DataAvailable) {
            $n = $s.Read($buf, 0, $buf.Length)
            if ($n -gt 0) {
                $out += [System.Text.Encoding]::UTF8.GetString($buf, 0, $n)
                if ($out -match $marker) { break }
            }
        } else { Start-Sleep -Milliseconds 150 }
    }
    $c.Close()
    return $out
}

Invoke-VegaCmd 'cp /boot/efi/EFI/BOOT/BOOTX64.EFI /boot/efi/EFI/BOOT/BOOTX64.BAK.EFI 2>/dev/null || true; rm -f /boot/efi/EFI/BOOT/BOOTX64.EFI; (nc -l -p 9020 > /boot/efi/EFI/BOOT/BOOTX64.EFI && sync) </dev/null >/dev/null 2>&1 &' 4 "NC_READY" | Out-Null

$fs = [System.IO.File]::OpenRead((Resolve-Path $EfiPath))
$tc = New-Object System.Net.Sockets.TcpClient($HostIp, 9020)
$ts = $tc.GetStream(); $fs.CopyTo($ts, 1048576); $ts.Flush(); $tc.Close(); $fs.Close()
Start-Sleep -Seconds 2

$shaOut = Invoke-VegaCmd 'sync; sha256sum /boot/efi/EFI/BOOT/BOOTX64.EFI' 8 "SHA_DONE"
if ($shaOut -notmatch $expectedHash) {
    throw "SHA-256 verification failed! Output: $shaOut"
}
Write-Host "SHA-256 verified bit-for-bit on NVMe ESP!" -ForegroundColor Green

if ($Reboot) {
    Write-Host "Rebooting $HostIp..." -ForegroundColor Yellow
    $rc = New-Object System.Net.Sockets.TcpClient($HostIp, 23)
    $rs = $rc.GetStream(); Start-Sleep -Milliseconds 300
    $rb = [System.Text.Encoding]::ASCII.GetBytes("killall llama-server 2>/dev/null; sleep 1; sync; umount /boot/efi /models 2>/dev/null; sync; reboot -f`r`n")
    $rs.Write($rb, 0, $rb.Length); $rs.Flush()
    Start-Sleep -Seconds 2
    $rc.Close()
}
