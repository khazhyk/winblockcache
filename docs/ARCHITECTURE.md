# winblockcache Architecture

## 1. Windows Storage Stack Placement

`winblockcache.sys` installs as a **KMDF Volume Class Upper Filter Driver** (`ClassGuid = {71A27CDD-812A-11D0-BEC7-08002BE2092F}`, `StartType = SERVICE_BOOT_START`):

```text
  +----------------------------------------------------------+
  |  NTFS / ReFS / ExFAT / Raw Volume Consumers              |
  +----------------------------+-----------------------------+
                               | IRP_MJ_READ / WRITE / FLUSH / TRIM
                               v
  +----------------------------------------------------------+
  |  winblockcache.sys (KMDF Volume Upper Filter)             |
  |   - Unbound volume: SEND_AND_FORGET (zero overhead)      |
  |   - Bound volume  : dmc_engine (PASSIVE_LEVEL / WorkItem)|
  |   - Control Dev   : \\.\WinBlockCacheCtl (winblockcachectl.exe)   |
  +--------+---------------------------+----------+----------+
           | Local WDFIOTARGET         | Remote   | Remote
           | (Origin Volume)           | Target   | Target
           v                           v          v
  +-----------------+         +------------+  +------------+
  | Origin Volume   |         | Fast SSD   |  | Fast SSD   |
  | (HDD / Backing) |         | Cache Part |  | Meta Part  |
  +-----------------+         +------------+  +------------+
```

### Why Volume Upper Filter instead of Disk Upper Filter?
- Volume objects (`\Device\HarddiskVolumeX`) present a clean, contiguous 0-based byte address space for a single partition/filesystem without mixing GPT/MBR headers or unrelated partitions on the same physical disk.
- Cache and metadata partitions live on a separate fast NVMe/SSD and are opened exclusively (`ShareAccess = 0`) via `WdfIoTargetOpen` (`WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME`), preventing Windows from accidentally mounting a filesystem over raw cache or metadata partitions.

### IRQL & Synchronization Model
- Windows storage I/O requests may arrive at `DISPATCH_LEVEL`.
- `dmc_engine` performs synchronous block I/O (`WdfIoTargetSendReadSynchronously` / `WdfIoTargetSendWriteSynchronously`) and uses `KMUTEX` locks (`PASSIVE_LEVEL`, keeping IRQL at `PASSIVE_LEVEL` unlike `FAST_MUTEX` which elevates to `APC_LEVEL`).
- When a request arrives at `PASSIVE_LEVEL`, it executes inline with zero thread handoff; when it arrives at `IRQL > PASSIVE_LEVEL`, `io_queue.c` dispatches it to a `WDFWORKITEM` which runs at `PASSIVE_LEVEL` and completes the `WDFREQUEST` asynchronously.
- Safe detach uses an atomic active flag (`CacheActive`) paired with an `InFlightIo` counter and `DrainEvent`, guaranteeing all active requests finish before `dmc_engine_destroy` runs.

---

## 2. Crash-Safe Dual-Bank On-Disk Metadata

All metadata I/O is strictly 4096-byte page-aligned so raw unbuffered disk I/O succeeds on both 512e and 4Kn drives.

```text
Offset 0x0000 : [ Superblock Slot A (4096 B, CRC32C) ]  <-- odd generations
Offset 0x1000 : [ Superblock Slot B (4096 B, CRC32C) ]  <-- even generations
Offset 0x2000 : [ Bank 0: Mappings (N * 16 B, aligned) | Hints (N * 4 B, aligned) ]
Offset Bank1  : [ Bank 1: Mappings (N * 16 B, aligned) | Hints (N * 4 B, aligned) ]
```

### Atomic Commit Protocol
1. Flush `cache_dev` (ensuring newly written cache blocks are durable).
2. Write mappings and SMQ policy hints to the **inactive bank** (`1 - active_bank`).
3. Flush `meta_dev`.
4. Write the new `dmc_disk_superblock_t` (`generation + 1`, flipped `active_bank`, `mappings_crc32c`, `hints_crc32c`, `superblock_crc32c`) to the alternate superblock slot (`(generation + 1) & 1`).
5. Flush `meta_dev`.

### Crash Recovery (`dmc_meta_open`)
1. Reads both Superblock Slot A and Slot B and verifies magic (`"WBLKCACH"`), version, geometry, and `superblock_crc32c`.
2. Orders valid superblocks by `generation` descending.
3. Loads the candidate's `active_bank` and verifies `mappings_crc32c` and `hints_crc32c`. If the newest generation suffered a torn write or bank corruption, recovery automatically falls back to the previous generation's intact superblock and bank.
4. If `DMC_SB_FLAG_CLEAN_SHUTDOWN` is absent (or fallback occurred), sets `recovered_from_crash = 1`, reconstructs in-memory SMQ clean/dirty queues from persisted mappings, and preserves all `VALID | DIRTY` blocks in writeback mode.

---

## 3. Stochastic Multi-Queue (SMQ) & Cleaner Policy

Modeled on Linux `dm-cache-policy-smq`:
- **Preallocated Pools**: All hash chains, doubly-linked MQ nodes, shadow entries, and hotspot entries are allocated once during `dmc_smq_create`. Zero heap allocations occur in the I/O path.
- **O(1) Level Selection**: Each multi-queue tracks non-empty levels via a 64-bit `non_empty_mask`, making victim selection and writeback work selection O(1).
- **Scan Resistance**:
  - An 8-stream sequential detector (`sequential_threshold`, default 16 contiguous blocks) prevents large linear backups or media scans from evicting a random hot working set.
  - A 64-level Shadow (ghost) queue tracks recently seen uncached `oblock`s, combined with a 16-level coarse Hotspot queue (16 contiguous blocks per hotspot).
  - Anti-thrash hysteresis requires a candidate's effective level to beat the coldest clean victim by `+1` level (or coldest dirty victim by `+2` levels when no clean blocks remain).
- **Aging**: Periodic O(1) rotating demotion gradually cools stale entries so newly hot workloads naturally replace old ones.
- **Cleaner Mode**: Disables all promotions and directs the background thread (`DmcBgWritebackThreadRoutine`) to drain dirty blocks from lowest level upward.

---

## 4. Caching Modes

| Mode | Read Hit | Read Miss | Write Hit | Write Miss |
| --- | --- | --- | --- | --- |
| **Writethrough** | Read cache | Read origin (+ promote if SMQ approves) | Write origin + cache (clean) | Write origin (+ promote to cache if SMQ approves) |
| **Writeback** | Read cache | Read origin (+ promote; write back dirty victim first if replacing) | Write cache only (mark `DIRTY`) | If SMQ promotes: full-block writes skip origin completely; partial writes RMW into cache (`DIRTY`). Else write origin. |
| **Passthrough** | Bypass to origin | Bypass to origin | Invalidate stale clean cache entry + write origin | Write origin |

Switching away from `WRITEBACK` via `dmc_engine_set_mode` automatically flushes all dirty blocks to origin before changing mode.
