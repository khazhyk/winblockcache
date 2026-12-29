/*
 * winblockcache - Shared Windows Kernel <-> User-Mode IOCTL Interface (ABI v2)
 *
 * Used by both winblockcache.sys (driver/) and winblockcachectl.exe (cli/).
 */

#ifndef DMCACHE_IOCTL_H
#define DMCACHE_IOCTL_H

#include "dmcache_types.h"

#ifndef _KERNEL_MODE
#ifndef CTL_CODE
#include <winioctl.h>
#endif
#endif

#define DMC_DEVICE_TYPE         0x8090U
#define DMC_CTL_DEVICE_NAME_W   L"\\Device\\WinBlockCacheCtl"
#define DMC_CTL_DOS_NAME_W      L"\\DosDevices\\WinBlockCacheCtl"
#define DMC_CTL_USER_PATH_W     L"\\\\.\\WinBlockCacheCtl"

#define DMC_MAX_PATH_CHARS      260U
#define DMC_MAX_VOLID_CHARS     96U
#define DMC_MAX_INSTANCES       64U
#define DMC_IOCTL_ABI_VERSION   2U

/* Create flags */
#define DMC_CREATE_FLAG_PERSIST (1U << 0) /* Save binding to Registry for boot auto-reattach */

/* Destroy flags */
#define DMC_DESTROY_FLAG_FORCE        (1U << 0) /* Skip dirty flush (emergency detach) */
#define DMC_DESTROY_FLAG_KEEP_BINDING (1U << 1) /* Keep registry binding for next boot */

/* Control IOCTLs */
#define IOCTL_DMC_CREATE_CACHE \
    CTL_CODE(DMC_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_DMC_DESTROY_CACHE \
    CTL_CODE(DMC_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_DMC_QUERY_STATUS \
    CTL_CODE(DMC_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_DMC_SET_MODE \
    CTL_CODE(DMC_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_DMC_FLUSH_DIRTY \
    CTL_CODE(DMC_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define IOCTL_DMC_LIST_INSTANCES \
    CTL_CODE(DMC_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS)

#define IOCTL_DMC_SET_POLICY \
    CTL_CODE(DMC_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

/* Request: Bind a cache + metadata partition to a filtered origin volume */
typedef struct dmc_ioctl_create_req {
    dmc_u32 abi_version;
    dmc_u32 block_size;
    dmc_u32 mode;                 /* dmc_mode_t */
    dmc_u32 policy;               /* dmc_policy_type_t */
    dmc_u32 format_metadata;      /* Non-zero to format fresh metadata */
    dmc_u32 dirty_high_watermark; /* 0 = default (70%) */
    dmc_u32 sequential_threshold; /* 0 = default (16 blocks) */
    dmc_u32 flags;                /* DMC_CREATE_FLAG_* */
    dmc_u16 origin_device_path[DMC_MAX_PATH_CHARS]; /* NT path e.g. \Device\HarddiskVolume3 or VolumeUniqueId */
    dmc_u16 cache_device_path[DMC_MAX_PATH_CHARS];  /* NT path e.g. \Device\Harddisk1\Partition1 */
    dmc_u16 meta_device_path[DMC_MAX_PATH_CHARS];   /* NT path e.g. \Device\Harddisk1\Partition2 */
} dmc_ioctl_create_req_t;

typedef struct dmc_ioctl_create_resp {
    dmc_u32 instance_id;
    dmc_u32 recovered_from_crash;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_u32 persisted;
} dmc_ioctl_create_resp_t;

/* Request: Detach/destroy a cache instance */
typedef struct dmc_ioctl_destroy_req {
    dmc_u32 instance_id;
    dmc_u32 flags; /* DMC_DESTROY_FLAG_* */
} dmc_ioctl_destroy_req_t;

/* Request/Response: Query detailed runtime statistics & volume protection status */
typedef struct dmc_ioctl_status_req {
    dmc_u32 instance_id;
    dmc_u32 reserved;
} dmc_ioctl_status_req_t;

typedef struct dmc_ioctl_status_resp {
    dmc_u32 instance_id;
    dmc_u32 active;
    dmc_u32 is_protected_volume; /* Non-zero if volume hosts boot/paging/hiber/dump files */
    dmc_u32 persisted;           /* Non-zero if binding is stored in registry for auto-reattach */
    dmc_stats_t stats;
    dmc_u16 volume_unique_id[DMC_MAX_VOLID_CHARS];
    dmc_u16 origin_device_path[DMC_MAX_PATH_CHARS];
    dmc_u16 cache_device_path[DMC_MAX_PATH_CHARS];
    dmc_u16 meta_device_path[DMC_MAX_PATH_CHARS];
} dmc_ioctl_status_resp_t;

/* Request: Dynamically switch cache mode (flushes dirty blocks when leaving writeback) */
typedef struct dmc_ioctl_set_mode_req {
    dmc_u32 instance_id;
    dmc_u32 mode; /* dmc_mode_t */
} dmc_ioctl_set_mode_req_t;

/* Request: Dynamically switch cache policy (SMQ <-> CLEANER) */
typedef struct dmc_ioctl_set_policy_req {
    dmc_u32 instance_id;
    dmc_u32 policy; /* dmc_policy_type_t */
} dmc_ioctl_set_policy_req_t;

/* Request/Response: Flush dirty blocks to origin and commit metadata */
typedef struct dmc_ioctl_flush_req {
    dmc_u32 instance_id;
    dmc_u32 max_blocks; /* 0 = flush all dirty blocks */
} dmc_ioctl_flush_req_t;

typedef struct dmc_ioctl_flush_resp {
    dmc_u32 blocks_flushed;
    dmc_u32 remaining_dirty;
} dmc_ioctl_flush_resp_t;

/* Response: List all filtered volume instance IDs */
typedef struct dmc_ioctl_list_resp {
    dmc_u32 count;
    dmc_u32 instance_ids[DMC_MAX_INSTANCES];
} dmc_ioctl_list_resp_t;

#endif /* DMCACHE_IOCTL_H */
