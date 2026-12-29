/*
 * winblockcache - Filter Device Lifecycle, Volume GUID Identity,
 *                 Coherent Live Attach/Detach & Boot Auto-Reattach
 */

#include "driver.h"
#include <ntstrsafe.h>

NTSTATUS DmcQueryDeviceNtPath(
    _In_  WDFDEVICE Device,
    _Out_writes_(MaxChars) PWCHAR OutPath,
    _In_  ULONG     MaxChars
) {
    WDFMEMORY propMem = NULL;
    PWCHAR nameBuf = NULL;
    size_t nameBytes = 0;
    NTSTATUS status;

    if (!OutPath || MaxChars == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    OutPath[0] = L'\0';

    status = WdfDeviceAllocAndQueryProperty(
        Device,
        DevicePropertyPhysicalDeviceObjectName,
        NonPagedPoolNx,
        WDF_NO_OBJECT_ATTRIBUTES,
        &propMem
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    nameBuf = (PWCHAR)WdfMemoryGetBuffer(propMem, &nameBytes);
    if (nameBuf && nameBytes >= sizeof(WCHAR)) {
        size_t chars = nameBytes / sizeof(WCHAR);
        if (chars > 0 && nameBuf[chars - 1] == L'\0') {
            chars--;
        }
        status = RtlStringCchCopyNW(OutPath, MaxChars, nameBuf, chars);
    }

    WdfObjectDelete(propMem);
    return status;
}

/*
 * Queries a reboot-stable volume unique ID via IOCTL_MOUNTDEV_QUERY_UNIQUE_ID
 * (GPT partition GUID or MBR disk-signature + offset) and encodes it as
 * "VOL_<HEX>". Falls back to a sanitized NT path if the lower device does not
 * support MountDev.
 */
NTSTATUS DmcQueryVolumeUniqueId(
    _In_  WDFDEVICE Device,
    _In_  PCWSTR    FallbackPath,
    _Out_writes_(MaxChars) PWCHAR OutUniqueId,
    _In_  ULONG     MaxChars
) {
    static const WCHAR hexDigits[] = L"0123456789ABCDEF";
    UCHAR rawBuf[256];
    PMOUNTDEV_UNIQUE_ID uid = (PMOUNTDEV_UNIQUE_ID)rawBuf;
    WDF_MEMORY_DESCRIPTOR outDesc;
    WDFIOTARGET target;
    NTSTATUS status;

    if (!OutUniqueId || MaxChars < 16) {
        return STATUS_INVALID_PARAMETER;
    }
    OutUniqueId[0] = L'\0';

    target = WdfDeviceGetIoTarget(Device);
    RtlZeroMemory(rawBuf, sizeof(rawBuf));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, rawBuf, sizeof(rawBuf));

    status = WdfIoTargetSendIoctlSynchronously(
        target,
        NULL,
        IOCTL_MOUNTDEV_QUERY_UNIQUE_ID,
        NULL,
        &outDesc,
        NULL,
        NULL
    );

    if (NT_SUCCESS(status) && uid->UniqueIdLength > 0 &&
        uid->UniqueIdLength <= (sizeof(rawBuf) - FIELD_OFFSET(MOUNTDEV_UNIQUE_ID, UniqueId))) {
        ULONG pos = 0;
        ULONG i;
        OutUniqueId[pos++] = L'V';
        OutUniqueId[pos++] = L'O';
        OutUniqueId[pos++] = L'L';
        OutUniqueId[pos++] = L'_';

        for (i = 0; i < uid->UniqueIdLength && (pos + 2) < MaxChars; ++i) {
            UCHAR b = uid->UniqueId[i];
            OutUniqueId[pos++] = hexDigits[(b >> 4) & 0x0F];
            OutUniqueId[pos++] = hexDigits[b & 0x0F];
        }
        OutUniqueId[pos] = L'\0';
        return STATUS_SUCCESS;
    }

    /* Fallback: sanitize NT path into a registry-safe key name */
    if (FallbackPath && FallbackPath[0] != L'\0') {
        ULONG pos = 0;
        ULONG i;
        for (i = 0; FallbackPath[i] != L'\0' && (pos + 1) < MaxChars; ++i) {
            WCHAR c = FallbackPath[i];
            OutUniqueId[pos++] = (c == L'\\' || c == L':' || c == L'/') ? L'_' : c;
        }
        OutUniqueId[pos] = L'\0';
        return STATUS_SUCCESS;
    }

    return STATUS_UNSUCCESSFUL;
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
    _In_  PDMC_FILTER_CONTEXT          FilterCtx,
    _In_  const dmc_ioctl_create_req_t *Req,
    _Out_ dmc_ioctl_create_resp_t      *Resp
) {
    NTSTATUS status;
    ULONGLONG originSize = 0;
    ULONG originSector = 512;
    dmc_config_t cfg;
    dmc_status_t dmcSt;
    dmc_stats_t stats;
    HANDLE threadHandle = NULL;
    BOOLEAN persisted = FALSE;

    KeWaitForSingleObject(&FilterCtx->LifecycleLock, Executive, KernelMode, FALSE, NULL);

    if (InterlockedCompareExchange(&FilterCtx->IoState, 0, 0) != DMC_IO_PASSTHROUGH) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    /* Never attach a cache to volumes hosting pagefile/hiberfile/crashdump/boot files */
    if (InterlockedCompareExchange(&FilterCtx->SpecialFileCount, 0, 0) > 0) {
        dmc_pal_log(DMC_LOG_WARN,
                    "Refusing to attach cache to protected boot/paging/hibernation/dump volume #%u",
                    FilterCtx->InstanceId);
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return STATUS_NOT_SUPPORTED;
    }

    /* 1. Prepare local origin WDFIOTARGET (the lower volume stack) */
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

    /* 4. Quiesce in-flight pass-through I/O so no stale write races cache activation */
    KeClearEvent(&FilterCtx->TransitionDoneEvent);
    InterlockedExchange(&FilterCtx->IoState, DMC_IO_TRANSITIONING);
    ExWaitForRundownProtectionRelease(&FilterCtx->PassThroughRundown);

    /* Ensure all prior pass-through writes on origin are durable before caching begins */
    if (FilterCtx->OriginBdev.ops->flush) {
        (void)FilterCtx->OriginBdev.ops->flush(FilterCtx->OriginBdev.ctx);
    }

    /* 5. Start background writeback & checkpoint thread */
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
        ExReInitializeRundownProtection(&FilterCtx->PassThroughRundown);
        InterlockedExchange(&FilterCtx->IoState, DMC_IO_PASSTHROUGH);
        KeSetEvent(&FilterCtx->TransitionDoneEvent, IO_NO_INCREMENT, FALSE);
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return status;
    }

    (void)RtlStringCchCopyW(FilterCtx->CacheDevicePath, DMC_MAX_PATH_CHARS, (PCWSTR)Req->cache_device_path);
    (void)RtlStringCchCopyW(FilterCtx->MetaDevicePath, DMC_MAX_PATH_CHARS, (PCWSTR)Req->meta_device_path);

    /* 6. Optionally persist binding in Registry for boot-time auto-reattach */
    if ((Req->flags & DMC_CREATE_FLAG_PERSIST) != 0U) {
        DMC_PERSISTED_BINDING b;
        RtlZeroMemory(&b, sizeof(b));
        b.BlockSize = cfg.block_size;
        b.Mode = (ULONG)cfg.mode;
        b.Policy = (ULONG)cfg.policy;
        b.DirtyHighWatermark = cfg.dirty_high_watermark;
        b.SequentialThreshold = cfg.sequential_threshold;
        (void)RtlStringCchCopyW(b.CacheDevicePath, DMC_MAX_PATH_CHARS, FilterCtx->CacheDevicePath);
        (void)RtlStringCchCopyW(b.MetaDevicePath, DMC_MAX_PATH_CHARS, FilterCtx->MetaDevicePath);

        if (NT_SUCCESS(DmcRegistrySaveBinding(FilterCtx->VolumeUniqueId, &b))) {
            persisted = TRUE;
        } else {
            dmc_pal_log(DMC_LOG_WARN, "Failed to save persistent registry binding for instance #%u",
                        FilterCtx->InstanceId);
        }
    }
    FilterCtx->PersistedBinding = persisted;

    /* 7. Activate cache atomically and wake any paused I/O */
    ExReInitializeRundownProtection(&FilterCtx->ActiveRundown);
    InterlockedExchange(&FilterCtx->IoState, DMC_IO_ACTIVE);
    KeSetEvent(&FilterCtx->TransitionDoneEvent, IO_NO_INCREMENT, FALSE);

    dmc_engine_get_stats(FilterCtx->Engine, &stats);
    Resp->instance_id = FilterCtx->InstanceId;
    Resp->recovered_from_crash = stats.recovered_from_crash;
    Resp->origin_blocks = stats.origin_blocks;
    Resp->cache_blocks = stats.cache_blocks;
    Resp->persisted = persisted ? 1U : 0U;

    KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);

    dmc_pal_log(DMC_LOG_INFO, "Attached winblockcache instance #%u (origin=%llu blks, cache=%u blks, mode=%u, persist=%u)",
                FilterCtx->InstanceId, (unsigned long long)stats.origin_blocks,
                stats.cache_blocks, stats.mode, (unsigned)persisted);
    return STATUS_SUCCESS;
}

/*
 * Writeback-safe live detach:
 *   1. Stop background thread while cache is STILL ACTIVE.
 *   2. Unless FORCE is set, switch engine to PASSTHROUGH while STILL ACTIVE
 *      so all dirty blocks flush coherently to origin while every concurrent
 *      read/write continues routing through dmc_engine!
 *   3. Enter DMC_IO_TRANSITIONING (pausing new I/O) and drain ActiveRundown.
 *   4. Destroy engine cleanly, close remote targets, remove registry binding.
 *   5. Flip to DMC_IO_PASSTHROUGH and resume paused I/O.
 */
NTSTATUS DmcDetachCacheFromFilter(
    _In_ PDMC_FILTER_CONTEXT FilterCtx,
    _In_ ULONG               DestroyFlags
) {
    BOOLEAN force = ((DestroyFlags & DMC_DESTROY_FLAG_FORCE) != 0U) ? TRUE : FALSE;
    BOOLEAN keepBinding = ((DestroyFlags & DMC_DESTROY_FLAG_KEEP_BINDING) != 0U) ? TRUE : FALSE;

    KeWaitForSingleObject(&FilterCtx->LifecycleLock, Executive, KernelMode, FALSE, NULL);

    if (InterlockedCompareExchange(&FilterCtx->IoState, 0, 0) != DMC_IO_ACTIVE) {
        KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    /* 1. Stop background writeback thread cleanly */
    if (FilterCtx->BgThreadObj) {
        KeSetEvent(&FilterCtx->BgStopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(FilterCtx->BgThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(FilterCtx->BgThreadObj);
        FilterCtx->BgThreadObj = NULL;
    }

    /*
     * 2. Flush all dirty blocks to origin WHILE STILL INTERCEPTING I/O so no
     *    caller can read stale origin blocks or overwrite flushed data!
     */
    if (!force && FilterCtx->Engine) {
        dmc_status_t st = dmc_engine_set_mode(FilterCtx->Engine, DMC_MODE_PASSTHROUGH);
        if (st != DMC_OK) {
            dmc_pal_log(DMC_LOG_ERROR,
                        "Failed to flush dirty blocks before detaching instance #%u (dmc_status=%d)",
                        FilterCtx->InstanceId, (int)st);
            KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);
            return STATUS_IO_DEVICE_ERROR;
        }
    }

    /* 3. Pause new I/Os and wait for all in-flight cached I/Os to drain */
    KeClearEvent(&FilterCtx->TransitionDoneEvent);
    InterlockedExchange(&FilterCtx->IoState, DMC_IO_TRANSITIONING);
    ExWaitForRundownProtectionRelease(&FilterCtx->ActiveRundown);

    /* 4. Tear down engine & remote targets with zero concurrent I/O */
    if (FilterCtx->Engine) {
        if (!force) {
            (void)dmc_engine_writeback_batch(FilterCtx->Engine, 0U, NULL);
        }
        (void)dmc_engine_destroy(FilterCtx->Engine, force ? DMC_FALSE : DMC_TRUE);
        FilterCtx->Engine = NULL;
    }

    close_remote_bdev_target(&FilterCtx->MetaCtx);
    close_remote_bdev_target(&FilterCtx->CacheCtx);
    FilterCtx->CacheDevicePath[0] = L'\0';
    FilterCtx->MetaDevicePath[0] = L'\0';

    if (!keepBinding && FilterCtx->PersistedBinding) {
        (VOID)DmcRegistryDeleteBinding(FilterCtx->VolumeUniqueId);
        FilterCtx->PersistedBinding = FALSE;
    }

    /* 5. Re-arm pass-through rundown, switch to PASSTHROUGH, and wake paused I/O */
    ExReInitializeRundownProtection(&FilterCtx->PassThroughRundown);
    InterlockedExchange(&FilterCtx->IoState, DMC_IO_PASSTHROUGH);
    KeSetEvent(&FilterCtx->TransitionDoneEvent, IO_NO_INCREMENT, FALSE);

    KeReleaseMutex(&FilterCtx->LifecycleLock, FALSE);

    dmc_pal_log(DMC_LOG_INFO, "Detached winblockcache instance #%u (force=%u, keepBinding=%u)",
                FilterCtx->InstanceId, (unsigned)force, (unsigned)keepBinding);
    return STATUS_SUCCESS;
}

/*
 * Invoked during PnP SelfManagedIoInit BEFORE NTFS mounts the volume.
 * Checks if a persistent binding exists for this volume's reboot-stable GUID
 * and automatically opens/recovers the cache.
 *
 * Safety rule: If a persisted WRITEBACK binding fails to open at boot (e.g.,
 * the cache SSD is missing), fail PnP start with STATUS_DEVICE_NOT_READY so
 * Windows never mounts a stale/diverged origin volume!
 */
NTSTATUS DmcTryAutoAttachOnBoot(_In_ PDMC_FILTER_CONTEXT FilterCtx) {
    DMC_PERSISTED_BINDING binding;
    dmc_ioctl_create_req_t req;
    dmc_ioctl_create_resp_t resp;
    NTSTATUS status;

    if (FilterCtx->VolumeUniqueId[0] == L'\0') {
        return STATUS_SUCCESS;
    }

    status = DmcRegistryLoadBinding(FilterCtx->VolumeUniqueId, &binding);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND || !NT_SUCCESS(status)) {
        return STATUS_SUCCESS; /* No persistent binding configured */
    }

    RtlZeroMemory(&req, sizeof(req));
    req.abi_version = DMC_IOCTL_ABI_VERSION;
    req.block_size = binding.BlockSize;
    req.mode = binding.Mode;
    req.policy = binding.Policy;
    req.format_metadata = 0U; /* Always open/recover existing metadata on boot */
    req.dirty_high_watermark = binding.DirtyHighWatermark;
    req.sequential_threshold = binding.SequentialThreshold;
    req.flags = DMC_CREATE_FLAG_PERSIST;
    (void)RtlStringCchCopyW((PWSTR)req.origin_device_path, DMC_MAX_PATH_CHARS, FilterCtx->OriginDevicePath);
    (void)RtlStringCchCopyW((PWSTR)req.cache_device_path, DMC_MAX_PATH_CHARS, binding.CacheDevicePath);
    (void)RtlStringCchCopyW((PWSTR)req.meta_device_path, DMC_MAX_PATH_CHARS, binding.MetaDevicePath);

    status = DmcAttachCacheToFilter(FilterCtx, &req, &resp);
    if (!NT_SUCCESS(status)) {
        if (binding.Mode == DMC_MODE_WRITEBACK) {
            dmc_pal_log(DMC_LOG_ERROR,
                        "CRITICAL: Persistent WRITEBACK cache failed to auto-attach at boot (0x%08x); blocking origin mount to prevent data corruption",
                        (unsigned)status);
            return STATUS_DEVICE_NOT_READY;
        }
        dmc_pal_log(DMC_LOG_WARN,
                    "Persistent non-writeback cache failed to auto-attach at boot (0x%08x); falling back to passthrough",
                    (unsigned)status);
        return STATUS_SUCCESS;
    }

    dmc_pal_log(DMC_LOG_INFO, "Auto-attached persistent cache on boot for instance #%u (crash_recovered=%u)",
                resp.instance_id, resp.recovered_from_crash);
    return STATUS_SUCCESS;
}

VOID DmcFilterCleanupAll(_In_ PDMC_FILTER_CONTEXT FilterCtx) {
    if (InterlockedCompareExchange(&FilterCtx->IoState, 0, 0) == DMC_IO_ACTIVE) {
        /* Preserve registry binding across normal system shutdown/reboot! */
        (VOID)DmcDetachCacheFromFilter(FilterCtx, DMC_DESTROY_FLAG_KEEP_BINDING);
    }

    KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
    if (!IsListEmpty(&FilterCtx->ListEntry)) {
        RemoveEntryList(&FilterCtx->ListEntry);
        InitializeListHead(&FilterCtx->ListEntry);
    }
    KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);
}
