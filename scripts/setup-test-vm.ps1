<#
.SYNOPSIS
    Provisions a Hyper-V Windows test VM with 3 virtual disks (Origin, Cache, Metadata)
    and Secure Boot disabled for safely testing winblockcache.sys with Driver Verifier.

.EXAMPLE
    .\scripts\setup-test-vm.ps1 -VmName "WinBlockCacheTest" -IsoPath "C:\ISOs\Win11.iso" -VmDir "C:\VMs\WinBlockCacheTest"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$VmName,

    [Parameter(Mandatory = $true)]
    [string]$IsoPath,

    [string]$VmDir = "C:\VMs\$VmName",
    [int64]$MemoryStartupBytes = 4GB,
    [int]$ProcessorCount = 4,
    [string]$SwitchName = "Default Switch"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $IsoPath)) {
    throw "ISO not found: $IsoPath"
}

New-Item -ItemType Directory -Force -Path $VmDir | Out-Null

$osVhdx     = Join-Path $VmDir "$VmName-OS.vhdx"
$originVhdx = Join-Path $VmDir "$VmName-Origin-4GB.vhdx"
$cacheVhdx  = Join-Path $VmDir "$VmName-Cache-512MB.vhdx"
$metaVhdx   = Join-Path $VmDir "$VmName-Meta-64MB.vhdx"

Write-Host "Creating Gen2 Hyper-V VM '$VmName' in $VmDir ..."
New-VM -Name $VmName -MemoryStartupBytes $MemoryStartupBytes -Generation 2 -NewVHDPath $osVhdx -NewVHDSizeBytes 60GB -SwitchName $SwitchName | Out-Null
Set-VMProcessor -VMName $VmName -Count $ProcessorCount
# Disable Secure Boot so test-signed kernel drivers can load (bcdedit /set testsigning on)
Set-VMFirmware -VMName $VmName -EnableSecureBoot Off
Set-VMMemory -VMName $VmName -DynamicMemoryEnabled $false

Write-Host "Creating 3 test VHDXs (Origin=4GiB, Cache=512MiB, Meta=64MiB) ..."
New-VHD -Path $originVhdx -SizeBytes 4GB   -Dynamic | Out-Null
New-VHD -Path $cacheVhdx  -SizeBytes 512MB -Dynamic | Out-Null
New-VHD -Path $metaVhdx   -SizeBytes 64MB  -Dynamic | Out-Null

Add-VMHardDiskDrive -VMName $VmName -Path $originVhdx
Add-VMHardDiskDrive -VMName $VmName -Path $cacheVhdx
Add-VMHardDiskDrive -VMName $VmName -Path $metaVhdx
Add-VMDvdDrive      -VMName $VmName -Path $IsoPath

Write-Host ""
Write-Host "VM '$VmName' created successfully!"
Write-Host "Next steps inside the guest VM (Admin PowerShell):"
Write-Host "  1. Install Windows onto Disk 0 (60 GB OS disk)."
Write-Host "  2. Enable test signing & kernel debugging:"
Write-Host "       bcdedit /set testsigning on"
Write-Host "       bcdedit /debug on"
Write-Host "       bcdedit /dbgsettings net hostip:<HOST_IP> port:50000"
Write-Host "       shutdown /r /t 0"
Write-Host "  3. Copy the CI artifact folder (winblockcache.sys/.inf/.cat + winblockcachectl.exe)"
Write-Host "     and scripts\run-driver-tests.ps1 into the VM and run .\run-driver-tests.ps1."
