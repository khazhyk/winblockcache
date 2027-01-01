/*
 * winblockcache - Coherent KMDF Storage I/O Queue & Background Writeback Thread
 *
 * Implements a 3-state race-free I/O gate using EX_RUNDOWN_REF + TransitionDoneEvent:
 *   - DMC_IO_PASSTHROUGH   : Acquires PassThroughRundown and forwards to lower volume
 *                            with a lightweight completion callback so live attach
 *                            waits for every in-flight pass-through write before
 *                            activating the cache.
 *   - DMC_IO_ACTIVE        : Acquires ActiveRundown and routes Read/Write/Flush/TRIM
 *                            into dmc_engine (inline at PASSIVE_LEVEL, or via
 *                            WDFWORKITEM if arriving at DISPATCH_LEVEL).
 *   - DMC_IO_TRANSITIONING : Pauses new I/O on TransitionDoneEvent until live attach
 *                            or writeback-flushed detach completes (never leaks
 *                            requests around dirty cache blocks!).
 */

#include "driver.h"

VOID DmcForwardRequestForget(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request) {
    WDF_REQUEST_SEND_OPTIONS options;
    WDFIOTARGET target = WdfDeviceGetIoTarget(Device);

    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
    if (!WdfRequestSend(Request, target, &options)) {
        NTSTATUS status = WdfRequestGetStatus(Request);
        WdfRequestComplete(Request, status);
    }
}

static EVT_WDF_REQUEST_COMPLETION_ROUTINE dmc_passthrough_completion;
static EVT_WDF_WORKITEM                   dmc_io_workitem_cb;

static VOID dmc_passthrough_completion(
    _In_ WDFREQUEST                     Request,
    _In_ WDFIOTARGET                    Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT                     Context
) {
    PDMC_FILTER_CONTEXT ctx = (PDMC_FILTER_CONTEXT)Context;
    UNREFERENCED_PARAMETER(Target);

    ExReleaseRundownProtection(&ctx->PassThroughRundown);
    WdfRequestCompleteWithInformation(Request, Params->IoStatus.Status, Params->IoStatus.Information);
}

static VOID forward_passthrough_tracked(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request
) {
    WDFIOTARGET target = WdfDeviceGetIoTarget(Ctx->Device);

    WdfRequestFormatRequestUsingCurrentType(Request);
    WdfRequestSetCompletionRoutine(Request, dmc_passthrough_completion, Ctx);

    if (!WdfRequestSend(Request, target, WDF_NO_SEND_OPTIONS)) {
        NTSTATUS status = WdfRequestGetStatus(Request);
        ExReleaseRundownProtection(&Ctx->PassThroughRundown);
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

/* Executes a Read/Write/TRIM request at PASSIVE_LEVEL while holding ActiveRundown */
static VOID execute_cached_request_passive(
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
            ExReleaseRundownProtection(&Ctx->ActiveRundown);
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
            ExReleaseRundownProtection(&Ctx->ActiveRundown);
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
            ExReleaseRundownProtection(&Ctx->ActiveRundown);
            DmcForwardRequestForget(Ctx->Device, Request);
            return;
        }
    } else {
        ExReleaseRundownProtection(&Ctx->ActiveRundown);
        DmcForwardRequestForget(Ctx->Device, Request);
        return;
    }

    ExReleaseRundownProtection(&Ctx->ActiveRundown);
}

static VOID route_request(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request,
    _In_ UCHAR               MajorFunction,
    _In_ ULONG               IoControlCode
);

static VOID dmc_io_workitem_cb(_In_ WDFWORKITEM WorkItem) {
    PDMC_IO_WORKITEM_CTX wctx = DmcGetWorkItemContext(WorkItem);
    PDMC_FILTER_CONTEXT ctx = wctx->FilterCtx;
    WDFREQUEST req = wctx->Request;
    UCHAR major = wctx->MajorFunction;
    ULONG ioctl = wctx->IoControlCode;
    BOOLEAN hasActive = wctx->HasActiveRundown;

    WdfObjectDelete(WorkItem);

    if (hasActive) {
        execute_cached_request_passive(ctx, req, major, ioctl);
    } else {
        /* Wait for state transition to finish, then route cleanly at PASSIVE_LEVEL */
        KeWaitForSingleObject(&ctx->TransitionDoneEvent, Executive, KernelMode, FALSE, NULL);
        route_request(ctx, req, major, ioctl);
    }
}

static VOID defer_to_workitem(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request,
    _In_ UCHAR               MajorFunction,
    _In_ ULONG               IoControlCode,
    _In_ BOOLEAN             HasActiveRundown
) {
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
        if (HasActiveRundown) {
            ExReleaseRundownProtection(&Ctx->ActiveRundown);
        }
        WdfRequestComplete(Request, status);
        return;
    }

    {
        PDMC_IO_WORKITEM_CTX wctx = DmcGetWorkItemContext(workItem);
        wctx->FilterCtx = Ctx;
        wctx->Request = Request;
        wctx->MajorFunction = MajorFunction;
        wctx->IoControlCode = IoControlCode;
        wctx->HasActiveRundown = HasActiveRundown;
    }
    WdfWorkItemEnqueue(workItem);
}

/* Central race-free I/O router handling PASSTHROUGH, ACTIVE, and TRANSITIONING */
static VOID route_request(
    _In_ PDMC_FILTER_CONTEXT Ctx,
    _In_ WDFREQUEST          Request,
    _In_ UCHAR               MajorFunction,
    _In_ ULONG               IoControlCode
) {
    for (;;) {
        LONG state = InterlockedCompareExchange(&Ctx->IoState, 0, 0);

        if (state == DMC_IO_PASSTHROUGH) {
            if (ExAcquireRundownProtection(&Ctx->PassThroughRundown)) {
                if (InterlockedCompareExchange(&Ctx->IoState, 0, 0) == DMC_IO_PASSTHROUGH) {
                    forward_passthrough_tracked(Ctx, Request);
                    return;
                }
                ExReleaseRundownProtection(&Ctx->PassThroughRundown);
            }
        } else if (state == DMC_IO_ACTIVE) {
            if (ExAcquireRundownProtection(&Ctx->ActiveRundown)) {
                if (InterlockedCompareExchange(&Ctx->IoState, 0, 0) == DMC_IO_ACTIVE) {
                    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                        execute_cached_request_passive(Ctx, Request, MajorFunction, IoControlCode);
                    } else {
                        defer_to_workitem(Ctx, Request, MajorFunction, IoControlCode, TRUE);
                    }
                    return;
                }
                ExReleaseRundownProtection(&Ctx->ActiveRundown);
            }
        }

        /* State is TRANSITIONING (or rundown just closed): wait and retry */
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            KeWaitForSingleObject(&Ctx->TransitionDoneEvent, Executive, KernelMode, FALSE, NULL);
        } else {
            defer_to_workitem(Ctx, Request, MajorFunction, IoControlCode, FALSE);
            return;
        }
    }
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

    route_request(ctx, Request, IRP_MJ_READ, 0);
}

VOID DmcEvtIoWrite(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     Length
) {
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDMC_FILTER_CONTEXT ctx = DmcGetFilterContext(device);
    UNREFERENCED_PARAMETER(Length);

    route_request(ctx, Request, IRP_MJ_WRITE, 0);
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

    if (IoControlCode == IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES) {
        route_request(ctx, Request, IRP_MJ_DEVICE_CONTROL, IoControlCode);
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

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        for (;;) {
            LONG state = InterlockedCompareExchange(&ctx->IoState, 0, 0);
            if (state == DMC_IO_ACTIVE) {
                if (ExAcquireRundownProtection(&ctx->ActiveRundown)) {
                    if (InterlockedCompareExchange(&ctx->IoState, 0, 0) == DMC_IO_ACTIVE) {
                        dmc_status_t dmcSt = dmc_engine_flush(ctx->Engine);
                        NTSTATUS st = dmc_status_to_nt(dmcSt);
                        ExReleaseRundownProtection(&ctx->ActiveRundown);

                        Irp->IoStatus.Status = st;
                        Irp->IoStatus.Information = 0;
                        IoCompleteRequest(Irp, IO_NO_INCREMENT);
                        return st;
                    }
                    ExReleaseRundownProtection(&ctx->ActiveRundown);
                }
            } else if (state == DMC_IO_PASSTHROUGH) {
                break;
            }
            KeWaitForSingleObject(&ctx->TransitionDoneEvent, Executive, KernelMode, FALSE, NULL);
        }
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

    /* 1-second periodic writeback / checkpoint interval */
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
            break;
        }
        if (st == STATUS_WAIT_1) {
            KeClearEvent(&ctx->BgWakeEvent);
        }

        if (InterlockedCompareExchange(&ctx->IoState, 0, 0) == DMC_IO_ACTIVE &&
            ExAcquireRundownProtection(&ctx->ActiveRundown)) {
            if (InterlockedCompareExchange(&ctx->IoState, 0, 0) == DMC_IO_ACTIVE && ctx->Engine) {
                dmc_stats_t stats;
                if (dmc_engine_get_stats(ctx->Engine, &stats) == DMC_OK) {
                    if (stats.dirty_blocks > 0U &&
                        (stats.policy == DMC_POLICY_CLEANER || stats.mode == DMC_MODE_WRITEBACK)) {
                        dmc_u32 batch = (stats.policy == DMC_POLICY_CLEANER) ? 32U : 8U;
                        (void)dmc_engine_writeback_batch(ctx->Engine, batch, NULL);
                    }
                }
            }
            ExReleaseRundownProtection(&ctx->ActiveRundown);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}
