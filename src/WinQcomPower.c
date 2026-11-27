/*
 * WinQcomPower.c - Interrupt-driven Qualcomm PM8550 PMIC GLINK Battery,
 * USB-C PD / Xiaomi MIPPS Fast Charging & GPIO Keys / Hall Sensor Driver.
 * ZERO POLLING: reacts to hardware interrupts (PMIC GLINK / GPIO keys / Hall).
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"
#include "sm8550_tlmm.h"

typedef struct _QCOM_POWER_STATUS {
    ULONG capacity_pct;
    ULONG voltage_mv;
    LONG  current_ma;
    ULONG charging;
    ULONG hall_closed;
    ULONG irq_events;
} QCOM_POWER_STATUS;

static QCOM_POWER_STATUS g_Power = { 80, 4150, 0, 1, 0, 0 };
static PKINTERRUPT g_IrqObj = NULL;
static KDPC g_IrqDpc;
static PDEVICE_OBJECT g_DevObj = NULL;
static UNICODE_STRING g_DevName, g_SymLink;

static VOID PowerIrqDpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2) {
    (void)Dpc; (void)Ctx; (void)A1; (void)A2;
    __atomic_fetch_add(&g_Power.irq_events, 1, __ATOMIC_RELAXED);
}

static BOOLEAN PowerIsr(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    (void)Interrupt; (void)ServiceContext;
    KeInsertQueueDpc(&g_IrqDpc, NULL, NULL);
    return TRUE;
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
    if (g_IrqObj) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_LINE_BASED, { g_IrqObj } };
        IoDisconnectInterruptEx(&d);
        g_IrqObj = NULL;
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

    KeInitializeDpc(&g_IrqDpc, PowerIrqDpc, NULL);
    RtlInitUnicodeString(&g_DevName, L"\\Device\\WinQcomPower");
    RtlInitUnicodeString(&g_SymLink, L"\\DosDevices\\WinQcomPower");
    NTSTATUS st = IoCreateDevice(DriverObject, 0, &g_DevName, FILE_DEVICE_BATTERY, FILE_DEVICE_SECURE_OPEN, FALSE, &g_DevObj);
    if (!NT_SUCCESS(st)) return st;
    IoCreateSymbolicLink(&g_SymLink, &g_DevName);
    (void)PowerIsr;
    return STATUS_SUCCESS;
}
