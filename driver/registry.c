/*
 * winblockcache - Persistent Registry Binding Storage (Universal KMDF)
 *
 * Stores per-volume cache bindings under:
 *   HKLM\SYSTEM\CurrentControlSet\Services\WinBlockCache\Parameters\Bindings\<VolumeUniqueId>
 *
 * Used to auto-reattach persistent writeback/writethrough caches during
 * PnP SelfManagedIoInit BEFORE NTFS mounts the origin volume after a reboot
 * or unexpected power loss.
 */

#include "driver.h"
#include <ntstrsafe.h>

static NTSTATUS open_bindings_root(_In_ ACCESS_MASK Access, _In_ BOOLEAN Create, _Out_ WDFKEY *OutKey) {
    WDFKEY paramsKey = NULL;
    WDFKEY bindingsKey = NULL;
    UNICODE_STRING bindingsName;
    NTSTATUS status;

    *OutKey = NULL;

    status = WdfDriverOpenParametersRegistryKey(
        g_DmcGlobal.Driver,
        Access,
        WDF_NO_OBJECT_ATTRIBUTES,
        &paramsKey
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&bindingsName, L"Bindings");
    if (Create) {
        status = WdfRegistryCreateKey(
            paramsKey,
            &bindingsName,
            Access,
            REG_OPTION_NON_VOLATILE,
            NULL,
            WDF_NO_OBJECT_ATTRIBUTES,
            &bindingsKey
        );
    } else {
        status = WdfRegistryOpenKey(
            paramsKey,
            &bindingsName,
            Access,
            WDF_NO_OBJECT_ATTRIBUTES,
            &bindingsKey
        );
    }

    WdfRegistryClose(paramsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *OutKey = bindingsKey;
    return STATUS_SUCCESS;
}

static NTSTATUS query_reg_wide_str(
    _In_  WDFKEY Key,
    _In_  PCWSTR ValueName,
    _Out_writes_(MaxChars) PWCHAR OutBuf,
    _In_  ULONG  MaxChars
) {
    UNICODE_STRING uName;
    UNICODE_STRING uVal;
    NTSTATUS status;

    if (MaxChars < 2) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(OutBuf, MaxChars * sizeof(WCHAR));
    RtlInitUnicodeString(&uName, ValueName);

    uVal.Buffer = OutBuf;
    uVal.Length = 0;
    uVal.MaximumLength = (USHORT)((MaxChars - 1U) * sizeof(WCHAR));

    status = WdfRegistryQueryUnicodeString(Key, &uName, NULL, &uVal);
    if (NT_SUCCESS(status)) {
        OutBuf[uVal.Length / sizeof(WCHAR)] = L'\0';
    }
    return status;
}

NTSTATUS DmcRegistrySaveBinding(
    _In_ PCWSTR                       VolumeUniqueId,
    _In_ const DMC_PERSISTED_BINDING *Binding
) {
    WDFKEY bindingsKey = NULL;
    WDFKEY volKey = NULL;
    UNICODE_STRING volName;
    UNICODE_STRING valName;
    UNICODE_STRING valStr;
    NTSTATUS status;

    if (!VolumeUniqueId || VolumeUniqueId[0] == L'\0' || !Binding) {
        return STATUS_INVALID_PARAMETER;
    }

    status = open_bindings_root(KEY_ALL_ACCESS, TRUE, &bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&volName, VolumeUniqueId);
    status = WdfRegistryCreateKey(
        bindingsKey,
        &volName,
        KEY_ALL_ACCESS,
        REG_OPTION_NON_VOLATILE,
        NULL,
        WDF_NO_OBJECT_ATTRIBUTES,
        &volKey
    );
    WdfRegistryClose(bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&valName, L"CacheDevicePath");
    RtlInitUnicodeString(&valStr, Binding->CacheDevicePath);
    status = WdfRegistryAssignUnicodeString(volKey, &valName, &valStr);

    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"MetaDevicePath");
        RtlInitUnicodeString(&valStr, Binding->MetaDevicePath);
        status = WdfRegistryAssignUnicodeString(volKey, &valName, &valStr);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"BlockSize");
        status = WdfRegistryAssignULong(volKey, &valName, Binding->BlockSize);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"Mode");
        status = WdfRegistryAssignULong(volKey, &valName, Binding->Mode);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"Policy");
        status = WdfRegistryAssignULong(volKey, &valName, Binding->Policy);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"DirtyHighWatermark");
        status = WdfRegistryAssignULong(volKey, &valName, Binding->DirtyHighWatermark);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"SequentialThreshold");
        status = WdfRegistryAssignULong(volKey, &valName, Binding->SequentialThreshold);
    }

    WdfRegistryClose(volKey);
    return status;
}

NTSTATUS DmcRegistryLoadBinding(
    _In_  PCWSTR                 VolumeUniqueId,
    _Out_ PDMC_PERSISTED_BINDING OutBinding
) {
    WDFKEY bindingsKey = NULL;
    WDFKEY volKey = NULL;
    UNICODE_STRING volName;
    UNICODE_STRING valName;
    NTSTATUS status;

    if (!VolumeUniqueId || VolumeUniqueId[0] == L'\0' || !OutBinding) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(OutBinding, sizeof(*OutBinding));

    status = open_bindings_root(KEY_READ, FALSE, &bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&volName, VolumeUniqueId);
    status = WdfRegistryOpenKey(
        bindingsKey,
        &volName,
        KEY_READ,
        WDF_NO_OBJECT_ATTRIBUTES,
        &volKey
    );
    WdfRegistryClose(bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = query_reg_wide_str(volKey, L"CacheDevicePath", OutBinding->CacheDevicePath, DMC_MAX_PATH_CHARS);
    if (NT_SUCCESS(status)) {
        status = query_reg_wide_str(volKey, L"MetaDevicePath", OutBinding->MetaDevicePath, DMC_MAX_PATH_CHARS);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"BlockSize");
        status = WdfRegistryQueryULong(volKey, &valName, &OutBinding->BlockSize);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"Mode");
        status = WdfRegistryQueryULong(volKey, &valName, &OutBinding->Mode);
    }
    if (NT_SUCCESS(status)) {
        RtlInitUnicodeString(&valName, L"Policy");
        (VOID)WdfRegistryQueryULong(volKey, &valName, &OutBinding->Policy);
        RtlInitUnicodeString(&valName, L"DirtyHighWatermark");
        (VOID)WdfRegistryQueryULong(volKey, &valName, &OutBinding->DirtyHighWatermark);
        RtlInitUnicodeString(&valName, L"SequentialThreshold");
        (VOID)WdfRegistryQueryULong(volKey, &valName, &OutBinding->SequentialThreshold);
    }

    WdfRegistryClose(volKey);
    return status;
}

NTSTATUS DmcRegistryDeleteBinding(_In_ PCWSTR VolumeUniqueId) {
    WDFKEY bindingsKey = NULL;
    WDFKEY volKey = NULL;
    UNICODE_STRING volName;
    NTSTATUS status;

    if (!VolumeUniqueId || VolumeUniqueId[0] == L'\0') {
        return STATUS_INVALID_PARAMETER;
    }

    status = open_bindings_root(KEY_ALL_ACCESS, FALSE, &bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&volName, VolumeUniqueId);
    status = WdfRegistryOpenKey(
        bindingsKey,
        &volName,
        DELETE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &volKey
    );
    WdfRegistryClose(bindingsKey);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* WdfRegistryRemoveKey deletes and closes volKey */
    return WdfRegistryRemoveKey(volKey);
}
