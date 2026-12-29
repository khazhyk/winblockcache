# winblockcache

A Windows implementation of Linux's `dm-cache` block-level hybrid storage caching architecture, pairing a fast NVMe/SSD cache device and a dedicated crash-safe metadata device in front of a slower origin volume (HDD / SAN).

## Features

- **Windows KMDF Storage Volume Upper Filter Driver (`driver/winblockcache.sys`)**
  - Transparent zero-overhead pass-through (`WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET`) for unbound volumes.
  - Dynamic runtime binding/detaching via control device `\\.\WinBlockCacheCtl` (`SDDL_DEVOBJ_SYS_ALL_ADM_ALL`).
  - IRQL-safe I/O dispatch: executes at `PASSIVE_LEVEL` directly or defers elevated-IRQL (`DISPATCH_LEVEL`) requests via `WDFWORKITEM`.
  - Handles `IRP_MJ_READ`, `IRP_MJ_WRITE`, `IRP_MJ_FLUSH_BUFFERS`, and TRIM (`IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES` / `DeviceDsmAction_Trim`).
  - Per-volume background writeback & metadata checkpoint system thread.
- **OS-Independent Core Engine (`core/`)**
  - **Caching Modes**: `writethrough`, `writeback`, and `passthrough` with dynamic live switching (leaving `writeback` automatically flushes dirty blocks first).
  - **SMQ (Stochastic Multi-Queue) Policy**: 64-level Clean, Dirty, and Shadow (ghost) multi-queues, 16-level spatial Hotspot queue, 8-stream sequential scan filter, anti-thrash promotion hysteresis, and O(1) rotating aging — zero heap allocations on the hot I/O path.
  - **Cleaner Policy**: Halts promotions and yields coldest dirty blocks for ordered writeback draining.
  - **Crash-Safe Dual-Bank Metadata**: 4096-byte page-aligned dual superblock slots + double-buffered mapping/hint banks protected by Castagnoli CRC32C (`0x82F63B78`), supporting automatic torn-write fallback and dirty-block recovery after BSOD or power loss.
- **Management CLI (`cli/winblockcachectl.exe`) & Portable Simulator (`tools/winblockcache_sim`)**
  - `winblockcachectl` resolves Windows drive letters (`D:`) to NT paths (`\Device\HarddiskVolumeX`) and manages live cache instances.
  - `winblockcache_sim` and `test_winblockcache` compile and run on Linux and Windows for verification and workload simulation.

## Repository Layout

```text
winblockcache/
├── include/
│   ├── dmcache_types.h      # Portable types, modes, policies, stats
│   ├── dmcache_pal.h        # Kernel/user Platform Abstraction Layer
│   ├── dmcache_ioctl.h      # Shared Windows IOCTL ABI contract
│   ├── dmc_metadata.h       # Dual-bank crash-safe metadata API
│   ├── dmc_smq.h            # SMQ & Cleaner policy API
│   └── dmc_engine.h         # Core block caching engine API
├── core/
│   ├── dmc_crc32c.c         # Standalone Castagnoli CRC32C
│   ├── dmc_metadata.c       # Dual-superblock / dual-bank metadata
│   ├── dmc_smq.c            # Stochastic Multi-Queue & Cleaner policy
│   └── dmc_engine.c         # Writethrough/writeback/passthrough I/O engine
├── driver/
│   ├── driver.h / driver.c  # DriverEntry, Volume Filter PnP, Control IOCTLs
│   ├── device.c             # WDFIOTARGET binding, detach draining
│   ├── io_queue.c           # Read/Write/Flush/TRIM queues & BG writeback thread
│   ├── pal_wdk.c            # Kernel PAL (ExAllocatePool2, KMUTEX, WDFIOTARGET)
│   ├── winblockcache.inf     # Volume Class UpperFilter installer INF
│   └── winblockcache.vcxproj # Visual Studio + WDK 10/11 KMDF project
├── cli/
│   ├── winblockcachectl.c         # Windows user-mode management CLI
│   └── winblockcachectl.vcxproj   # Visual Studio project
├── tools/
│   ├── pal_user.c           # POSIX / Win32 user-mode PAL
│   └── winblockcache_sim.c        # Portable workload simulator & benchmark
├── tests/
│   └── test_winblockcache.c       # Unit, SMQ, crash-recovery & oracle stress tests
├── docs/
│   └── ARCHITECTURE.md      # Deep dive into metadata format, SMQ, and WDF stack
├── CMakeLists.txt           # Cross-platform core, test & simulator build
└── winblockcache.sln         # Visual Studio solution (driver + CLI)
```

## Building & Running Tests (Linux or Windows Host)

```bash
cmake -S . -B build -DDMC_ENABLE_SANITIZERS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure

# Run the workload simulator (writeback vs writethrough)
./build/winblockcache_sim --mode writeback --ops 10000
./build/winblockcache_sim --mode writethrough --ops 10000
```

## Building & Deploying the Windows Kernel Driver

> **Important:** Kernel storage filter drivers can cause BSODs or data loss if misconfigured. Always test inside a dedicated Windows VM (Hyper-V / VMware / QEMU) with WinDbg kernel debugging attached and Driver Verifier enabled before touching real disks.

### Prerequisites (Windows Build Machine)
1. **Visual Studio 2022** with *Desktop development with C++*
2. **Windows SDK** and matching **Windows Driver Kit (WDK 10/11)** (KMDF 1.31+)

### Build
Open `winblockcache.sln` in Visual Studio (or run from a WDK Developer Command Prompt):
```cmd
msbuild winblockcache.sln /p:Configuration=Release /p:Platform=x64
```
This produces `x64\Release\winblockcache.sys`, `winblockcache.inf`, and `x64\Release\winblockcachectl.exe`.

### Test-Signing & Installation (Inside Test VM)
1. Enable test-signing in an elevated Command Prompt and reboot:
   ```cmd
   bcdedit /set testsigning on
   shutdown /r /t 0
   ```
2. Install the Volume Upper Filter driver:
   ```cmd
   pnputil /add-driver winblockcache.inf /install
   ```
   *(Or right-click `winblockcache.inf` -> Install, then reboot so the boot-start filter attaches to volume stacks.)*
3. Verify filtered volumes and attach a cache (using two unformatted raw SSD partitions for cache & metadata):
   ```cmd
   winblockcachectl list
   winblockcachectl create --origin D: --cache \Device\Harddisk1\Partition1 --meta \Device\Harddisk1\Partition2 --block-size 64 --mode writeback --format
   winblockcachectl status
   ```
4. Live management:
   ```cmd
   winblockcachectl flush --id 1
   winblockcachectl set-policy --id 1 --policy cleaner
   winblockcachectl set-mode --id 1 --mode writethrough
   winblockcachectl destroy --id 1
   ```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for full details on the on-disk metadata format, SMQ internals, and Windows I/O stack integration.
