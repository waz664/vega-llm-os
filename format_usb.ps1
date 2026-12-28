#Requires -RunAsAdministrator
$ErrorActionPreference = 'Stop'

$diskNum = 1
$disk = Get-Disk -Number $diskNum
if ($disk.BusType -ne 'USB' -or $disk.FriendlyName -notlike '*SanDisk*') {
    throw "Safety check failed: Disk $diskNum is '$($disk.FriendlyName)' ($($disk.BusType)), not the expected SanDisk USB drive. Aborting."
}

Write-Host "Wiping and repartitioning Disk $diskNum ($($disk.FriendlyName), $([math]::Round($disk.Size/1GB,1)) GiB)..." -ForegroundColor Yellow

# Use diskpart for reliable clean + GPT + single full-size partition on USB flash drives
$dpScript = @"
select disk $diskNum
clean
convert gpt
create partition primary
assign letter=E
"@
$dpScript | diskpart
if ($LASTEXITCODE -ne 0) {
    throw "diskpart failed with exit code $LASTEXITCODE"
}
Start-Sleep -Seconds 2

Write-Host "Formatting E:\ as single full-size FAT32 volume (VEGA_LLM)..." -ForegroundColor Yellow
& format.com E: /FS:FAT32 /Q /V:VEGA_LLM /Y
if ($LASTEXITCODE -ne 0) {
    throw "format.com failed with exit code $LASTEXITCODE"
}

# Copy BOOTX64.EFI onto the USB drive
$srcEfi = "c:\Users\brian\OneDrive\Documents\RPi_OS\vega_llm_os\EFI\BOOT\BOOTX64.EFI"
if (-not (Test-Path $srcEfi)) {
    throw "Missing source EFI binary: $srcEfi"
}

$dstDir = "E:\EFI\BOOT"
New-Item -ItemType Directory -Path $dstDir -Force | Out-Null
Copy-Item -Path $srcEfi -Destination "$dstDir\BOOTX64.EFI" -Force

Write-Host "`nDone! USB drive summary:" -ForegroundColor Green
Get-Volume -DriveLetter E | Format-Table DriveLetter, FileSystemLabel, FileSystem, @{N='SizeGB';E={[math]::Round($_.Size/1GB,2)}}, @{N='FreeGB';E={[math]::Round($_.SizeRemaining/1GB,2)}} -AutoSize
Get-ChildItem "E:\EFI\BOOT" | Format-Table Name, Length, LastWriteTime -AutoSize
