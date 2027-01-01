/*
 * winblockcache - Windows KMDF Driver Entry, Filter Attachment,
 *                 Boot/Paging Volume Protection & Control Device
 *
 * Exposes \\.\WinBlockCacheCtl to winblockcachectl.exe while attaching as a
 * Volume Upper Filter driver to intercept block I/O on bound volumes.
 */

#include "driver.h"
#include <ntstrsafe.h>

DMC_GLOBAL_STATE g_DmcGlobal;

static PDMC_FILTER_CONTEXT find_filter_by_id_locked(_In_ ULONG InstanceId) {
    PLIST_ENTRY entry;
    for (entry = g_DmcGlobal.FilterListHead.Flink;
         entry != &g_DmcGlobal.FilterListHead;
         entry = entry->Flink) {
        PDMC_FILTER_CONTEXT ctx = CONTAINING_RECORD(entry, DMC_FILTER_CONTEXT, ListEntry);
        if (ctx->InstanceId == InstanceId) {
            return ctx;
        }
    }
    return NULL;
}

static PDMC_FILTER_CONTEXT find_filter_by_path_or_id_locked(_In_ PCWSTR TargetStr) {
    PLIST_ENTRY entry;
    UNICODE_STRING target;
    RtlInitUnicodeString(&target, TargetStr);

    for (entry = g_DmcGlobal.FilterListHead.Flink;
         entry != &g_DmcGlobal.FilterListHead;
         entry = entry->Flink) {
        PDMC_FILTER_CONTEXT ctx = CONTAINING_RECORD(entry, DMC_FILTER_CONTEXT, ListEntry);
        UNICODE_STRING curPath;
        UNICODE_STRING curUid;
        RtlInitUnicodeString(&curPath, ctx->OriginDevicePath);
        RtlInitUnicodeString(&curUid, ctx->VolumeUniqueId);
        if (RtlEqualUnicodeString(&target, &curPath, TRUE) ||
            RtlEqualUnicodeString(&target, &curUid, TRUE)) {
            return ctx;
        }
    }
    return NULL;
}

/* ---------- Control Device IOCTL Dispatcher ---------- */

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL        dmc_ctl_evt_ioctl;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP            dmc_evt_filter_context_cleanup;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT       dmc_evt_self_managed_io_init;
static EVT_WDF_DEVICE_SELF_MANAGED_IO_FLUSH      dmc_evt_self_managed_io_flush;
static EVT_WDF_DEVICE_USAGE_NOTIFICATION_EX      dmc_evt_usage_notification_ex;

static VOID dmc_ctl_evt_ioctl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
) {
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_DMC_CREATE_CACHE: {
        dmc_ioctl_create_req_t *req = NULL;
        dmc_ioctl_create_resp_t *resp = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        }
        if (NT_SUCCESS(status)) {
            if (req->abi_version != DMC_IOCTL_ABI_VERSION) {
                status = STATUS_REVISION_MISMATCH;
            } else {
                req->origin_device_path[DMC_MAX_PATH_CHARS - 1] = 0;
                req->cache_device_path[DMC_MAX_PATH_CHARS - 1] = 0;
                req->meta_device_path[DMC_MAX_PATH_CHARS - 1] = 0;

                KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
                ctx = find_filter_by_path_or_id_locked((PCWSTR)req->origin_device_path);
                if (ctx) {
                    WdfObjectReference(ctx->Device);
                }
                KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

                if (!ctx) {
                    status = STATUS_OBJECT_NAME_NOT_FOUND;
                } else {
                    status = DmcAttachCacheToFilter(ctx, req, resp);
                    if (NT_SUCCESS(status)) {
                        info = sizeof(*resp);
                    }
                    WdfObjectDereference(ctx->Device);
                }
            }
        }
        break;
    }

    case IOCTL_DMC_DESTROY_CACHE: {
        dmc_ioctl_destroy_req_t *req = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            ctx = find_filter_by_id_locked(req->instance_id);
            if (ctx) {
                WdfObjectReference(ctx->Device);
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

            if (!ctx) {
                status = STATUS_NOT_FOUND;
            } else {
                status = DmcDetachCacheFromFilter(ctx, req->flags);
                WdfObjectDereference(ctx->Device);
            }
        }
        break;
    }

    case IOCTL_DMC_QUERY_STATUS: {
        dmc_ioctl_status_req_t *req = NULL;
        dmc_ioctl_status_resp_t *resp = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        }
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            ctx = find_filter_by_id_locked(req->instance_id);
            if (ctx) {
                WdfObjectReference(ctx->Device);
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

            if (!ctx) {
                status = STATUS_NOT_FOUND;
            } else {
                RtlZeroMemory(resp, sizeof(*resp));
                KeWaitForSingleObject(&ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
                resp->instance_id = ctx->InstanceId;
                resp->active = (InterlockedCompareExchange(&ctx->IoState, 0, 0) == DMC_IO_ACTIVE) ? 1U : 0U;
                resp->is_protected_volume = (InterlockedCompareExchange(&ctx->SpecialFileCount, 0, 0) > 0) ? 1U : 0U;
                resp->persisted = ctx->PersistedBinding ? 1U : 0U;
                (void)RtlStringCchCopyW((PWSTR)resp->volume_unique_id, DMC_MAX_VOLID_CHARS, ctx->VolumeUniqueId);
                (void)RtlStringCchCopyW((PWSTR)resp->origin_device_path, DMC_MAX_PATH_CHARS, ctx->OriginDevicePath);
                (void)RtlStringCchCopyW((PWSTR)resp->cache_device_path, DMC_MAX_PATH_CHARS, ctx->CacheDevicePath);
                (void)RtlStringCchCopyW((PWSTR)resp->meta_device_path, DMC_MAX_PATH_CHARS, ctx->MetaDevicePath);
                if (resp->active && ctx->Engine) {
                    (void)dmc_engine_get_stats(ctx->Engine, &resp->stats);
                }
                KeReleaseMutex(&ctx->LifecycleLock, FALSE);
                WdfObjectDereference(ctx->Device);
                status = STATUS_SUCCESS;
                info = sizeof(*resp);
            }
        }
        break;
    }

    case IOCTL_DMC_SET_MODE: {
        dmc_ioctl_set_mode_req_t *req = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            ctx = find_filter_by_id_locked(req->instance_id);
            if (ctx) {
                WdfObjectReference(ctx->Device);
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

            if (!ctx) {
                status = STATUS_NOT_FOUND;
            } else {
                KeWaitForSingleObject(&ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
                if (!ctx->Engine || InterlockedCompareExchange(&ctx->IoState, 0, 0) != DMC_IO_ACTIVE) {
                    status = STATUS_DEVICE_NOT_READY;
                } else {
                    dmc_status_t dmcSt = dmc_engine_set_mode(ctx->Engine, (dmc_mode_t)req->mode);
                    status = (dmcSt == DMC_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
                    if (NT_SUCCESS(status) && ctx->PersistedBinding) {
                        DMC_PERSISTED_BINDING b;
                        if (NT_SUCCESS(DmcRegistryLoadBinding(ctx->VolumeUniqueId, &b))) {
                            b.Mode = req->mode;
                            (VOID)DmcRegistrySaveBinding(ctx->VolumeUniqueId, &b);
                        }
                    }
                }
                KeReleaseMutex(&ctx->LifecycleLock, FALSE);
                WdfObjectDereference(ctx->Device);
            }
        }
        break;
    }

    case IOCTL_DMC_SET_POLICY: {
        dmc_ioctl_set_policy_req_t *req = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            ctx = find_filter_by_id_locked(req->instance_id);
            if (ctx) {
                WdfObjectReference(ctx->Device);
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

            if (!ctx) {
                status = STATUS_NOT_FOUND;
            } else {
                KeWaitForSingleObject(&ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
                if (!ctx->Engine || InterlockedCompareExchange(&ctx->IoState, 0, 0) != DMC_IO_ACTIVE) {
                    status = STATUS_DEVICE_NOT_READY;
                } else {
                    dmc_status_t dmcSt = dmc_engine_set_policy(ctx->Engine, (dmc_policy_type_t)req->policy);
                    status = (dmcSt == DMC_OK) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
                    if (NT_SUCCESS(status) && req->policy == DMC_POLICY_CLEANER) {
                        KeSetEvent(&ctx->BgWakeEvent, IO_NO_INCREMENT, FALSE);
                    }
                }
                KeReleaseMutex(&ctx->LifecycleLock, FALSE);
                WdfObjectDereference(ctx->Device);
            }
        }
        break;
    }

    case IOCTL_DMC_FLUSH_DIRTY: {
        dmc_ioctl_flush_req_t *req = NULL;
        dmc_ioctl_flush_resp_t *resp = NULL;
        PDMC_FILTER_CONTEXT ctx = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        }
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            ctx = find_filter_by_id_locked(req->instance_id);
            if (ctx) {
                WdfObjectReference(ctx->Device);
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

            if (!ctx) {
                status = STATUS_NOT_FOUND;
            } else {
                KeWaitForSingleObject(&ctx->LifecycleLock, Executive, KernelMode, FALSE, NULL);
                if (!ctx->Engine || InterlockedCompareExchange(&ctx->IoState, 0, 0) != DMC_IO_ACTIVE) {
                    status = STATUS_DEVICE_NOT_READY;
                } else {
                    dmc_u32 flushed = 0;
                    dmc_stats_t st;
                    dmc_status_t dmcSt = dmc_engine_writeback_batch(ctx->Engine, req->max_blocks, &flushed);
                    if (dmcSt == DMC_OK) {
                        dmc_engine_get_stats(ctx->Engine, &st);
                        resp->blocks_flushed = flushed;
                        resp->remaining_dirty = st.dirty_blocks;
                        info = sizeof(*resp);
                        status = STATUS_SUCCESS;
                    } else {
                        status = STATUS_IO_DEVICE_ERROR;
                    }
                }
                KeReleaseMutex(&ctx->LifecycleLock, FALSE);
                WdfObjectDereference(ctx->Device);
            }
        }
        break;
    }

    case IOCTL_DMC_LIST_INSTANCES: {
        dmc_ioctl_list_resp_t *resp = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (NT_SUCCESS(status)) {
            PLIST_ENTRY entry;
            RtlZeroMemory(resp, sizeof(*resp));
            KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
            for (entry = g_DmcGlobal.FilterListHead.Flink;
                 entry != &g_DmcGlobal.FilterListHead && resp->count < DMC_MAX_INSTANCES;
                 entry = entry->Flink) {
                PDMC_FILTER_CONTEXT ctx = CONTAINING_RECORD(entry, DMC_FILTER_CONTEXT, ListEntry);
                resp->instance_ids[resp->count++] = ctx->InstanceId;
            }
            KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);
            info = sizeof(*resp);
            status = STATUS_SUCCESS;
        }
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

NTSTATUS DmcCreateControlDevice(_In_ WDFDRIVER Driver) {
    PWDFDEVICE_INIT devInit = NULL;
    WDFDEVICE ctlDev = NULL;
    WDF_IO_QUEUE_CONFIG qCfg;
    UNICODE_STRING devName;
    UNICODE_STRING symLink;
    NTSTATUS status;

    devInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!devInit) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(devInit, DMC_DEVICE_TYPE);
    WdfDeviceInitSetIoType(devInit, WdfDeviceIoBuffered);

    RtlInitUnicodeString(&devName, DMC_CTL_DEVICE_NAME_W);
    status = WdfDeviceInitAssignName(devInit, &devName);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(devInit);
        return status;
    }

    status = WdfDeviceCreate(&devInit, WDF_NO_OBJECT_ATTRIBUTES, &ctlDev);
    if (!NT_SUCCESS(status)) {
        if (devInit) {
            WdfDeviceInitFree(devInit);
        }
        return status;
    }

    RtlInitUnicodeString(&symLink, DMC_CTL_DOS_NAME_W);
    status = WdfDeviceCreateSymbolicLink(ctlDev, &symLink);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDev);
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoDeviceControl = dmc_ctl_evt_ioctl;

    status = WdfIoQueueCreate(ctlDev, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctlDev);
        return status;
    }

    WdfControlFinishInitializing(ctlDev);
    g_DmcGlobal.ControlDevice = ctlDev;
    return STATUS_SUCCESS;
}

/* ---------- Filter Device PnP Attachment, Protection & Auto-Reattach ---------- */

static VOID dmc_evt_filter_context_cleanup(_In_ WDFOBJECT DeviceObject) {
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext((WDFDEVICE)DeviceObject);
    DmcFilterCleanupAll(ctx);
}

static NTSTATUS dmc_evt_self_managed_io_init(_In_ WDFDEVICE Device) {
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(Device);

    /* Query stable volume unique ID once lower target is started */
    (VOID)DmcQueryVolumeUniqueId(Device, ctx->OriginDevicePath, ctx->VolumeUniqueId, DMC_MAX_VOLID_CHARS);

    /* Auto-reattach persisted cache bindings BEFORE NTFS mounts the volume */
    return DmcTryAutoAttachOnBoot(ctx);
}

static VOID dmc_evt_self_managed_io_flush(_In_ WDFDEVICE Device) {
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(Device);
    if (InterlockedCompareExchange(&ctx->IoState, 0, 0) == DMC_IO_ACTIVE) {
        /* Flush cleanly on volume removal / shutdown while preserving registry binding */
        (VOID)DmcDetachCacheFromFilter(ctx, DMC_DESTROY_FLAG_KEEP_BINDING);
    }
}

/*
 * Tracks special-file usage (pagefile.sys, hiberfil.sys, crashdump, boot) to
 * prevent memory-manager paging deadlocks on cached volumes.
 */
static NTSTATUS dmc_evt_usage_notification_ex(
    _In_ WDFDEVICE             Device,
    _In_ WDF_SPECIAL_FILE_TYPE NotificationType,
    _In_ BOOLEAN               IsInNotificationPath
) {
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(Device);

    if (NotificationType == WdfSpecialFilePaging ||
        NotificationType == WdfSpecialFileHibernation ||
        NotificationType == WdfSpecialFileDump ||
        NotificationType == WdfSpecialFileBoot) {
        if (IsInNotificationPath) {
            if (InterlockedCompareExchange(&ctx->IoState, 0, 0) != DMC_IO_PASSTHROUGH) {
                dmc_pal_log(DMC_LOG_WARN,
                            "Blocking special-file (%u) placement on actively cached volume #%u",
                            (unsigned)NotificationType, ctx->InstanceId);
                return STATUS_ACCESS_DENIED;
            }
            InterlockedIncrement(&ctx->SpecialFileCount);
        } else {
            if (InterlockedDecrement(&ctx->SpecialFileCount) < 0) {
                InterlockedExchange(&ctx->SpecialFileCount, 0);
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS DmcEvtDriverDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
) {
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_IO_QUEUE_CONFIG qCfg;
    WDFDEVICE device = NULL;
    PDMC_FILTER_CONTEXT ctx = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    /* Configure as a storage volume upper filter */
    WdfFdoInitSetFilter(DeviceInit);

    /* Intercept IRP_MJ_FLUSH_BUFFERS so filesystem flushes commit cache metadata */
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
        DeviceInit,
        DmcEvtPreprocessFlush,
        IRP_MJ_FLUSH_BUFFERS,
        NULL,
        0
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDeviceSelfManagedIoInit = dmc_evt_self_managed_io_init;
    pnpCallbacks.EvtDeviceSelfManagedIoFlush = dmc_evt_self_managed_io_flush;
    pnpCallbacks.EvtDeviceUsageNotificationEx = dmc_evt_usage_notification_ex;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DMC_FILTER_CONTEXT);
    attrs.EvtCleanupCallback = dmc_evt_filter_context_cleanup;

    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = DmcGetFilterContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    InitializeListHead(&ctx->ListEntry);
    ctx->Device = device;
    ctx->IoState = DMC_IO_PASSTHROUGH;
    ExInitializeRundownProtection(&ctx->PassThroughRundown);
    ExInitializeRundownProtection(&ctx->ActiveRundown);
    KeInitializeEvent(&ctx->TransitionDoneEvent, NotificationEvent, TRUE);
    KeInitializeMutex(&ctx->LifecycleLock, 0);
    KeInitializeEvent(&ctx->BgStopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&ctx->BgWakeEvent, NotificationEvent, FALSE);

    (VOID)DmcQueryDeviceNtPath(device, ctx->OriginDevicePath, DMC_MAX_PATH_CHARS);

    /* Register parallel default queue for Read / Write / DeviceControl */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchParallel);
    qCfg.EvtIoRead = DmcEvtIoRead;
    qCfg.EvtIoWrite = DmcEvtIoWrite;
    qCfg.EvtIoDeviceControl = DmcEvtIoDeviceControl;

    status = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Register filter instance in global lookup table */
    KeWaitForSingleObject(&g_DmcGlobal.ListLock, Executive, KernelMode, FALSE, NULL);
    ctx->InstanceId = ++g_DmcGlobal.NextInstanceId;
    InsertTailList(&g_DmcGlobal.FilterListHead, &ctx->ListEntry);
    KeReleaseMutex(&g_DmcGlobal.ListLock, FALSE);

    return STATUS_SUCCESS;
}

VOID DmcEvtDriverContextCleanup(_In_ WDFOBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
    if (g_DmcGlobal.ControlDevice) {
        WdfObjectDelete(g_DmcGlobal.ControlDevice);
        g_DmcGlobal.ControlDevice = NULL;
    }
    dmc_pal_log(DMC_LOG_INFO, "winblockcache driver unloaded");
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
) {
    WDF_DRIVER_CONFIG drvCfg;
    WDF_OBJECT_ATTRIBUTES drvAttrs;
    WDFDRIVER driver = NULL;
    NTSTATUS status;

    RtlZeroMemory(&g_DmcGlobal, sizeof(g_DmcGlobal));
    InitializeListHead(&g_DmcGlobal.FilterListHead);
    KeInitializeMutex(&g_DmcGlobal.ListLock, 0);

    WDF_OBJECT_ATTRIBUTES_INIT(&drvAttrs);
    drvAttrs.EvtCleanupCallback = DmcEvtDriverContextCleanup;

    WDF_DRIVER_CONFIG_INIT(&drvCfg, DmcEvtDriverDeviceAdd);

    status = WdfDriverCreate(DriverObject, RegistryPath, &drvAttrs, &drvCfg, &driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    g_DmcGlobal.Driver = driver;

    status = DmcCreateControlDevice(driver);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    dmc_pal_log(DMC_LOG_INFO, "winblockcache KMDF filter driver initialized (ABI v%u)", DMC_IOCTL_ABI_VERSION);
    return STATUS_SUCCESS;
}
