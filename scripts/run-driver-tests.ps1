<#
.SYNOPSIS
    Guest-side Windows kernel driver installation, Driver Verifier, fio CRC32C torture,
    live toggle, and crash-recovery validator.
    Run inside a dedicated test-signed Windows VM (or invoked automatically by run-hyperv-e2e.ps1).

.EXAMPLE
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\wbc-test" -Phase Install
    # (reboot VM)
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\wbc-test" -Phase Verify
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\wbc-test" -Phase StageCrashTest
    # (hard-reset VM)
    .\scripts\run-driver-tests.ps1 -ArtifactDir "C:\wbc-test" -Phase VerifyPostReboot
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ArtifactDir,

    [ValidateSet("Install", "Verify", "StageCrashTest", "VerifyPostReboot")]
    [string]$Phase = "Verify",

    [int]$OriginDiskNumber = 1,
    [int]$CacheDiskNumber  = 2,
    [int]$MetaDiskNumber   = 3,
    [string]$OriginDriveLetter = "W",
    [int]$TortureSeconds = 20
)

$ErrorActionPreference = "Stop"

$ctlExe  = Join-Path $ArtifactDir "winblockcachectl.exe"
$infPath = Join-Path $ArtifactDir "winblockcache.inf"
$sysPath = Join-Path $ArtifactDir "winblockcache.sys"
$catPath = Join-Path $ArtifactDir "winblockcache.cat"
$hashFile = Join-Path $env:TEMP "wbc_hashes.json"
$stateFile = Join-Path $env:TEMP "wbc_devstate.json"

function Find-FioExe {
    $cmd = Get-Command "fio.exe" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $defaultPath = "C:\Program Files\fio\fio.exe"
    if (Test-Path $defaultPath) { return $defaultPath }
    return $null
}

function Invoke-ConcurrentIoTorture {
    param(
        [string]$TargetDir,
        [string]$InstanceId,
        [int]$DurationSec = 20
    )

    $fio = Find-FioExe
    if ($fio) {
        Write-Host "  Running fio --verify=crc32c concurrent R/W torture ($DurationSec s) while toggling modes live ..."
        $fioFile = Join-Path $TargetDir "fio_torture.dat"
        $fioArgs = @(
            "--name=wbc_live_toggle",
            "--filename=$fioFile",
            "--size=64M",
            "--bsrange=4k-128k",
            "--rw=randrw",
            "--rwmixread=50",
            "--ioengine=windowsaio",
            "--direct=1",
            "--iodepth=16",
            "--numjobs=4",
            "--verify=crc32c",
            "--do_verify=1",
            "--verify_fatal=1",
            "--time_based=1",
            "--runtime=$DurationSec",
            "--group_reporting"
        )
        $proc = Start-Process -FilePath $fio -ArgumentList $fioArgs -NoNewWindow -PassThru
    } else {
        Write-Host "  fio.exe not found; running built-in 4-worker parallel WriteThrough R/W verifier ($DurationSec s) while toggling modes live ..."
        $workerJobs = @()
        for ($wId = 0; $wId -lt 4; $wId++) {
            $workerJobs += Start-Job -ArgumentList $TargetDir, $DurationSec, $wId -ScriptBlock {
                param($dir, $secs, $id)
                $ErrorActionPreference = "Stop"
                $deadline = (Get-Date).AddSeconds($secs)
                $path = Join-Path $dir "mt_torture_$id.bin"
                $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
                $wbuf = New-Object byte[] (128KB)
                $rbuf = New-Object byte[] (128KB)
                $sha = [System.Security.Cryptography.SHA256]::Create()
                while ((Get-Date) -lt $deadline) {
                    $rng.GetBytes($wbuf)
                    $expect = [BitConverter]::ToString($sha.ComputeHash($wbuf))
                    $fs = New-Object System.IO.FileStream($path, [System.IO.FileMode]::Create, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None, 4096, [System.IO.FileOptions]::WriteThrough)
                    try {
                        $fs.Write($wbuf, 0, $wbuf.Length)
                        $fs.Flush($true)
                        $fs.Position = 0
                        $read = 0
                        while ($read -lt $rbuf.Length) {
                            $n = $fs.Read($rbuf, $read, $rbuf.Length - $read)
                            if ($n -le 0) { throw "Unexpected EOF on $path" }
                            $read += $n
                        }
                    } finally {
                        $fs.Dispose()
                    }
                    $actual = [BitConverter]::ToString($sha.ComputeHash($rbuf))
                    if ($actual -ne $expect) {
                        throw "LIVE-TOGGLE CORRUPTION on worker ${id}: expected $expect got $actual"
                    }
                }
            }
        }
    }

    # Toggle modes live while concurrent I/O is hammering the volume!
    $modes = @("writethrough", "passthrough", "writeback", "writethrough", "writeback")
    foreach ($m in $modes) {
        Start-Sleep -Seconds ([Math]::Max(2, [int]($DurationSec / ($modes.Count + 1))))
        Write-Host "    [Live Toggle] Switching instance #$InstanceId -> $m"
        & $ctlExe set-mode --id $InstanceId --mode $m
        if ($LASTEXITCODE -ne 0) { throw "winblockcachectl set-mode $m failed with exit code $LASTEXITCODE" }
    }

    if ($fio) {
        $proc.WaitForExit()
        if ($proc.ExitCode -ne 0) {
            throw "FAIL: fio --verify=crc32c exited with code $($proc.ExitCode) (data verification failure or I/O error)!"
        }
        Write-Host "  PASS: fio --verify=crc32c verified zero data corruption across live mode switches!"
    } else {
        Wait-Job $workerJobs | Out-Null
        foreach ($j in $workerJobs) {
            Receive-Job $j -ErrorAction Stop | Out-Null
            Remove-Job $j -Force
        }
        Write-Host "  PASS: 4-worker parallel verifier confirmed zero data corruption across live mode switches!"
    }
}

if ($Phase -eq "Install") {
    Write-Host "[1/4] Creating test code-signing certificate ..."
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject "CN=WinBlockCache Test Driver Cert" `
        -CertStoreLocation "Cert:\LocalMachine\My" `
        -NotAfter (Get-Date).AddYears(2)

    $cerFile = Join-Path $env:TEMP "winblockcache-test.cer"
    Export-Certificate -Cert $cert -FilePath $cerFile -Force | Out-Null
    Import-Certificate -FilePath $cerFile -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $cerFile -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

    Write-Host "[2/4] Signing winblockcache.sys and winblockcache.cat ..."
    $sig1 = Set-AuthenticodeSignature -FilePath $sysPath -Certificate $cert -HashAlgorithm SHA256
    if ($sig1.Status -ne "Valid") { throw "Failed to sign $sysPath ($($sig1.Status))" }
    if (Test-Path $catPath) {
        $sig2 = Set-AuthenticodeSignature -FilePath $catPath -Certificate $cert -HashAlgorithm SHA256
        if ($sig2.Status -ne "Valid") { throw "Failed to sign $catPath ($($sig2.Status))" }
    }

    Write-Host "[3/4] Installing Volume Upper Filter driver via pnputil ..."
    pnputil /add-driver $infPath /install
    if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) {
        throw "pnputil failed with exit code $LASTEXITCODE"
    }

    Write-Host "[4/4] Enabling Driver Verifier on winblockcache.sys ..."
    verifier /standard /driver winblockcache.sys

    Write-Host "Install complete. Reboot VM before running -Phase Verify."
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

    $origPart = Get-Partition -DiskNumber $OriginDiskNumber -ErrorAction SilentlyContinue | Where-Object { $_.Type -eq "Basic" } | Select-Object -First 1
    if (-not $origPart) {
        $origPart = New-Partition -DiskNumber $OriginDiskNumber -UseMaximumSize -DriveLetter $OriginDriveLetter
        Format-Volume -DriveLetter $OriginDriveLetter -FileSystem NTFS -NewFileSystemLabel "WBC_ORIGIN" -Confirm:$false | Out-Null
    }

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
    @{ cacheDev = $cacheDev; metaDev = $metaDev; drive = $OriginDriveLetter } | ConvertTo-Json | Set-Content $stateFile

    Write-Host "[2/6] Listing filtered volumes ..."
    & $ctlExe list
    if ($LASTEXITCODE -ne 0) { throw "winblockcachectl list failed (driver not loaded?)" }

    Write-Host "[3/6] Verifying boot/paging volume C: is protected (attach must fail) ..."
    $p = Start-Process -FilePath $ctlExe -ArgumentList "create --origin C: --cache $cacheDev --meta $metaDev --mode writethrough --format" -NoNewWindow -Wait -PassThru
    if ($p.ExitCode -eq 0) {
        throw "FAIL: Driver allowed attaching cache to protected boot/paging volume C:!"
    }
    Write-Host "  PASS: C: was rejected as protected."

    Write-Host "[4/6] Live-attaching WRITEBACK cache to ${OriginDriveLetter}: (--persist --format) ..."
    & $ctlExe create --origin "${OriginDriveLetter}:" --cache $cacheDev --meta $metaDev --block-size 64 --mode writeback --format --persist
    if ($LASTEXITCODE -ne 0) { throw "winblockcachectl create failed" }

    $listOut = & $ctlExe list
    $match = ($listOut | Select-String -Pattern '#(\d+)\s+writeback').Matches | Select-Object -First 1
    if (-not $match) { throw "Could not locate active writeback instance ID in list output." }
    $instId = $match.Groups[1].Value
    Write-Host "  Active instance ID: #$instId"

    Write-Host "[5/6] Writing NTFS checksummed blobs & running concurrent live-toggle torture ..."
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
    $hashes | ConvertTo-Json | Set-Content $hashFile

    Invoke-ConcurrentIoTorture -TargetDir $testDir -InstanceId $instId -DurationSec $TortureSeconds

    & $ctlExe status --id $instId
    & $ctlExe flush --id $instId
    if ($LASTEXITCODE -ne 0) { throw "winblockcachectl flush failed" }

    Write-Host "[6/6] Live-detaching cache and verifying every file SHA-256 directly from Origin ..."
    & $ctlExe destroy --id $instId
    if ($LASTEXITCODE -ne 0) { throw "winblockcachectl destroy failed" }

    foreach ($kv in $hashes.GetEnumerator()) {
        $actual = (Get-FileHash $kv.Key -Algorithm SHA256).Hash
        if ($actual -ne $kv.Value) {
            throw "DATA CORRUPTION DETECTED on $($kv.Key): expected $($kv.Value), got $actual"
        }
    }
    Write-Host "  PASS: All 16 NTFS files (8 MiB) matched SHA-256 byte-for-byte after live writeback detach!"
    exit 0
}

if ($Phase -eq "StageCrashTest") {
    $st = Get-Content $stateFile | ConvertFrom-Json
    $drive = $st.drive
    Write-Host "[CrashTest] Re-attaching persistent WRITEBACK cache on ${drive}: and writing dirty files ..."
    & $ctlExe create --origin "${drive}:" --cache $st.cacheDev --meta $st.metaDev --block-size 64 --mode writeback --persist
    if ($LASTEXITCODE -ne 0) { throw "Failed to re-attach writeback cache for crash test" }

    $testDir = "${drive}:\wbc_crash_test"
    New-Item -ItemType Directory -Force -Path $testDir | Out-Null
    $hashes = @{}
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    for ($i = 0; $i -lt 8; $i++) {
        $buf = New-Object byte[] (512KB)
        $rng.GetBytes($buf)
        $path = Join-Path $testDir "crash_blob_$i.bin"
        $fs = New-Object System.IO.FileStream($path, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None, 4096, [System.IO.FileOptions]::WriteThrough)
        try {
            $fs.Write($buf, 0, $buf.Length)
            $fs.Flush($true)
        } finally {
            $fs.Dispose()
        }
        $hashes[$path] = (Get-FileHash $path -Algorithm SHA256).Hash
    }
    $hashes | ConvertTo-Json | Set-Content $hashFile

    # Flush OS volume buffers (triggers IRP_MJ_FLUSH_BUFFERS -> commits metadata barrier, leaving dirty blocks in cache!)
    Write-VolumeCache -DriveLetter $drive
    & $ctlExe status
    Write-Host "[CrashTest] Staged 8 dirty WriteThrough files (4 MiB). Ready for hard power cut (Stop-VM -TurnOff)!"
    exit 0
}

if ($Phase -eq "VerifyPostReboot") {
    Write-Host "[PostReboot] Verifying boot-time Registry GUID auto-reattach & crash recovery ..."
    $statusOut = & $ctlExe status
    $statusOut | Write-Host
    if ($LASTEXITCODE -ne 0) { throw "winblockcachectl status failed post-reboot" }

    if (-not ($statusOut -match "ACTIVE")) {
        throw "FAIL: Expected persistent writeback cache to auto-reattach as ACTIVE on boot!"
    }

    $saved = Get-Content $hashFile | ConvertFrom-Json
    foreach ($prop in $saved.PSObject.Properties) {
        if (-not (Test-Path $prop.Name)) {
            throw "POST-CRASH MISSING FILE: $($prop.Name)"
        }
        $actual = (Get-FileHash $prop.Name -Algorithm SHA256).Hash
        if ($actual -ne $prop.Value) {
            throw "POST-CRASH CORRUPTION on $($prop.Name): expected $($prop.Value), got $actual"
        }
    }
    Write-Host "PASS: Volume auto-reattached on boot and all post-crash SHA-256 hashes verified intact!"
    exit 0
}
