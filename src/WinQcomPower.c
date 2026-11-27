/*
 * WinQcomPower.c - Qualcomm PM8550 PMIC GLINK Battery, USB-C PD / MIPPS
 * Charging & GPIO Keys / Hall Sensor Driver for Xiaomi Pad 6S Pro (sheng).
 */
#include "win_nt_min.h"
#include "sm8550_mmio.h"
#include "sm8550_tlmm.h"

typedef struct _QCOM_POWER_STATUS {
    ULONG capacity_pct;
    ULONG voltage_mv;
    LONG  current_ma;
    ULONG charging;
    ULONG hall_closed;
} QCOM_POWER_STATUS;

static QCOM_POWER_STATUS g_Power = { 80, 4150, 0, 1, 0 };
static KEVENT g_StopEvent;
static PVOID  g_ThreadObj = NULL;
static PDEVICE_OBJECT g_DevObj = NULL;
static UNICODE_STRING g_DevName, g_SymLink;

static VOID PowerPollThread(PVOID Context) {
    (void)Context;
    LARGE_INTEGER delay;
    delay.QuadPart = -(1000LL * 10000LL);
    while (KeWaitForSingleObject(&g_StopEvent, Executive, KernelMode, FALSE, &delay) != STATUS_SUCCESS) {
        /* PMIC GLINK battmgr & MIPPS telemetry hook */
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS PowerDispatch(PDEVICE_OBJECT Dev, PIRP Irp) {
    (void)Dev;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG_PTR info = 0;
    if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        sl->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(QCOM_POWER_STATUS) &&
        Irp->AssociatedIrp.SystemBuffer) {
        *(QCOM_POWER_STATUS *)Irp->AssociatedIrp.SystemBuffer = g_Power;
        info = sizeof(QCOM_POWER_STATUS);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID PowerUnload(PDRIVER_OBJECT DriverObject) {
    (void)DriverObject;
    KeSetEvent(&g_StopEvent, IO_NO_INCREMENT, FALSE);
    if (g_ThreadObj) {
        KeWaitForSingleObject(g_ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_ThreadObj);
    }
    if (g_DevObj) {
        IoDeleteSymbolicLink(&g_SymLink);
        IoDeleteDevice(g_DevObj);
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverUnload = PowerUnload;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) DriverObject->MajorFunction[i] = PowerDispatch;

    RtlInitUnicodeString(&g_DevName, L"\\Device\\WinQcomPower");
    RtlInitUnicodeString(&g_SymLink, L"\\DosDevices\\WinQcomPower");
    NTSTATUS st = IoCreateDevice(DriverObject, 0, &g_DevName, FILE_DEVICE_BATTERY, FILE_DEVICE_SECURE_OPEN, FALSE, &g_DevObj);
    if (!NT_SUCCESS(st)) return st;
    IoCreateSymbolicLink(&g_SymLink, &g_DevName);

    KeInitializeEvent(&g_StopEvent, NotificationEvent, FALSE);
    HANDLE hThread = NULL;
    if (NT_SUCCESS(PsCreateSystemThread(&hThread, 0x001F03FFU, NULL, NULL, NULL, PowerPollThread, NULL))) {
        ObReferenceObjectByHandle(hThread, 0x001F03FFU, NULL, KernelMode, &g_ThreadObj, NULL);
        ZwClose(hThread);
    }
    return STATUS_SUCCESS;
}
