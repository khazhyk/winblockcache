# winblockcache

A Windows-native KMDF block-level hybrid storage cache (`dm-cache` architecture for Windows), pairing a fast NVMe/SSD cache partition and a dedicated crash-safe metadata partition in front of a slower origin volume (HDD / SAN).

## Features

- **Windows KMDF Storage Volume Upper Filter Driver (`driver/winblockcache.sys`)**
  - **Coherent Live Attach & Detach**: 3-state `EX_RUNDOWN_REF` I/O gate (`PASSTHROUGH` ↔ `TRANSITIONING` ↔ `ACTIVE`). Live attach quiesces in-flight pass-through writes before activating caching; live detach flushes all dirty writeback blocks *while still intercepting I/O* before returning the volume to transparent pass-through.
  - **Boot-Time Auto-Reattach & Stable Volume Identity**: Identifies origin volumes by reboot-stable `IOCTL_MOUNTDEV_QUERY_UNIQUE_ID` (GPT partition GUID / MBR signature+offset), persists bindings under `HKLM\SYSTEM\CurrentControlSet\Services\WinBlockCache\Parameters\Bindings`, and auto-reattaches during `EvtDeviceSelfManagedIoInit` **before NTFS mounts**. If a persistent `writeback` cache is missing at boot, origin mount is blocked (`STATUS_DEVICE_NOT_READY`) to prevent stale-disk corruption.
  - **Boot / Paging / Hibernation Volume Protection**: Handles `EvtDeviceUsageNotificationEx` (`WdfSpecialFilePaging`, `Hibernation`, `Dump`, `Boot`) and refuses caching volumes hosting paging or system crashdump files.
  - **IRQL-Safe Storage Stack Integration**: Handles `IRP_MJ_READ`, `IRP_MJ_WRITE`, `IRP_MJ_FLUSH_BUFFERS`, and TRIM (`IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES`), executing inline at `PASSIVE_LEVEL` or deferring `DISPATCH_LEVEL` requests to a `WDFWORKITEM`.
  - **Management Control Device**: Privileged `\\.\WinBlockCacheCtl` (`SDDL_DEVOBJ_SYS_ALL_ADM_ALL`, ABI v2).
- **Core Block Caching Engine (`core/`)**
  - **Modes**: `writethrough`, `writeback`, and `passthrough` with live switching (leaving `writeback` flushes all dirty blocks atomically).
  - **SMQ & Cleaner Policies**: Preallocated O(1) 64-level Clean, Dirty, and Shadow multi-queues, 16-level spatial Hotspot queue, 8-stream sequential scan filter, anti-thrash promotion hysteresis, rotating aging, and Cleaner drain mode.
  - **Crash-Safe Dual-Bank Metadata**: 4096-byte page-aligned dual superblock slots + double-buffered mapping/hint banks protected by Castagnoli CRC32C (`0x82F63B78`) with automatic torn-write and bank-corruption fallback.
- **Management CLI (`cli/winblockcachectl.exe`) & Test Harness (`tests/`, `scripts/`)**
  - `winblockcachectl` resolves drive letters (`D:`) and `\\?\Volume{...}` GUID paths, flushes filesystem buffers, and controls live cache bindings.
  - `scripts/setup-test-vm.ps1` and `scripts/run-driver-tests.ps1` automate Hyper-V test-VM provisioning, test signing, Driver Verifier, live toggle SHA-256 checks, and post-reboot recovery verification.

## Repository Layout

```text
winblockcache/
├── include/
│   ├── dmcache_types.h         # Windows kernel & Win32 types, modes, policies, stats
│   ├── dmcache_pal.h           # Kernel/user Platform Abstraction Layer
│   ├── dmcache_ioctl.h         # Shared Windows IOCTL ABI v2 contract
│   ├── dmc_metadata.h          # Dual-bank crash-safe metadata API
│   ├── dmc_smq.h               # SMQ & Cleaner policy API
│   └── dmc_engine.h            # Core block caching engine API
├── core/
│   ├── dmc_crc32c.c            # Standalone Castagnoli CRC32C
│   ├── dmc_metadata.c          # Dual-superblock / dual-bank metadata
│   ├── dmc_smq.c               # Stochastic Multi-Queue & Cleaner policy
│   └── dmc_engine.c            # Writethrough/writeback/passthrough I/O engine
├── driver/
│   ├── driver.h / driver.c     # DriverEntry, Volume Filter PnP, Paging guard, Control IOCTLs
│   ├── registry.c              # Persistent WdfRegistry binding store
│   ├── device.c                # Volume GUID ID, coherent attach/detach, boot auto-reattach
│   ├── io_queue.c              # 3-state EX_RUNDOWN_REF I/O router, TRIM/Flush, BG thread
│   ├── pal_wdk.c               # Kernel PAL (ExAllocatePool2, KMUTEX, WDFIOTARGET)
│   ├── winblockcache.inf       # Volume Class UpperFilter installer INF
│   └── winblockcache.vcxproj   # Visual Studio + WDK KMDF project
├── cli/
│   ├── winblockcachectl.c      # Windows management CLI
│   └── winblockcachectl.vcxproj
├── tools/
│   ├── pal_user.c              # Win32 user-mode PAL
│   └── winblockcache_sim.c     # Windows workload simulator & benchmark
├── tests/
│   └── test_winblockcache.c    # Unit, SMQ, crash-recovery, oracle & Win32 concurrency tests
├── scripts/
│   ├── setup-test-vm.ps1       # Hyper-V test-VM creator (3 VHDX test disks)
│   └── run-driver-tests.ps1    # Guest VM test-sign, Driver Verifier & live-toggle validator
├── docs/
│   └── ARCHITECTURE.md         # Deep dive into I/O gate, metadata format, SMQ & boot safety
├── CMakeLists.txt              # Windows MSVC user-mode tests, simulator & CLI build
├── Directory.Build.props       # WDK & Windows SDK NuGet integration
├── packages.config             # Microsoft WDK/SDK NuGet package pins
└── winblockcache.sln           # Visual Studio solution (driver + CLI)
```

## Building on Windows

### Prerequisites
- Visual Studio 2022 / 2026 with **Desktop development with C++** and **Windows Driver Kit (WDK)** (or restore the WDK NuGet packages with `nuget restore .\packages.config -PackagesDirectory .\packages\`).

### Build KMDF Driver & CLI
```powershell
nuget restore .\packages.config -PackagesDirectory .\packages\
msbuild winblockcache.sln /p:Configuration=Release /p:Platform=x64 /p:PreferredToolArchitecture=x64 /p:SignMode=Off /m
```
Outputs `x64\Release\winblockcache\winblockcache.sys`, `winblockcache.inf`, `winblockcache.cat`, and `x64\Release\winblockcachectl.exe`.

### Build & Run Core Tests (MSVC / CMake)
```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --verbose
.\build\Release\winblockcache_sim.exe --mode writeback --ops 10000
```

## Testing the Kernel Driver in a Hyper-V VM

> **Caution:** Never install an unsigned/test-signed storage filter driver directly on a machine with important data. Always validate inside a dedicated Windows VM with Driver Verifier and WinDbg attached.

### One-Time VM Setup
1. Create a 3-disk Gen2 test VM on your Windows host:
   ```powershell
   .\scripts\setup-test-vm.ps1 -VmName "WinBlockCacheTest" -IsoPath "C:\ISOs\Win11.iso"
   ```
2. Install Windows onto Disk 0, enable test signing (`bcdedit /set testsigning on`), optionally install `fio` (`winget install fio`), reboot, and take a golden checkpoint:
   ```powershell
   Checkpoint-VM -Name "WinBlockCacheTest" -SnapshotName "CleanBase"
   ```

### Fully Automated End-to-End Run (Single Host Command)
Run [run-hyperv-e2e.ps1](scripts/run-hyperv-e2e.ps1) from an elevated PowerShell prompt on the Hyper-V host (uses PowerShell Direct — no guest networking required):
```powershell
$cred = Get-Credential -UserName "Administrator" -Message "Guest VM credentials"
.\scripts\run-hyperv-e2e.ps1 `
    -VmName "WinBlockCacheTest" `
    -ArtifactDir ".\x64\Release\winblockcache" `
    -CtlExe ".\x64\Release\winblockcachectl.exe" `
    -GuestCredential $cred
```

The orchestrator automatically reverts to `CleanBase`, copies the driver & CLI into the guest, test-signs and installs `winblockcache.inf`, enables **Driver Verifier**, reboots, verifies `C:` boot/paging protection, runs concurrent **`fio --verify=crc32c`** (or built-in 4-worker parallel verifier) while live-toggling `writeback`/`writethrough`/`passthrough`, verifies SHA-256 after live detach, performs a **hard power cut (`Stop-VM -TurnOff`)** with dirty writeback data, verifies boot-time Registry GUID auto-reattach & crash recovery, and automatically extracts minidumps (`cdb !analyze -v`) if any bugcheck occurs.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for architectural details and current engineering trade-offs.
