/*
 * winblockcache - Windows KMDF Volume/Disk Upper Filter Driver Header
 */

#ifndef DMC_DRIVER_H
#define DMC_DRIVER_H

#include <ntddk.h>
#include <wdf.h>
#include <ntdddisk.h>
#include <ntddstor.h>
#include <wdmsec.h>

#include "dmcache_types.h"
#include "dmcache_pal.h"
#include "dmcache_ioctl.h"
#include "dmc_engine.h"

#define DMC_POOL_TAG 'CbBW' /* 'WDmC' in memory dumps */

/* Forward declarations */
typedef struct _DMC_WDK_BDEV_CTX {
    WDFIOTARGET IoTarget;
    BOOLEAN     OwnsTarget; /* TRUE for remote cache/meta targets; FALSE for local origin target */
} DMC_WDK_BDEV_CTX, *PDMC_WDK_BDEV_CTX;

/* Per-filtered-volume device context */
typedef struct _DMC_FILTER_CONTEXT {
    LIST_ENTRY        ListEntry;
    WDFDEVICE         Device;
    ULONG             InstanceId;
    WCHAR             OriginDevicePath[DMC_MAX_PATH_CHARS];
    WCHAR             CacheDevicePath[DMC_MAX_PATH_CHARS];
    WCHAR             MetaDevicePath[DMC_MAX_PATH_CHARS];

    /* Active cache state (guarded by CacheActive & LifecycleLock) */
    volatile LONG     CacheActive;
    volatile LONG     InFlightIo;
    KEVENT            DrainEvent;
    KMUTEX            LifecycleLock;

    /* Block device wrappers */
    DMC_WDK_BDEV_CTX  OriginCtx;
    DMC_WDK_BDEV_CTX  CacheCtx;
    DMC_WDK_BDEV_CTX  MetaCtx;
    dmc_bdev_t        OriginBdev;
    dmc_bdev_t        CacheBdev;
    dmc_bdev_t        MetaBdev;

    /* Core dm-cache engine */
    dmc_engine_t     *Engine;

    /* Background writeback / metadata checkpoint worker thread */
    PKTHREAD          BgThreadObj;
    KEVENT            BgStopEvent;
    KEVENT            BgWakeEvent;
} DMC_FILTER_CONTEXT, *PDMC_FILTER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DMC_FILTER_CONTEXT, DmcGetFilterContext)

/* Work-item context for deferring DISPATCH_LEVEL I/O to PASSIVE_LEVEL */
typedef struct _DMC_IO_WORKITEM_CTX {
    PDMC_FILTER_CONTEXT FilterCtx;
    WDFREQUEST          Request;
    UCHAR               MajorFunction; /* IRP_MJ_READ, IRP_MJ_WRITE, IRP_MJ_FLUSH_BUFFERS, IRP_MJ_DEVICE_CONTROL */
    ULONG               IoControlCode;
} DMC_IO_WORKITEM_CTX, *PDMC_IO_WORKITEM_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DMC_IO_WORKITEM_CTX, DmcGetWorkItemContext)

/* Global driver state */
typedef struct _DMC_GLOBAL_STATE {
    WDFDEVICE   ControlDevice;
    KMUTEX      ListLock;
    LIST_ENTRY  FilterListHead;
    ULONG       NextInstanceId;
} DMC_GLOBAL_STATE;

extern DMC_GLOBAL_STATE g_DmcGlobal;

/* pal_wdk.c */
extern const dmc_bdev_ops_t g_DmcWdkBdevOps;

NTSTATUS DmcWdkQueryTargetGeometry(
    _In_  WDFIOTARGET Target,
    _Out_ PULONGLONG  OutSizeBytes,
    _Out_ PULONG      OutSectorSize
);

/* device.c */
NTSTATUS DmcQueryDeviceNtPath(
    _In_  WDFDEVICE Device,
    _Out_writes_(MaxChars) PWCHAR OutPath,
    _In_  ULONG     MaxChars
);

NTSTATUS DmcAttachCacheToFilter(
    _In_  PDMC_FILTER_CONTEXT         FilterCtx,
    _In_  const dmc_ioctl_create_req_t *Req,
    _Out_ dmc_ioctl_create_resp_t     *Resp
);

NTSTATUS DmcDetachCacheFromFilter(
    _In_ PDMC_FILTER_CONTEXT FilterCtx,
    _In_ BOOLEAN             Force
);

VOID DmcFilterCleanupAll(
    _In_ PDMC_FILTER_CONTEXT FilterCtx
);

/* io_queue.c */
EVT_WDF_IO_QUEUE_IO_READ           DmcEvtIoRead;
EVT_WDF_IO_QUEUE_IO_WRITE          DmcEvtIoWrite;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL DmcEvtIoDeviceControl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS   DmcEvtPreprocessFlush;

VOID DmcForwardRequestForget(
    _In_ WDFDEVICE  Device,
    _In_ WDFREQUEST Request
);

VOID DmcBgWritebackThreadRoutine(
    _In_ PVOID StartContext
);

/* driver.c */
DRIVER_INITIALIZE        DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD DmcEvtDriverDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP DmcEvtDriverContextCleanup;

NTSTATUS DmcCreateControlDevice(
    _In_ WDFDRIVER Driver
);

#endif /* DMC_DRIVER_H */
