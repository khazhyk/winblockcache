/*
 * winblockcache - Windows KMDF Storage I/O Queue & Background Writeback Thread
 *
 * Intercepts IRP_MJ_READ, IRP_MJ_WRITE, IRP_MJ_FLUSH_BUFFERS, and TRIM
 * (IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES) on filtered volumes.
 *
 * Key Windows Kernel Safety Guarantees:
 *   - Unbound volumes use WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET (zero overhead).
 *   - Bound volumes increment InFlightIo under an active check so detach drains
 *     cleanly without use-after-free.
 *   - Requests arriving at IRQL > PASSIVE_LEVEL (e.g. DISPATCH_LEVEL from paging
 *     or completion paths) are deferred to a WDFWORKITEM running at PASSIVE_LEVEL.
 */

#include "driver.h"

static BOOLEAN enter_cached_io(_In_ PDMC_FILTER_CONTEXT Ctx) {
    if (InterlockedCompareExchange(&Ctx->CacheActive, 0, 0) == 0) {
        return FALSE;
    }
    InterlockedIncrement(&Ctx->InFlightIo);
    /* Re-check after increment to close the detach race window */
    if (InterlockedCompareExchange(&Ctx->CacheActive, 0, 0) == 0) {
        if (InterlockedDecrement(&Ctx->InFlightIo) == 0) {
            KeSetEvent(&Ctx->DrainEvent, IO_NO_INCREMENT, FALSE);
        }
        return FALSE;
    }
    return TRUE;
}

static VOID leave_cached_io(_In_ PDMC_FILTER_CONTEXT Ctx) {
    if (InterlockedDecrement(&Ctx->InFlightIo) == 0) {
        if (InterlockedCompareExchange(&Ctx->CacheActive, 0, 0) == 0) {
            KeSetEvent(&Ctx->DrainEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

VOID DmcForwardRequestForget(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request) {
    WDF_REQUEST_SEND_OPTIONS options;
    WDFIOTARGET target = WdfDeviceGetIoTarget(Device);

    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
    if (!WdfRequestSend(Request, target, &options)) {
        NTSTATUS status = WdfRequestGetStatus(Request);
        WdfRequestComplete(Request, status);
    }
}

static NTSTATUS dmc_status_to_nt(dmc_status_t st) {
    switch (st) {
    case DMC_OK:             return STATUS_SUCCESS;
    case DMC_ERR_INVALID:    return STATUS_INVALID_PARAMETER;
    case DMC_ERR_NOMEM:      return STATUS_INSUFFICIENT_RESOURCES;
    case DMC_ERR_NO_SPACE:   return STATUS_DISK_FULL;
    case DMC_ERR_CORRUPT:    return STATUS_DISK_CORRUPT_ERROR;
    case DMC_ERR_NOT_FOUND:  return STATUS_NOT_FOUND;
    case DMC_ERR_BUSY:       return STATUS_DEVICE_BUSY;
    default:                 return STATUS_IO_DEVICE_ERROR;
    }
}

/* Executes a Read/Write/TRIM request at PASSIVE_LEVEL against dmc_engine */
static VOID execute_request_passive(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request,
    _In_ UCHAR               MajorFunction,
    _In_ ULONG               IoControlCode
) {
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    if (MajorFunction == IRP_MJ_READ) {
        PVOID outBuf = NULL;
        size_t len = params.Parameters.Read.Length;
        ULONGLONG offset = (ULONGLONG)params.Parameters.Read.DeviceOffset;

        if (len == 0) {
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
            leave_cached_io(Ctx);
            return;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, len, &outBuf, NULL);
        if (NT_SUCCESS(status)) {
            dmc_status_t dmcSt = dmc_engine_read(Ctx->Engine, offset, outBuf, len);
            status = dmc_status_to_nt(dmcSt);
            if (NT_SUCCESS(status)) {
                info = len;
            }
        }
        WdfRequestCompleteWithInformation(Request, status, info);
    } else if (MajorFunction == IRP_MJ_WRITE) {
        PVOID inBuf = NULL;
        size_t len = params.Parameters.Write.Length;
        ULONGLONG offset = (ULONGLONG)params.Parameters.Write.DeviceOffset;

        if (len == 0) {
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
            leave_cached_io(Ctx);
            return;
        }
        status = WdfRequestRetrieveInputBuffer(Request, len, &inBuf, NULL);
        if (NT_SUCCESS(status)) {
            dmc_status_t dmcSt = dmc_engine_write(Ctx->Engine, offset, inBuf, len);
            status = dmc_status_to_nt(dmcSt);
            if (NT_SUCCESS(status)) {
                info = len;
            }
        }
        WdfRequestCompleteWithInformation(Request, status, info);
    } else if (MajorFunction == IRP_MJ_DEVICE_CONTROL &&
               IoControlCode == IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES) {
        PDEVICE_MANAGE_DATA_SET_ATTRIBUTES dsm = NULL;
        size_t inLen = 0;
        status = WdfRequestRetrieveInputBuffer(
            Request,
            sizeof(DEVICE_MANAGE_DATA_SET_ATTRIBUTES),
            (PVOID *)&dsm,
            &inLen
        );
        if (NT_SUCCESS(status) && dsm->Action == DeviceDsmAction_Trim &&
            dsm->DataSetRangesLength >= sizeof(DEVICE_DATA_SET_RANGE) &&
            dsm->DataSetRangesOffset + dsm->DataSetRangesLength <= inLen) {
            PDEVICE_DATA_SET_RANGE ranges =
                (PDEVICE_DATA_SET_RANGE)((PUCHAR)dsm + dsm->DataSetRangesOffset);
            ULONG count = dsm->DataSetRangesLength / sizeof(DEVICE_DATA_SET_RANGE);
            ULONG i;
            for (i = 0; i < count; ++i) {
                (void)dmc_engine_discard(
                    Ctx->Engine,
                    (dmc_u64)ranges[i].StartingOffset,
                    (dmc_size_t)ranges[i].LengthInBytes
                );
            }
            WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
        } else {
            /* Non-TRIM DSM request: pass straight down */
            leave_cached_io(Ctx);
            DmcForwardRequestForget(Ctx->Device, Request);
            return;
        }
    } else {
        leave_cached_io(Ctx);
        DmcForwardRequestForget(Ctx->Device, Request);
        return;
    }

    leave_cached_io(Ctx);
}

static VOID dmc_io_workitem_cb(_In_ WDFWORKITEM WorkItem) {
    PDMC_IO_WORKITEM_CTX wctx = DmcGetWorkItemContext(WorkItem);
    execute_request_passive(wctx->FilterCtx, wctx->Request, wctx->MajorFunction, wctx->IoControlCode);
    WdfObjectDelete(WorkItem);
}

static VOID dispatch_or_defer(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request,
    _In_ UCHAR               MajorFunction,
    _In_ ULONG               IoControlCode
) {
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        execute_request_passive(Ctx, Request, MajorFunction, IoControlCode);
        return;
    }

    /* Elevated IRQL (e.g., DISPATCH_LEVEL): defer to a PASSIVE_LEVEL WDFWORKITEM */
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_WORKITEM_CONFIG wiCfg;
    WDFWORKITEM workItem = NULL;
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DMC_IO_WORKITEM_CTX);
    attrs.ParentObject = Ctx->Device;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, dmc_io_workitem_cb);
    wiCfg.AutomaticSerialization = FALSE;

    status = WdfWorkItemCreate(&wiCfg, &attrs, &workItem);
    if (!NT_SUCCESS(status)) {
        leave_cached_io(Ctx);
        WdfRequestComplete(Request, status);
        return;
    }

    {
        PDMC_IO_WORKITEM_CTX wctx = DmcGetWorkItemContext(workItem);
        wctx->FilterCtx = Ctx;
        wctx->Request = Request;
        wctx->MajorFunction = MajorFunction;
        wctx->IoControlCode = IoControlCode;
    }
    WdfWorkItemEnqueue(workItem);
}

/* ---------- WDF Queue Callbacks ---------- */

VOID DmcEvtIoRead(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     Length
) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(device);
    UNREFERENCED_PARAMETER(Length);

    if (!enter_cached_io(ctx)) {
        DmcForwardRequestForget(device, Request);
        return;
    }
    dispatch_or_defer(ctx, Request, IRP_MJ_READ, 0);
}

VOID DmcEvtIoWrite(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     Length
) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(device);
    UNREFERENCED_PARAMETER(Length);

    if (!enter_cached_io(ctx)) {
        DmcForwardRequestForget(device, Request);
        return;
    }
    dispatch_or_defer(ctx, Request, IRP_MJ_WRITE, 0);
}

VOID DmcEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(device);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES && enter_cached_io(ctx)) {
        dispatch_or_defer(ctx, Request, IRP_MJ_DEVICE_CONTROL, IoControlCode);
        return;
    }

    DmcForwardRequestForget(device, Request);
}

/* WDM preprocess hook for IRP_MJ_FLUSH_BUFFERS (durability barrier) */
NTSTATUS DmcEvtPreprocessFlush(
    _In_ WDFDEVICE Device,
    _Inout_ PIRP   Irp
) {
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(Device);

    if (KeGetCurrentIrql() == PASSIVE_LEVEL && enter_cached_io(ctx)) {
        dmc_status_t dmcSt = dmc_engine_flush(ctx->Engine);
        NTSTATUS st = dmc_status_to_nt(dmcSt);
        leave_cached_io(ctx);

        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

/* ---------- Per-Volume Background Writeback & Checkpoint Thread ---------- */

VOID DmcBgWritebackThreadRoutine(_In_ PVOID StartContext) {
    PDMC_FILTER_CONTEXT ctx = (PDMC_FILTER_CONTEXT)StartContext;
    PVOID waitObjects[2];
    LARGE_INTEGER timeout;

    waitObjects[0] = &ctx->BgStopEvent;
    waitObjects[1] = &ctx->BgWakeEvent;

    /* 1-second periodic writeback / checkpoint interval (negative = relative 100ns units) */
    timeout.QuadPart = -10000000LL;

    for (;;) {
        NTSTATUS st = KeWaitForMultipleObjects(
            2,
            waitObjects,
            WaitAny,
            Executive,
            KernelMode,
            FALSE,
            &timeout,
            NULL
        );

        if (st == STATUS_WAIT_0) {
            /* Stop requested */
            break;
        }
        if (st == STATUS_WAIT_1) {
            KeClearEvent(&ctx->BgWakeEvent);
        }

        if (enter_cached_io(ctx)) {
            dmc_stats_t stats;
            if (dmc_engine_get_stats(ctx->Engine, &stats) == DMC_OK) {
                if (stats.dirty_blocks > 0U &&
                    (stats.policy == DMC_POLICY_CLEANER || stats.mode == DMC_MODE_WRITEBACK)) {
                    dmc_u32 batch = (stats.policy == DMC_POLICY_CLEANER) ? 32U : 8U;
                    (void)dmc_engine_writeback_batch(ctx->Engine, batch, NULL);
                }
            }
            leave_cached_io(ctx);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}
