/*
 * winblockcache - Windows Kernel-Mode Platform Abstraction Layer (WDK / KMDF)
 *
 * Implements dmcache_pal.h using NT kernel primitives:
 *   - Non-paged pool allocations via ExAllocatePool2
 *   - PASSIVE_LEVEL KMUTEX locks (safe to hold across synchronous WDFIOTARGET I/O)
 *   - Synchronous WDFIOTARGET block read, write, flush, and TRIM/discard
 */

#include "driver.h"
#include <stdarg.h>
#include <ntstrsafe.h>

struct dmc_mutex {
    KMUTEX Mutex;
};

/* ---------- Memory & String Primitives ---------- */

void *dmc_pal_alloc(dmc_size_t size) {
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size ? size : 1, DMC_POOL_TAG);
}

void *dmc_pal_zalloc(dmc_size_t size) {
    /* ExAllocatePool2 zeroes memory by default */
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size ? size : 1, DMC_POOL_TAG);
}

void dmc_pal_free(void *ptr) {
    if (ptr) {
        ExFreePoolWithTag(ptr, DMC_POOL_TAG);
    }
}

void *dmc_pal_memcpy(void *dst, const void *src, dmc_size_t len) {
    RtlCopyMemory(dst, src, len);
    return dst;
}

void *dmc_pal_memset(void *dst, int val, dmc_size_t len) {
    RtlFillMemory(dst, len, (UCHAR)val);
    return dst;
}

int dmc_pal_memcmp(const void *a, const void *b, dmc_size_t len) {
    SIZE_T matched = RtlCompareMemory(a, b, len);
    if (matched == len) {
        return 0;
    }
    return (((const UCHAR *)a)[matched] < ((const UCHAR *)b)[matched]) ? -1 : 1;
}

/* ---------- Synchronization & Time ---------- */

dmc_mutex_t *dmc_pal_mutex_create(void) {
    dmc_mutex_t *m = (dmc_mutex_t *)dmc_pal_zalloc(sizeof(*m));
    if (!m) {
        return NULL;
    }
    KeInitializeMutex(&m->Mutex, 0);
    return m;
}

void dmc_pal_mutex_destroy(dmc_mutex_t *mtx) {
    if (mtx) {
        dmc_pal_free(mtx);
    }
}

void dmc_pal_mutex_lock(dmc_mutex_t *mtx) {
    if (mtx) {
        NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
        KeWaitForSingleObject(&mtx->Mutex, Executive, KernelMode, FALSE, NULL);
    }
}

void dmc_pal_mutex_unlock(dmc_mutex_t *mtx) {
    if (mtx) {
        KeReleaseMutex(&mtx->Mutex, FALSE);
    }
}

dmc_u64 dmc_pal_now_ms(void) {
    ULONGLONG ticks100ns = KeQueryUnbiasedInterruptTime();
    return ticks100ns / 10000ULL;
}

void dmc_pal_log(dmc_log_level_t level, const char *fmt, ...) {
    CHAR buf[256];
    va_list args;
    ULONG dpfltr_level = DPFLTR_INFO_LEVEL;

    switch (level) {
    case DMC_LOG_ERROR: dpfltr_level = DPFLTR_ERROR_LEVEL; break;
    case DMC_LOG_WARN:  dpfltr_level = DPFLTR_WARNING_LEVEL; break;
    case DMC_LOG_INFO:  dpfltr_level = DPFLTR_INFO_LEVEL; break;
    case DMC_LOG_DEBUG: dpfltr_level = DPFLTR_TRACE_LEVEL; break;
    }

    va_start(args, fmt);
    (void)RtlStringCbVPrintfA(buf, sizeof(buf), fmt, args);
    va_end(args);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, dpfltr_level, "[winblockcache] %s\n", buf);
}

/* ---------- WDFIOTARGET Block Device Backend ---------- */

static dmc_status_t ntstatus_to_dmc(NTSTATUS status) {
    if (NT_SUCCESS(status)) {
        return DMC_OK;
    }
    if (status == STATUS_INSUFFICIENT_RESOURCES) {
        return DMC_ERR_NOMEM;
    }
    if (status == STATUS_INVALID_PARAMETER) {
        return DMC_ERR_INVALID;
    }
    return DMC_ERR_IO;
}

static dmc_status_t wdk_bdev_read(void *ctx, dmc_u64 byte_offset, void *buf, dmc_size_t len) {
    PDMC_WDK_BDEV_CTX bctx = (PDMC_WDK_BDEV_CTX)ctx;
    WDF_MEMORY_DESCRIPTOR memDesc;
    LONGLONG offset = (LONGLONG)byte_offset;
    ULONG_PTR bytesRead = 0;
    NTSTATUS status;

    if (!bctx || !bctx->IoTarget || !buf || len == 0 || len > MAXULONG) {
        return DMC_ERR_INVALID;
    }

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memDesc, buf, (ULONG)len);

    status = WdfIoTargetSendReadSynchronously(
        bctx->IoTarget,
        NULL,
        &memDesc,
        &offset,
        NULL,
        &bytesRead
    );

    if (!NT_SUCCESS(status) || bytesRead < len) {
        return ntstatus_to_dmc(NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status);
    }
    return DMC_OK;
}

static dmc_status_t wdk_bdev_write(void *ctx, dmc_u64 byte_offset, const void *buf, dmc_size_t len) {
    PDMC_WDK_BDEV_CTX bctx = (PDMC_WDK_BDEV_CTX)ctx;
    WDF_MEMORY_DESCRIPTOR memDesc;
    LONGLONG offset = (LONGLONG)byte_offset;
    ULONG_PTR bytesWritten = 0;
    NTSTATUS status;

    if (!bctx || !bctx->IoTarget || !buf || len == 0 || len > MAXULONG) {
        return DMC_ERR_INVALID;
    }

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memDesc, (PVOID)buf, (ULONG)len);

    status = WdfIoTargetSendWriteSynchronously(
        bctx->IoTarget,
        NULL,
        &memDesc,
        &offset,
        NULL,
        &bytesWritten
    );

    if (!NT_SUCCESS(status) || bytesWritten < len) {
        return ntstatus_to_dmc(NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status);
    }
    return DMC_OK;
}

static dmc_status_t wdk_bdev_flush(void *ctx) {
    PDMC_WDK_BDEV_CTX bctx = (PDMC_WDK_BDEV_CTX)ctx;
    WDFREQUEST req = NULL;
    WDF_REQUEST_SEND_OPTIONS opts;
    PIRP irp;
    PIO_STACK_LOCATION nextStack;
    NTSTATUS status;

    if (!bctx || !bctx->IoTarget) {
        return DMC_ERR_INVALID;
    }

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    status = WdfRequestCreate(WDF_NO_OBJECT_ATTRIBUTES, bctx->IoTarget, &req);
    if (!NT_SUCCESS(status)) {
        return ntstatus_to_dmc(status);
    }

    /* Format an IRP_MJ_FLUSH_BUFFERS request targeting the underlying storage stack */
    irp = WdfRequestWdmGetIrp(req);
    nextStack = IoGetNextIrpStackLocation(irp);
    RtlZeroMemory(nextStack, sizeof(*nextStack));
    nextStack->MajorFunction = IRP_MJ_FLUSH_BUFFERS;
    nextStack->FileObject = WdfIoTargetWdmGetTargetFileObject(bctx->IoTarget);

    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    if (!WdfRequestSend(req, bctx->IoTarget, &opts)) {
        status = WdfRequestGetStatus(req);
    } else {
        status = WdfRequestGetStatus(req);
    }

    WdfObjectDelete(req);

    /* Some virtual/RAM disks return STATUS_INVALID_DEVICE_REQUEST for flush; treat gracefully */
    if (status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED) {
        return DMC_OK;
    }
    return ntstatus_to_dmc(status);
}

static dmc_status_t wdk_bdev_discard(void *ctx, dmc_u64 byte_offset, dmc_size_t len) {
    PDMC_WDK_BDEV_CTX bctx = (PDMC_WDK_BDEV_CTX)ctx;
    typedef struct _DMC_TRIM_PACKET {
        DEVICE_MANAGE_DATA_SET_ATTRIBUTES Attrs;
        DEVICE_DATA_SET_RANGE             Range;
    } DMC_TRIM_PACKET;
    DMC_TRIM_PACKET dsm;
    WDF_MEMORY_DESCRIPTOR inDesc;
    NTSTATUS status;

    if (!bctx || !bctx->IoTarget || len == 0) {
        return DMC_ERR_INVALID;
    }

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    RtlZeroMemory(&dsm, sizeof(dsm));
    dsm.Attrs.Size = sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES);
    dsm.Attrs.Action = DeviceDsmAction_Trim;
    dsm.Attrs.Flags = DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;
    dsm.Attrs.DataSetRangesOffset = FIELD_OFFSET(DMC_TRIM_PACKET, Range);
    dsm.Attrs.DataSetRangesLength = sizeof(DEVICE_DATA_SET_RANGE);
    dsm.Range.StartingOffset = (LONGLONG)byte_offset;
    dsm.Range.LengthInBytes = (ULONGLONG)len;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &dsm, sizeof(dsm));

    status = WdfIoTargetSendIoctlSynchronously(
        bctx->IoTarget,
        NULL,
        IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES,
        &inDesc,
        NULL,
        NULL,
        NULL
    );

    /* TRIM is advisory on HDDs / older controllers; ignore unsupported errors */
    if (status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED) {
        return DMC_OK;
    }
    return ntstatus_to_dmc(status);
}

const dmc_bdev_ops_t g_DmcWdkBdevOps = {
    wdk_bdev_read,
    wdk_bdev_write,
    wdk_bdev_flush,
    wdk_bdev_discard
};

NTSTATUS DmcWdkQueryTargetGeometry(
    _In_  WDFIOTARGET Target,
    _Out_ PULONGLONG  OutSizeBytes,
    _Out_ PULONG      OutSectorSize
) {
    GET_LENGTH_INFORMATION lenInfo;
    DISK_GEOMETRY_EX geomEx;
    WDF_MEMORY_DESCRIPTOR outDesc;
    NTSTATUS status;

    RtlZeroMemory(&lenInfo, sizeof(lenInfo));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &lenInfo, sizeof(lenInfo));

    status = WdfIoTargetSendIoctlSynchronously(
        Target,
        NULL,
        IOCTL_DISK_GET_LENGTH_INFO,
        NULL,
        &outDesc,
        NULL,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *OutSizeBytes = (ULONGLONG)lenInfo.Length.QuadPart;

    RtlZeroMemory(&geomEx, sizeof(geomEx));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &geomEx, sizeof(geomEx));
    status = WdfIoTargetSendIoctlSynchronously(
        Target,
        NULL,
        IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
        NULL,
        &outDesc,
        NULL,
        NULL
    );
    if (NT_SUCCESS(status) && geomEx.Geometry.BytesPerSector >= 512) {
        *OutSectorSize = geomEx.Geometry.BytesPerSector;
    } else {
        *OutSectorSize = 512U;
    }

    return STATUS_SUCCESS;
}
