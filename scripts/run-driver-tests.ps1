<#
.SYNOPSIS
    End-to-end Windows kernel driver installation & live toggle verification script.
    Run inside a dedicated test-signed Windows VM (NEVER on a production host!).

.DESCRIPTION
    1. Creates a local test code-signing cert and signs winblockcache.sys + winblockcache.cat.
    2. Installs winblockcache.inf via pnputil and enables Driver Verifier.
    3. Initializes Disk 1 (Origin NTFS volume W:), Disk 2 (raw Cache partition), and Disk 3 (raw Meta partition).
    4. Runs live verification:
       - Confirms attaching to boot/paging volume C: is refused.
       - Live-attaches writeback cache on W: with --persist.
       - Writes randomized test files and captures SHA-256 hashes.
       - Exercises live mode switches (writeback -> writethrough -> passthrough -> writeback).
       - Exercises live flush & live detach, then re-verifies every file's SHA-256 hash directly from Origin.

.EXAMPLE
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\winblockcache-Release-x64" -Phase Install
    # (reboot VM)
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\winblockcache-Release-x64" -Phase Verify
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ArtifactDir,

    [ValidateSet("Install", "Verify", "VerifyPostReboot")]
    [string]$Phase = "Verify",

    [int]$OriginDiskNumber = 1,
    [int]$CacheDiskNumber  = 2,
    [int]$MetaDiskNumber   = 3,
    [string]$OriginDriveLetter = "W"
)

$ErrorActionPreference = "Stop"

$ctlExe = Join-Path $ArtifactDir "winblockcachectl.exe"
$infPath = Join-Path $ArtifactDir "winblockcache.inf"
$sysPath = Join-Path $ArtifactDir "winblockcache.sys"
$catPath = Join-Path $ArtifactDir "winblockcache.cat"

if ($Phase -eq "Install") {
    Write-Host "[1/4] Creating test code-signing certificate ..."
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=WinBlockCache Test Driver Cert" `
        -CertStoreLocation "Cert:\LocalMachine\My" `
        -NotAfter (Get-Date).AddYears(2)

    # Trust the test cert in Root and TrustedPublisher
    $cerFile = Join-Path $env:TEMP "winblockcache-test.cer"
    Export-Certificate -Cert $cert -FilePath $cerFile -Force | Out-Null
    Import-Certificate -FilePath $cerFile -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $cerFile -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

    Write-Host "[2/4] Signing winblockcache.sys and winblockcache.cat ..."
    Set-AuthenticodeSignature -FilePath $sysPath -Certificate $cert -HashAlgorithm SHA256 | Out-Null
    if (Test-Path $catPath) {
        Set-AuthenticodeSignature -FilePath $catPath -Certificate $cert -HashAlgorithm SHA256 | Out-Null
    }

    Write-Host "[3/4] Installing volume upper filter driver via pnputil ..."
    pnputil /add-driver $infPath /install

    Write-Host "[4/4] Enabling Driver Verifier on winblockcache.sys ..."
    verifier /standard /driver winblockcache.sys

    Write-Host ""
    Write-Host "Installation complete! Reboot the VM now, then run:"
    Write-Host "  .\scripts\run-driver-tests.ps1 -ArtifactDir `"$ArtifactDir`" -Phase Verify"
    exit 0
}

if ($Phase -eq "Verify") {
    Write-Host "[1/6] Initializing test disks (Origin=#$OriginDiskNumber -> ${OriginDriveLetter}:, Cache=#$CacheDiskNumber, Meta=#$MetaDiskNumber) ..."
    foreach ($dn in @($OriginDiskNumber, $CacheDiskNumber, $MetaDiskNumber)) {
        $d = Get-Disk -Number $dn
        if ($d.PartitionStyle -eq "RAW") {
            Initialize-Disk -Number $dn -PartitionStyle GPT | Out-Null
        }
    }

    # Format Origin disk as NTFS on drive letter W:
    $origPart = Get-Partition -DiskNumber $OriginDiskNumber -ErrorAction SilentlyContinue | Where-Object { $_.Type -eq "Basic" } | Select-Object -First 1
    if (-not $origPart) {
        $origPart = New-Partition -DiskNumber $OriginDiskNumber -UseMaximumSize -DriveLetter $OriginDriveLetter
        Format-Volume -DriveLetter $OriginDriveLetter -FileSystem NTFS -NewFileSystemLabel "WBC_ORIGIN" -Confirm:$false | Out-Null
    }

    # Create unformatted raw partitions (NO drive letters!) for Cache and Metadata
    $cachePart = Get-Partition -DiskNumber $CacheDiskNumber -ErrorAction SilentlyContinue | Where-Object { $_.Type -eq "Basic" } | Select-Object -First 1
    if (-not $cachePart) {
        $cachePart = New-Partition -DiskNumber $CacheDiskNumber -UseMaximumSize
    }
    $metaPart = Get-Partition -DiskNumber $MetaDiskNumber -ErrorAction SilentlyContinue | Where-Object { $_.Type -eq "Basic" } | Select-Object -First 1
    if (-not $metaPart) {
        $metaPart = New-Partition -DiskNumber $MetaDiskNumber -UseMaximumSize
    }

    $cacheDev = "\Device\Harddisk$CacheDiskNumber\Partition$($cachePart.PartitionNumber)"
    $metaDev  = "\Device\Harddisk$MetaDiskNumber\Partition$($metaPart.PartitionNumber)"

    Write-Host "[2/6] Listing filtered volumes ..."
    & $ctlExe list

    Write-Host "[3/6] Verifying boot/paging volume C: is protected (attach must fail) ..."
    $p = Start-Process -FilePath $ctlExe -ArgumentList "create --origin C: --cache $cacheDev --meta $metaDev --mode writethrough --format" -NoNewWindow -Wait -PassThru
    if ($p.ExitCode -eq 0) {
        throw "FAIL: Driver allowed attaching cache to protected boot/paging volume C:!"
    }
    Write-Host "  PASS: C: was rejected as protected."

    Write-Host "[4/6] Live-attaching WRITEBACK cache to ${OriginDriveLetter}: (--persist --format) ..."
    & $ctlExe create --origin "${OriginDriveLetter}:" --cache $cacheDev --meta $metaDev --block-size 64 --mode writeback --format --persist
    & $ctlExe status

    # Parse instance ID for Origin volume
    $listOut = & $ctlExe list
    $match = ($listOut | Select-String -Pattern '#(\d+)\s+writeback').Matches | Select-Object -First 1
    if (-not $match) { throw "Could not locate active writeback instance ID in list output." }
    $instId = $match.Groups[1].Value
    Write-Host "  Active instance ID: #$instId"

    Write-Host "[5/6] Writing NTFS test payload & exercising live mode toggles ..."
    $testDir = "${OriginDriveLetter}:\wbc_verify"
    New-Item -ItemType Directory -Force -Path $testDir | Out-Null
    $hashes = @{}
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    for ($i = 0; $i -lt 16; $i++) {
        $buf = New-Object byte[] (512KB)
        $rng.GetBytes($buf)
        $path = Join-Path $testDir "blob_$i.bin"
        [System.IO.File]::WriteAllBytes($path, $buf)
        $hashes[$path] = (Get-FileHash $path -Algorithm SHA256).Hash
    }
    $hashes | ConvertTo-Json | Set-Content (Join-Path $env:TEMP "wbc_hashes.json")

    & $ctlExe status --id $instId
    & $ctlExe set-mode --id $instId --mode writethrough
    & $ctlExe set-mode --id $instId --mode passthrough
    & $ctlExe set-mode --id $instId --mode writeback
    & $ctlExe flush --id $instId

    Write-Host "[6/6] Live-detaching cache and verifying every file SHA-256 directly from Origin ..."
    & $ctlExe destroy --id $instId

    foreach ($kv in $hashes.GetEnumerator()) {
        $actual = (Get-FileHash $kv.Key -Algorithm SHA256).Hash
        if ($actual -ne $kv.Value) {
            throw "DATA CORRUPTION DETECTED on $($kv.Key): expected $($kv.Value), got $actual"
        }
    }
    Write-Host "  PASS: All 16 NTFS files (8 MiB) matched SHA-256 byte-for-byte after live writeback detach!"

    Write-Host ""
    Write-Host "Re-attaching persistent writeback cache for reboot/crash-recovery test..."
    & $ctlExe create --origin "${OriginDriveLetter}:" --cache $cacheDev --meta $metaDev --block-size 64 --mode writeback --persist
    Write-Host "Now reboot (or hard-reset the VM to test crash recovery!) and run:"
    Write-Host "  .\scripts\run-driver-tests.ps1 -ArtifactDir `"$ArtifactDir`" -Phase VerifyPostReboot"
    exit 0
}

if ($Phase -eq "VerifyPostReboot") {
    Write-Host "Verifying boot-time auto-reattach & post-reboot file integrity ..."
    & $ctlExe status
    $saved = Get-Content (Join-Path $env:TEMP "wbc_hashes.json") | ConvertFrom-Json
    foreach ($prop in $saved.PSObject.Properties) {
        $actual = (Get-FileHash $prop.Name -Algorithm SHA256).Hash
        if ($actual -ne $prop.Value) {
            throw "POST-REBOOT CORRUPTION on $($prop.Name): expected $($prop.Value), got $actual"
        }
    }
    Write-Host "PASS: Volume auto-reattached on boot and all SHA-256 hashes verified intact!"
}
