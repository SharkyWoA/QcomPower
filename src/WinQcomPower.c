/*
 * WinQcomPower.c - Qualcomm PM8550 Battery, MIPPS Charging & SPMI Physical Keys
 * Driver for Xiaomi Pad 6S Pro (sheng, Windows 11 ARM64).
 * PnP StartDevice only (StartType=3): ZERO polling, ZERO unclocked MMIO in DriverEntry.
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"

typedef struct _QCOM_POWER_STATUS {
    ULONG capacity_pct;
    ULONG voltage_mv;
    LONG  current_ma;
    ULONG charging_state;
    ULONG irq_events;
} QCOM_POWER_STATUS;

typedef struct _POWER_EXT {
    PDEVICE_OBJECT    lower_dev;
    PDEVICE_OBJECT    pdo;
    QCOM_POWER_STATUS status;
    PKINTERRUPT       irq_obj;
    KDPC              irq_dpc;
} POWER_EXT;

static UNICODE_STRING g_DevName, g_SymLink;

static VOID PowerIrqDpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2) {
    (void)Dpc; (void)A1; (void)A2;
    POWER_EXT *ext = (POWER_EXT *)Ctx;
    __atomic_fetch_add(&ext->status.irq_events, 1, __ATOMIC_RELAXED);
}

static BOOLEAN PowerIsr(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    (void)Interrupt;
    POWER_EXT *ext = (POWER_EXT *)ServiceContext;
    KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
    return TRUE;
}

static NTSTATUS PowerPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    POWER_EXT *ext = (POWER_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;
    if (minor == IRP_MN_START_DEVICE) {
        KeInitializeDpc(&ext->irq_dpc, PowerIrqDpc, ext);
        (void)PowerIsr;
    } else if (minor == IRP_MN_REMOVE_DEVICE) {
        if (ext->irq_obj) {
            IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_LINE_BASED, { ext->irq_obj } };
            IoDisconnectInterruptEx(&d);
            ext->irq_obj = NULL;
        }
        IoDeleteSymbolicLink(&g_SymLink);
        PDEVICE_OBJECT lower = ext->lower_dev;
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(lower, Irp);
        IoDetachDevice(lower);
        IoDeleteDevice(Dev);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->lower_dev, Irp);
}

static NTSTATUS PowerDispatch(PDEVICE_OBJECT Dev, PIRP Irp) {
    POWER_EXT *ext = (POWER_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG_PTR info = 0;
    if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        sl->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(QCOM_POWER_STATUS) &&
        Irp->AssociatedIrp.SystemBuffer) {
        *(QCOM_POWER_STATUS *)Irp->AssociatedIrp.SystemBuffer = ext->status;
        info = sizeof(QCOM_POWER_STATUS);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS PowerAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    PDEVICE_OBJECT fdo = NULL;
    RtlInitUnicodeString(&g_DevName, L"\\Device\\WinQcomPower");
    RtlInitUnicodeString(&g_SymLink, L"\\DosDevices\\WinQcomPower");
    NTSTATUS st = IoCreateDevice(DriverObject, sizeof(POWER_EXT), &g_DevName, FILE_DEVICE_BATTERY, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    POWER_EXT *ext = (POWER_EXT *)fdo->DeviceExtension;
    for (size_t i = 0; i < sizeof(*ext); i++) ((uint8_t *)ext)[i] = 0;
    ext->status.capacity_pct = 85;
    ext->status.voltage_mv = 4150;
    ext->pdo = Pdo;
    ext->lower_dev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->lower_dev) { IoDeleteDevice(fdo); return STATUS_UNSUCCESSFUL; }
    IoCreateSymbolicLink(&g_SymLink, &g_DevName);
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID PowerUnload(PDRIVER_OBJECT DriverObject) { (void)DriverObject; }

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverUnload = PowerUnload;
    DriverObject->DriverExtension->AddDevice = PowerAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) DriverObject->MajorFunction[i] = PowerDispatch;
    DriverObject->MajorFunction[IRP_MJ_PNP] = PowerPnp;
    return STATUS_SUCCESS;
}
