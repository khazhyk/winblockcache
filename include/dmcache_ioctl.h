/*
 * winblockcache - Shared Windows Kernel <-> User-Mode IOCTL Interface
 *
 * Used by both the KMDF filter driver (driver/) and the management CLI
 * (cli/winblockcachectl.c). All structures use fixed-width fields and explicit
 * padding so x64 and ARM64 ABIs match cleanly.
 */

#ifndef DMCACHE_IOCTL_H
#define DMCACHE_IOCTL_H

#include "dmcache_types.h"

#if defined(_WIN32) || defined(_KERNEL_MODE)
#ifndef CTL_CODE
#include <winioctl.h>
#endif
#else
/* Portable fallback definitions for non-Windows syntax checks */
#define METHOD_BUFFERED   0
#define FILE_READ_ACCESS  0x0001
#define FILE_WRITE_ACCESS 0x0002
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#define DMC_DEVICE_TYPE         0x8090U
#define DMC_CTL_DEVICE_NAME_W   L"\\Device\\WinBlockCacheCtl"
#define DMC_CTL_DOS_NAME_W      L"\\DosDevices\\WinBlockCacheCtl"
#define DMC_CTL_USER_PATH_W     L"\\\\.\\WinBlockCacheCtl"

#define DMC_MAX_PATH_CHARS      260U
#define DMC_MAX_INSTANCES       64U
#define DMC_IOCTL_ABI_VERSION   1U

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

/* Request: Bind a cache + metadata device to a filtered origin disk/volume */
typedef struct dmc_ioctl_create_req {
    dmc_u32 abi_version;
    dmc_u32 block_size;
    dmc_u32 mode;                 /* dmc_mode_t */
    dmc_u32 policy;               /* dmc_policy_type_t */
    dmc_u32 format_metadata;      /* Non-zero to format fresh metadata */
    dmc_u32 dirty_high_watermark; /* 0 = default (70%) */
    dmc_u32 sequential_threshold; /* 0 = default (16 blocks) */
    dmc_u32 flags;
    dmc_u16 origin_device_path[DMC_MAX_PATH_CHARS]; /* NT path e.g. \Device\HarddiskVolume3 */
    dmc_u16 cache_device_path[DMC_MAX_PATH_CHARS];  /* NT path e.g. \Device\Harddisk1\Partition1 */
    dmc_u16 meta_device_path[DMC_MAX_PATH_CHARS];   /* NT path e.g. \Device\Harddisk1\Partition2 */
} dmc_ioctl_create_req_t;

typedef struct dmc_ioctl_create_resp {
    dmc_u32 instance_id;
    dmc_u32 recovered_from_crash;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_u32 reserved;
} dmc_ioctl_create_resp_t;

/* Request: Detach/destroy a cache instance (flushes dirty blocks cleanly unless force != 0) */
typedef struct dmc_ioctl_destroy_req {
    dmc_u32 instance_id;
    dmc_u32 force;
} dmc_ioctl_destroy_req_t;

/* Request/Response: Query detailed runtime statistics */
typedef struct dmc_ioctl_status_req {
    dmc_u32 instance_id;
    dmc_u32 reserved;
} dmc_ioctl_status_req_t;

typedef struct dmc_ioctl_status_resp {
    dmc_u32 instance_id;
    dmc_u32 active;
    dmc_stats_t stats;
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

/* Request/Response: Flush all dirty blocks to origin and commit metadata */
typedef struct dmc_ioctl_flush_req {
    dmc_u32 instance_id;
    dmc_u32 max_blocks; /* 0 = flush all dirty blocks */
} dmc_ioctl_flush_req_t;

typedef struct dmc_ioctl_flush_resp {
    dmc_u32 blocks_flushed;
    dmc_u32 remaining_dirty;
} dmc_ioctl_flush_resp_t;

/* Response: List all active cache instance IDs */
typedef struct dmc_ioctl_list_resp {
    dmc_u32 count;
    dmc_u32 instance_ids[DMC_MAX_INSTANCES];
} dmc_ioctl_list_resp_t;

#endif /* DMCACHE_IOCTL_H */
