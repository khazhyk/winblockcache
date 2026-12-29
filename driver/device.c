/*
 * winblockcache - Filter Device Management & Cache Binding Lifecycle
 *
 * Manages opening remote cache/metadata WDFIOTARGETs, querying disk geometry,
 * initializing/recovering dmc_engine, starting/stopping the per-volume
 * background writeback thread, and draining in-flight I/O safely on detach.
 */

#include "driver.h"
#include <ntstrsafe.h>

NTSTATUS DmcQueryDeviceNtPath(
    _In_  WDFDEVICE Device,
    _Out_writes_(MaxChars) PWCHAR OutPath,
    _In_  ULONG     MaxChars
) {
    PDEVICE_OBJECT pdo;
    ULONG needed = 0;
    POBJECT_NAME_INFORMATION nameInfo = NULL;
    NTSTATUS status;

    if (!OutPath || MaxChars == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    OutPath[0] = L'\0';

    pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    if (!pdo) {
        return STATUS_UNSUCCESSFUL;
    }

    status = ObQueryNameString(pdo, NULL, 0, &needed);
    if (status != STATUS_INFO_LENGTH_MISMATCH && status != STATUS_BUFFER_TOO_SMALL) {
        return status;
    }
    if (needed == 0 || needed > 4096) {
        return STATUS_BUFFER_OVERFLOW;
    }

    nameInfo = (POBJECT_NAME_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, needed, DMC_POOL_TAG);
    if (!nameInfo) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = ObQueryNameString(pdo, nameInfo, needed, &needed);
    if (NT_SUCCESS(status) && nameInfo->Name.Buffer && nameInfo->Name.Length > 0) {
        status = RtlStringCchCopyNW(
            OutPath,
            MaxChars,
            nameInfo->Name.Buffer,
            nameInfo->Name.Length / sizeof(WCHAR)
        );
    }

    ExFreePoolWithTag(nameInfo, DMC_POOL_TAG);
    return status;
}

static NTSTATUS open_remote_bdev_target(
    _In_  WDFDEVICE         ParentDevice,
    _In_  PCWSTR            NtDevicePath,
    _Out_ PDMC_WDK_BDEV_CTX OutCtx,
    _Out_ dmc_bdev_t       *OutBdev
) {
    WDFIOTARGET target = NULL;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    UNICODE_STRING uPath;
    ULONGLONG sizeBytes = 0;
    ULONG sectorSize = 512;
    NTSTATUS status;

    RtlZeroMemory(OutCtx, sizeof(*OutCtx));
    RtlZeroMemory(OutBdev, sizeof(*OutBdev));

    RtlInitUnicodeString(&uPath, NtDevicePath);

    status = WdfIoTargetCreate(ParentDevice, WDF_NO_OBJECT_ATTRIBUTES, &target);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams,
        &uPath,
        FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE
    );
    /* Exclusive access prevents filesystems from mounting raw cache/metadata partitions */
    openParams.ShareAccess = 0;

    status = WdfIoTargetOpen(target, &openParams);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(target);
        return status;
    }

    status = DmcWdkQueryTargetGeometry(target, &sizeBytes, &sectorSize);
    if (!NT_SUCCESS(status)) {
        WdfIoTargetClose(target);
        WdfObjectDelete(target);
        return status;
    }

    OutCtx->IoTarget = target;
    OutCtx->OwnsTarget = TRUE;

    OutBdev->ctx = OutCtx;
    OutBdev->ops = &g_DmcWdkBdevOps;
    OutBdev->size_bytes = sizeBytes;
    OutBdev->sector_size = sectorSize;
    return STATUS_SUCCESS;
}

static VOID close_remote_bdev_target(_Inout_ PDMC_WDK_BDEV_CTX Ctx) {
    if (Ctx->OwnsTarget && Ctx->IoTarget) {
        WdfIoTargetClose(Ctx->IoTarget);
        WdfObjectDelete(Ctx->IoTarget);
        Ctx->IoTarget = NULL;
        Ctx->OwnsTarget = FALSE;
    }
}

NTSTATUS DmcAttachCacheToFilter(
    _In_  PDMC_FILTER_CONTEXT         FilterCtx,
    _In_  const dmc_ioctl_create_req_t *Req,
    _Out_ dmc_ioctl_create_resp_t     *Resp
) {
    NTSTATUS status;
    ULONGLONG originSize = 0;
    ULONG originSector = 512;
    dmc_config_t cfg;
    dmc_status_t dmcSt;
    dmc_stats_t stats;
    HANDLE threadHandle = NULL;

    KeWaitForSingleObject(&FilterCtx->LifecycleLock, Executive, KernelMode, FALSE, NULL);

    if (InterlockedCompareExchange(&FilterCtx->CacheActive, 0, 0) != 0) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    /* 1. Prepare local origin WDFIOTARGET (the lower disk/volume stack) */
    FilterCtx->OriginCtx.IoTarget = WdfDeviceGetIoTarget(FilterCtx->Device);
    FilterCtx->OriginCtx.OwnsTarget = FALSE;
    status = DmcWdkQueryTargetGeometry(FilterCtx->OriginCtx.IoTarget, &originSize, &originSector);
    if (!NT_SUCCESS(status)) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return status;
    }
    FilterCtx->OriginBdev.ctx = &FilterCtx->OriginCtx;
    FilterCtx->OriginBdev.ops = &g_DmcWdkBdevOps;
    FilterCtx->OriginBdev.size_bytes = originSize;
    FilterCtx->OriginBdev.sector_size = originSector;

    /* 2. Open remote cache and metadata partitions exclusively */
    status = open_remote_bdev_target(FilterCtx->Device, (PCWSTR)Req->cache_device_path,
                                     &FilterCtx->CacheCtx, &FilterCtx->CacheBdev);
    if (!NT_SUCCESS(status)) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return status;
    }

    status = open_remote_bdev_target(FilterCtx->Device, (PCWSTR)Req->meta_device_path,
                                     &FilterCtx->MetaCtx, &FilterCtx->MetaBdev);
    if (!NT_SUCCESS(status)) {
        close_remote_bdev_target(&FilterCtx->CacheCtx);
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return status;
    }

    /* 3. Create or recover core dm-cache engine */
    dmc_config_default(&cfg);
    if (Req->block_size != 0) {
        cfg.block_size = Req->block_size;
    }
    cfg.mode = (dmc_mode_t)Req->mode;
    cfg.policy = (dmc_policy_type_t)Req->policy;
    cfg.format_metadata = Req->format_metadata ? DMC_TRUE : DMC_FALSE;
    if (Req->dirty_high_watermark != 0) {
        cfg.dirty_high_watermark = Req->dirty_high_watermark;
    }
    if (Req->sequential_threshold != 0) {
        cfg.sequential_threshold = Req->sequential_threshold;
    }

    dmcSt = dmc_engine_create(&FilterCtx->OriginBdev,
                              &FilterCtx->CacheBdev,
                              &FilterCtx->MetaBdev,
                              &cfg,
                              &FilterCtx->Engine);
    if (dmcSt != DMC_OK) {
        close_remote_bdev_target(&FilterCtx->MetaCtx);
        close_remote_bdev_target(&FilterCtx->CacheCtx);
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return (dmcSt == DMC_ERR_CORRUPT) ? STATUS_DISK_CORRUPT_ERROR :
               (dmcSt == DMC_ERR_NO_SPACE) ? STATUS_DISK_FULL :
               (dmcSt == DMC_ERR_NOMEM) ? STATUS_INSUFFICIENT_RESOURCES :
               STATUS_INVALID_PARAMETER;
    }

    /* 4. Start background writeback & checkpoint thread */
    KeClearEvent(&FilterCtx->BgStopEvent);
    KeClearEvent(&FilterCtx->BgWakeEvent);
    status = PsCreateSystemThread(&threadHandle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  DmcBgWritebackThreadRoutine,
                                  FilterCtx);
    if (NT_SUCCESS(status)) {
        status = ObReferenceObjectByHandle(threadHandle,
                                           SYNCHRONIZE,
                                           *PsThreadType,
                                           KernelMode,
                                           (PVOID *)&FilterCtx->BgThreadObj,
                                           NULL);
        ZwClose(threadHandle);
    }
    if (!NT_SUCCESS(status)) {
        dmc_engine_destroy(FilterCtx->Engine, DMC_TRUE);
        FilterCtx->Engine = NULL;
        close_remote_bdev_target(&FilterCtx->MetaCtx);
        close_remote_bdev_target(&FilterCtx->CacheCtx);
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return status;
    }

    (void)RtlStringCchCopyW(FilterCtx->CacheDevicePath, DMC_MAX_PATH_CHARS, (PCWSTR)Req->cache_device_path);
    (void)RtlStringCchCopyW(FilterCtx->MetaDevicePath, DMC_MAX_PATH_CHARS, (PCWSTR)Req->meta_device_path);

    /* 5. Flip cache active atomically so I/O queue routes into dmc_engine */
    InterlockedExchange(&FilterCtx->CacheActive, 1);

    dmc_engine_get_stats(FilterCtx->Engine, &stats);
    Resp->instance_id = FilterCtx->InstanceId;
    Resp->recovered_from_crash = stats.recovered_from_crash;
    Resp->origin_blocks = stats.origin_blocks;
    Resp->cache_blocks = stats.cache_blocks;
    Resp->reserved = 0;

    KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);

    dmc_pal_log(DMC_LOG_INFO, "Attached dm-cache instance %u (origin=%llu blks, cache=%u blks, mode=%u)",
                FilterCtx->InstanceId, (unsigned long long)stats.origin_blocks,
                stats.cache_blocks, stats.mode);
    return STATUS_SUCCESS;
}

NTSTATUS DmcDetachCacheFromFilter(
    _In_ PDMC_FILTER_CONTEXT FilterCtx,
    _In_ BOOLEAN             Force
) {
    KeWaitForSingleObject(&FilterCtx->LifecycleLock, Executive, KernelMode, FALSE, NULL);

    if (InterlockedCompareExchange(&FilterCtx->CacheActive, 0, 0) == 0) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    /* 1. Stop accepting new cached I/Os (new requests fall back to transparent passthrough) */
    InterlockedExchange(&FilterCtx->CacheActive, 0);

    /* 2. Wait for all in-flight cached I/O requests to finish */
    if (InterlockedCompareExchange(&FilterCtx->InFlightIo, 0, 0) > 0) {
        KeWaitForSingleObject(&FilterCtx->DrainEvent, Executive, KernelMode, FALSE, NULL);
    }

    /* 3. Stop background writeback thread */
    if (FilterCtx->BgThreadObj) {
        KeSetEvent(&FilterCtx->BgStopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(FilterCtx->BgThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(FilterCtx->BgThreadObj);
        FilterCtx->BgThreadObj = NULL;
    }

    /* 4. Flush all dirty blocks to origin (unless Force detach) and cleanly close engine */
    if (FilterCtx->Engine) {
        if (!Force) {
            (void)dmc_engine_writeback_batch(FilterCtx->Engine, 0U, NULL);
        }
        (void)dmc_engine_destroy(FilterCtx->Engine, Force ? DMC_FALSE : DMC_TRUE);
        FilterCtx->Engine = NULL;
    }

    close_remote_bdev_target(&FilterCtx->MetaCtx);
    close_remote_bdev_target(&FilterCtx->CacheCtx);
    FilterCtx->CacheDevicePath[0] = L'\0';
    FilterCtx->MetaDevicePath[0] = L'\0';

    KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);

    dmc_pal_log(DMC_LOG_INFO, "Detached dm-cache instance %u (force=%u)",
                FilterCtx->InstanceId, (unsigned)Force);
    return STATUS_SUCCESS;
}

VOID DmcFilterCleanupAll(_In_ PDMC_FILTER_CONTEXT FilterCtx) {
    if (InterlockedCompareExchange(&FilterCtx->CacheActive, 0, 0) != 0) {
        (VOID)DmcDetachCacheFromFilter(FilterCtx, FALSE);
    }

    KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
    if (!IsListEmpty(&FilterCtx->ListEntry)) {
        RemoveEntryList(&FilterCtx->ListEntry);
        InitializeListHead(&FilterCtx->ListEntry);
    }
    KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);
}
