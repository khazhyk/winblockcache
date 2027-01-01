<#
.SYNOPSIS
    Automated host-side Hyper-V E2E test orchestrator for winblockcache.sys.

.DESCRIPTION
    Drives a full, zero-touch kernel driver validation cycle over Hyper-V PowerShell
    Direct (no guest networking required):
      1. Reverts VM to golden snapshot ("CleanBase") and boots.
      2. Copies winblockcache.sys/.inf/.cat, winblockcachectl.exe, and guest test
         scripts into the guest over PowerShell Direct.
      3. Test-signs, installs the Volume Upper Filter, enables Driver Verifier, and
         reboots into the live kernel driver.
      4. Runs live attach, boot/paging protection check, concurrent fio --verify=crc32c
         (or built-in parallel .NET verifier) torture while toggling writeback/writethrough/
         passthrough, live detach, and origin SHA-256 verification.
      5. Stages dirty writeback files and executes a HARD POWER CUT (Stop-VM -TurnOff),
         boots back up, and verifies boot-time Registry GUID auto-reattach & crash recovery.
      6. On any failure or BSOD, automatically pulls C:\Windows\Minidump\*.dmp and
         System Event Logs back to the host and runs cdb.exe !analyze -v if available.

.EXAMPLE
    $cred = Get-Credential -UserName "Administrator" -Message "Guest VM credentials"
    .\scripts\run-hyperv-e2e.ps1 -VmName "WinBlockCacheTest" -ArtifactDir ".\x64\Release\winblockcache" -CtlExe ".\x64\Release\winblockcachectl.exe" -GuestCredential $cred
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$VmName,

    [Parameter(Mandatory = $true)]
    [string]$ArtifactDir,

    [string]$CtlExe = "",

    [Parameter(Mandatory = $true)]
    [PSCredential]$GuestCredential,

    [string]$SnapshotName = "CleanBase",
    [string]$ResultsDir = ".\e2e-results",
    [int]$BootTimeoutSec = 180,
    [switch]$SkipPowerLossTest,
    [switch]$RestoreSnapshotOnExit
)

$ErrorActionPreference = "Stop"

$scriptRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$guestTestScript = Join-Path $scriptRoot "run-driver-tests.ps1"

if (-not (Test-Path $ArtifactDir)) { throw "ArtifactDir not found: $ArtifactDir" }
if (-not (Test-Path $guestTestScript)) { throw "Missing guest script: $guestTestScript" }

if ([string]::IsNullOrWhiteSpace($CtlExe)) {
    $candidate1 = Join-Path $ArtifactDir "winblockcachectl.exe"
    $candidate2 = Join-Path (Split-Path -Parent $ArtifactDir) "winblockcachectl.exe"
    if (Test-Path $candidate1) { $CtlExe = $candidate1 }
    elseif (Test-Path $candidate2) { $CtlExe = $candidate2 }
    else { throw "winblockcachectl.exe not found; pass -CtlExe explicitly." }
}

New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null
$timestamp = Get-Date -Format "yyyyMMdd-HHmmss"
$runDir = Join-Path $ResultsDir "run-$timestamp"
New-Item -ItemType Directory -Force -Path $runDir | Out-Null

function Wait-GuestSession {
    param([int]$TimeoutSec = $BootTimeoutSec)

    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    while ((Get-Date) -lt $deadline) {
        try {
            $sess = New-PSSession -VMName $VmName -Credential $GuestCredential -ErrorAction Stop
            $ok = Invoke-Command -Session $sess -ScriptBlock { $true } -ErrorAction Stop
            if ($ok) { return $sess }
            Remove-PSSession $sess -ErrorAction SilentlyContinue
        } catch {
            Start-Sleep -Seconds 3
        }
    }
    throw "Timed out after ${TimeoutSec}s waiting for PowerShell Direct session on VM '$VmName' (check VM console for BSOD/boot failure)."
}

function Collect-GuestDiagnostics {
    param([System.Management.Automation.Runspaces.PSSession]$Session)

    Write-Host "[Diag] Collecting guest Event Logs, Driver Verifier status & minidumps into $runDir ..."
    try {
        $diagText = Invoke-Command -Session $Session -ScriptBlock {
            $out = @()
            $out += "=== BugCheck / Kernel / WinBlockCache System Events (last 50) ==="
            $out += (Get-WinEvent -FilterHashtable @{ LogName = 'System'; Level = 1,2,3 } -MaxEvents 50 -ErrorAction SilentlyContinue |
                     Format-Table TimeCreated, Id, ProviderName, Message -AutoSize -Wrap | Out-String)
            $out += "=== Driver Verifier Query ==="
            $out += (& verifier /querysettings 2>&1 | Out-String)
            $out += "=== Minidumps ==="
            $out += (Get-ChildItem "C:\Windows\Minidump" -ErrorAction SilentlyContinue | Out-String)
            return ($out -join "`n")
        }
        $diagText | Set-Content (Join-Path $runDir "guest-diagnostics.txt")

        # Pull any minidumps created by a BSOD
        $dumps = Invoke-Command -Session $Session -ScriptBlock {
            Get-ChildItem "C:\Windows\Minidump\*.dmp" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName
        }
        foreach ($d in $dumps) {
            $leaf = Split-Path -Leaf $d
            $dest = Join-Path $runDir $leaf
            Copy-Item -FromSession $Session -Path $d -Destination $dest -Force
            Write-Warning "Collected kernel crash dump: $dest"

            $cdb = Get-Command "cdb.exe" -ErrorAction SilentlyContinue
            if ($cdb) {
                $analyzeOut = & $cdb.Source -z $dest -c "!analyze -v; q" 2>&1
                $analyzeOut | Set-Content (Join-Path $runDir "$leaf.analyze.txt")
                Write-Warning "Saved WinDbg !analyze -v output to $dest.analyze.txt"
            }
        }

        $bugchecks = Invoke-Command -Session $Session -ScriptBlock {
            (Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 1001 } -MaxEvents 5 -ErrorAction SilentlyContinue |
             Where-Object { $_.ProviderName -match 'BugCheck|WER' }).Count
        }
        return [int]$bugchecks
    } catch {
        Write-Warning "Diagnostics collection encountered an error: $_"
        return 0
    }
}

$session = $null
$passed = $false

try {
    Write-Host "================================================================="
    Write-Host " winblockcache Hyper-V End-to-End Kernel Driver Validation"
    Write-Host " VM: $VmName | Snapshot: $SnapshotName | Results: $runDir"
    Write-Host "================================================================="

    # 1. Revert VM to CleanBase checkpoint
    $snap = Get-VMSnapshot -VMName $VmName -Name $SnapshotName -ErrorAction SilentlyContinue
    if (-not $snap) {
        throw "Snapshot '$SnapshotName' not found on VM '$VmName'. Create it with: Checkpoint-VM -Name '$VmName' -SnapshotName '$SnapshotName'"
    }

    Write-Host "[Phase 1/6] Reverting VM '$VmName' to snapshot '$SnapshotName' and starting ..."
    if ((Get-VM -Name $VmName).State -ne "Off") {
        Stop-VM -Name $VmName -TurnOff -Force
    }
    Restore-VMSnapshot -VMSnapshot $snap -Confirm:$false
    Start-VM -Name $VmName
    $session = Wait-GuestSession

    # 2. Stage artifacts and guest test script inside VM
    Write-Host "[Phase 2/6] Copying driver package & CLI into guest C:\wbc-test ..."
    Invoke-Command -Session $session -ScriptBlock {
        New-Item -ItemType Directory -Force -Path "C:\wbc-test" | Out-Null
    }

    $filesToCopy = @(
        (Join-Path $ArtifactDir "winblockcache.sys"),
        (Join-Path $ArtifactDir "winblockcache.inf"),
        (Join-Path $ArtifactDir "winblockcache.cat"),
        $CtlExe,
        $guestTestScript
    )
    foreach ($f in $filesToCopy) {
        if (-not (Test-Path $f)) { throw "Required artifact missing: $f" }
        Copy-Item -ToSession $session -Path $f -Destination "C:\wbc-test\" -Force
    }

    # 3. Install, test-sign, enable Driver Verifier, and reboot
    Write-Host "[Phase 3/6] Test-signing, installing winblockcache.sys, enabling Driver Verifier ..."
    Invoke-Command -Session $session -ScriptBlock {
        & "C:\wbc-test\run-driver-tests.ps1" -ArtifactDir "C:\wbc-test" -Phase Install
    }
    Remove-PSSession $session
    $session = $null

    Write-Host "[Phase 3/6] Rebooting VM so boot-start Volume Upper Filter attaches under Driver Verifier ..."
    Restart-VM -Name $VmName -Force
    Start-Sleep -Seconds 5
    $session = Wait-GuestSession

    # 4. Run live protection, attach, concurrent fio/torture + mode-toggle & detach verification
    Write-Host "[Phase 4/6] Running live attach, concurrent I/O torture, mode toggles & detach verification ..."
    Invoke-Command -Session $session -ScriptBlock {
        & "C:\wbc-test\run-driver-tests.ps1" -ArtifactDir "C:\wbc-test" -Phase Verify
    }

    # 5. True unclean power-loss test (hard Stop-VM -TurnOff with active dirty writeback cache)
    if (-not $SkipPowerLossTest) {
        Write-Host "[Phase 5/6] Staging dirty writeback data & executing HARD POWER CUT (Stop-VM -TurnOff) ..."
        Invoke-Command -Session $session -ScriptBlock {
            & "C:\wbc-test\run-driver-tests.ps1" -ArtifactDir "C:\wbc-test" -Phase StageCrashTest
        }
        Remove-PSSession $session
        $session = $null

        # Simulate sudden power loss (no graceful OS shutdown!)
        Stop-VM -Name $VmName -TurnOff -Force
        Start-Sleep -Seconds 3
        Start-VM -Name $VmName
        $session = Wait-GuestSession

        Write-Host "[Phase 5/6] Verifying boot-time Registry GUID auto-reattach & crash recovery ..."
        Invoke-Command -Session $session -ScriptBlock {
            & "C:\wbc-test\run-driver-tests.ps1" -ArtifactDir "C:\wbc-test" -Phase VerifyPostReboot
        }
    } else {
        Write-Host "[Phase 5/6] Skipped hard power-loss test (-SkipPowerLossTest)."
    }

    # 6. Verify zero BugChecks / minidumps occurred during the entire run
    Write-Host "[Phase 6/6] Checking for kernel crash dumps / Driver Verifier bugchecks ..."
    $bugcheckCount = Collect-GuestDiagnostics -Session $session
    $dumpFiles = Get-ChildItem $runDir -Filter "*.dmp" -ErrorAction SilentlyContinue
    if ($bugcheckCount -gt 0 -or $dumpFiles.Count -gt 0) {
        throw "FAIL: Detected $bugcheckCount BugCheck event(s) and $($dumpFiles.Count) minidump(s) during E2E run! See $runDir"
    }

    $passed = $true
    Write-Host ""
    Write-Host "================================================================="
    Write-Host " PASS: All winblockcache Hyper-V E2E kernel tests PASSED!"
    Write-Host " Diagnostics archived at: $runDir"
    Write-Host "================================================================="
}
catch {
    Write-Error "E2E FAILED: $_"
    if ($session) {
        [void](Collect-GuestDiagnostics -Session $session)
    } else {
        try {
            $session = Wait-GuestSession -TimeoutSec 60
            [void](Collect-GuestDiagnostics -Session $session)
        } catch {
            Write-Warning "Could not reconnect to guest to collect crash dumps (check Hyper-V console)."
        }
    }
    throw
}
finally {
    if ($session) {
        Remove-PSSession $session -ErrorAction SilentlyContinue
    }
    if ($RestoreSnapshotOnExit) {
        Write-Host "Restoring VM '$VmName' back to snapshot '$SnapshotName' ..."
        if ((Get-VM -Name $VmName).State -ne "Off") { Stop-VM -Name $VmName -TurnOff -Force }
        Restore-VMSnapshot -VMName $VmName -Name $SnapshotName -Confirm:$false
    }
}
