# winblockcache Architecture

## 1. Windows Storage Stack Placement

`winblockcache.sys` installs as a **Universal KMDF Volume Class Upper Filter Driver** (`ClassGuid = {71A27CDD-812A-11D0-BEC7-08002BE2092F}`, `StartType = SERVICE_BOOT_START`):

```text
  +----------------------------------------------------------+
  |  NTFS / ReFS / ExFAT / Raw Volume Consumers              |
  +----------------------------+-----------------------------+
                               | IRP_MJ_READ / WRITE / FLUSH / TRIM
                               v
  +----------------------------------------------------------+
  |  winblockcache.sys (KMDF Volume Upper Filter)            |
  |   - 3-State EX_RUNDOWN_REF I/O Gate                      |
  |   - Special-File Guard (Blocks Boot/Paging/Hiber/Dump)   |
  |   - Registry Binding Store + Boot Auto-Reattach          |
  |   - Control Device: \\.\WinBlockCacheCtl (ABI v2)        |
  +--------+---------------------------+----------+----------+
           | Local WDFIOTARGET         | Remote   | Remote
           | (Origin Volume)           | Target   | Target
           v                           v          v
  +-----------------+         +------------+  +------------+
  | Origin Volume   |         | Fast SSD   |  | Fast SSD   |
  | (HDD / Backing) |         | Cache Part |  | Meta Part  |
  +-----------------+         +------------+  +------------+
```

---

## 2. Coherent Live Attach & Detach (`EX_RUNDOWN_REF` Gate)

Every intercepted volume maintains a 3-state I/O gate (`IoState`) paired with two `EX_RUNDOWN_REF` rundown counters (`PassThroughRundown`, `ActiveRundown`) and a notification event (`TransitionDoneEvent`):

- **`DMC_IO_PASSTHROUGH`**: Acquires `PassThroughRundown`, forwards requests to the lower volume stack with a lightweight completion callback (`dmc_passthrough_completion`), and releases `PassThroughRundown` on completion.
- **`DMC_IO_ACTIVE`**: Acquires `ActiveRundown` and dispatches Read/Write/Flush/TRIM into `dmc_engine` (inline at `PASSIVE_LEVEL`, or deferred via `WDFWORKITEM` if arriving at `DISPATCH_LEVEL`).
- **`DMC_IO_TRANSITIONING`**: Held briefly during the final handoff of attach or detach. Incoming requests pause on `TransitionDoneEvent` (via `WDFWORKITEM` if elevated IRQL) and re-evaluate `IoState` once the transition completes — no request fails and no request bypasses dirty cache state.

### Live Attach Sequence (`DmcAttachCacheToFilter`)
1. Rejects protected volumes (`SpecialFileCount > 0`).
2. Opens remote cache and metadata partitions exclusively (`ShareAccess = 0`) and initializes/recovers `dmc_engine` while the volume remains online in `PASSTHROUGH`.
3. Enters `DMC_IO_TRANSITIONING`, drains every in-flight pass-through I/O (`ExWaitForRundownProtectionRelease(&PassThroughRundown)`), and flushes the origin volume.
4. Starts the background writeback thread, optionally writes the persistent binding to the Registry, re-arms `ActiveRundown`, flips `IoState = DMC_IO_ACTIVE`, and signals `TransitionDoneEvent`.

### Writeback-Safe Live Detach Sequence (`DmcDetachCacheFromFilter`)
1. Stops the background writeback thread while `IoState` is **still `DMC_IO_ACTIVE`**.
2. Unless `DMC_DESTROY_FLAG_FORCE` is set, calls `dmc_engine_set_mode(Engine, DMC_MODE_PASSTHROUGH)` while **still `DMC_IO_ACTIVE`**. This flushes all dirty blocks to origin atomically while every concurrent read/write continues seeing coherent data through `dmc_engine`.
3. Enters `DMC_IO_TRANSITIONING` and drains all in-flight cached I/O (`ExWaitForRundownProtectionRelease(&ActiveRundown)`).
4. Tears down `dmc_engine` with `CLEAN_SHUTDOWN`, closes remote targets, removes the registry binding (unless `DMC_DESTROY_FLAG_KEEP_BINDING` is set, such as during system shutdown), re-arms `PassThroughRundown`, flips `IoState = DMC_IO_PASSTHROUGH`, and signals `TransitionDoneEvent`.

---

## 3. Boot-Time Auto-Reattach & Special-File Protection

- **Reboot-Stable Volume Identity**: On `EvtDeviceSelfManagedIoInit` (which runs during PnP Start **before NTFS mounts the volume**), `DmcQueryVolumeUniqueId` queries `IOCTL_MOUNTDEV_QUERY_UNIQUE_ID` and encodes the GPT partition GUID / MBR unique ID as `VOL_<HEX>`.
- **Registry Bindings**: Persistent bindings live under `HKLM\SYSTEM\CurrentControlSet\Services\WinBlockCache\Parameters\Bindings\<VolumeUniqueId>` via Universal KMDF `WdfRegistry*` APIs.
- **Fail-Closed Writeback Safety**: If a persisted `WRITEBACK` binding fails to auto-attach at boot (e.g., the cache SSD is unplugged or corrupt), `DmcTryAutoAttachOnBoot` returns `STATUS_DEVICE_NOT_READY`, preventing NTFS from mounting a stale origin volume. Persisted `WRITETHROUGH`/`PASSTHROUGH` bindings safely fall back to pass-through with a warning.
- **Boot / Paging / Hibernation / Crashdump Guard**: `EvtDeviceUsageNotificationEx` tracks `WdfSpecialFilePaging`, `WdfSpecialFileHibernation`, `WdfSpecialFileDump`, and `WdfSpecialFileBoot`. Attaching a cache to a protected volume is refused (`STATUS_NOT_SUPPORTED`), and placing a special file onto an actively cached volume is denied (`STATUS_ACCESS_DENIED`).

---

## 4. Crash-Safe Dual-Bank On-Disk Metadata

All metadata I/O is 4096-byte page-aligned for raw unbuffered disk compatibility on both 512e and 4Kn drives:

```text
Offset 0x0000 : [ Superblock Slot A (4096 B, CRC32C) ]  <-- odd generations
Offset 0x1000 : [ Superblock Slot B (4096 B, CRC32C) ]  <-- even generations
Offset 0x2000 : [ Bank 0: Mappings (N * 16 B, aligned) | Hints (N * 4 B, aligned) ]
Offset Bank1  : [ Bank 1: Mappings (N * 16 B, aligned) | Hints (N * 4 B, aligned) ]
```

Commits flush cache data first, write mappings + SMQ hints to the inactive bank, flush metadata, flip the superblock in the alternate slot with `generation + 1` and Castagnoli CRC32C, and flush metadata again. On recovery, `dmc_meta_open` validates both slots and falls back to the previous generation if the newest superblock or bank suffered a torn write.

---

## 5. Stochastic Multi-Queue (SMQ) & Cleaner Policy

- Preallocated pools with zero heap allocations on the hot I/O path.
- 64-level Clean, Dirty, and Shadow multi-queues with O(1) bitmask level lookup.
- 16-level spatial Hotspot queue + 8-stream sequential scan detector (`sequential_threshold`, default 16 blocks).
- Anti-thrash promotion hysteresis (`+1` level over coldest clean block, `+2` levels over coldest dirty block) and periodic O(1) rotating aging.

---

## 6. Known Limitations & Future Performance Work

- **Engine Lock Granularity**: `dmc_engine` currently serializes cached I/O per volume under a single `KMUTEX` with synchronous `WdfIoTargetSend*Synchronously` backend transfers. Replacing this with per-block locks and asynchronous WDF completion routines is the main step needed for high queue-depth NVMe throughput.
- **Real-Hardware / VM Validation**: CI verifies compilation, `InfVerif`, `ApiValidator`, `Inf2Cat`, and user-mode unit/concurrency/oracle tests on Windows, but real kernel runtime verification requires running `scripts/run-driver-tests.ps1` with Driver Verifier inside a test-signed Windows VM.
