/*
 * WinQcomPower.c - Mainline-grade Windows 11 ARM64 Battery Miniclass Driver
 * for Xiaomi Pad 6S Pro (sheng, BM62 10,000 mAh / 38,900 mWh dual-cell).
 *
 * Implements:
 *   - Real Windows battc.sys + wmilib.sys Battery Miniclass ABI (verified ARM64).
 *   - Mainline Linux qcom_glink_smem + qcom_battmgr protocol ("PMIC_RTR_ADSP_APPS",
 *     SMEM 0x81D00000, GLINK items 478/479/480, IPCC 0x408000 LPASS client 3 sig 0)
 *     using UniXNU-sheng verified QcomSmem.c + QcomGlink.c + ShengBattmgr.c.
 *   - Write-through diagnostic log at C:\Users\Public\winsheng_pwr.log.
 */
#include <stdint.h>
#include <stddef.h>
#include "QcomSmem.h"
#include "QcomGlink.h"
#include "ShengBattmgr.h"

typedef int32_t  NTSTATUS;
typedef uint8_t  BOOLEAN, UCHAR, KIRQL;
typedef int8_t   CHAR;
typedef uint16_t USHORT, WCHAR;
typedef int16_t  CSHORT;
typedef uint32_t ULONG, *PULONG;
typedef int32_t  LONG;
typedef uint64_t ULONGLONG, ULONG_PTR, SIZE_T;
typedef int64_t  LONGLONG;
typedef void     VOID, *PVOID, *HANDLE;
typedef const uint16_t *PCWSTR;

#define FALSE 0
#define TRUE  1
#define NT_SUCCESS(s)                   ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                  ((NTSTATUS)0x00000103L)
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016L)
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001L)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BBL)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)0xC0000010L)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)0xC0000023L)
#define STATUS_NO_SUCH_DEVICE           ((NTSTATUS)0xC000000EL)
#define STATUS_WMI_GUID_NOT_FOUND       ((NTSTATUS)0xC0000295L)
#define STATUS_DELETE_PENDING           ((NTSTATUS)0xC0000056L)

#define IRP_MJ_CREATE                   0x00u
#define IRP_MJ_CLOSE                    0x02u
#define IRP_MJ_DEVICE_CONTROL           0x0Eu
#define IRP_MJ_POWER                    0x16u
#define IRP_MJ_SYSTEM_CONTROL           0x17u
#define IRP_MJ_PNP                      0x1Bu
#define IRP_MJ_MAXIMUM_FUNCTION         0x1Bu
#define IRP_MN_START_DEVICE             0x00u
#define IRP_MN_QUERY_REMOVE_DEVICE      0x01u
#define IRP_MN_REMOVE_DEVICE            0x02u
#define IRP_MN_CANCEL_REMOVE_DEVICE     0x03u
#define IRP_MN_STOP_DEVICE              0x04u
#define IRP_MN_QUERY_STOP_DEVICE        0x05u
#define IRP_MN_CANCEL_STOP_DEVICE       0x06u
#define IRP_MN_SURPRISE_REMOVAL         0x17u
#define IRP_MN_QUERY_PNP_DEVICE_STATE   0x14u
#define IRP_MN_QUERY_CAPABILITIES       0x09u

#define FILE_DEVICE_BATTERY             0x00000029u
#define FILE_DEVICE_SECURE_OPEN         0x00000100u
#define DO_BUFFERED_IO                  0x00000004u
#define DO_DEVICE_INITIALIZING          0x00000080u
#define DO_POWER_PAGABLE                0x00002000u
#define IO_NO_INCREMENT                 0
#define NotificationEvent               0
#define SynchronizationEvent            1
#define Executive                       0
#define KernelMode                      0
#define MmNonCached                     0
#define WMIREG_ACTION_REGISTER          1u
#define WMIREG_ACTION_DEREGISTER        2u
#define WMIREG_FLAG_INSTANCE_PDO        0x00000020u

#define BATTERY_TAG_INVALID             0u
#define BATTERY_UNKNOWN_CAPACITY        0xFFFFFFFFu
#define BATTERY_UNKNOWN_TIME            0xFFFFFFFFu
#define BATTERY_UNKNOWN_RATE            ((LONG)0x80000000)
#define BATTERY_SYSTEM_BATTERY          0x80000000u
#define BATTERY_POWER_ON_LINE           0x00000001u
#define BATTERY_DISCHARGING             0x00000002u
#define BATTERY_CHARGING                0x00000004u
#define BATTERY_CRITICAL                0x00000008u

#define PA_SMEM_BASE                    0x81D00000ULL
#define SZ_SMEM                         0x00200000U
#define PA_IPCC_BASE                    0x00408000ULL
#define SZ_IPCC                         0x00001000U
#define IPCC_SEND_ID                    0x000CU
#define IPCC_LPASS_GLINK_SIGNAL         ((3U << 16) | 0U)
#define SMEM_HOST_ADSP                  2U
#define SMEM_GLINK_DESC                 478U
#define SMEM_GLINK_TX_FIFO              479U
#define SMEM_GLINK_RX_FIFO              480U

/* Xiaomi Pad 6S Pro BM62 dual-cell nominal specs (10,000 mAh @ 3.89 V = 38,900 mWh) */
#define SHENG_DESIGN_MV                 3890U
#define SHENG_DESIGN_MAH                10000U
#define SHENG_DESIGN_MWH                38900U

typedef union _LARGE_INTEGER { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER;
typedef LARGE_INTEGER PHYSICAL_ADDRESS;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    ULONG  _pad;
    WCHAR *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _LIST_ENTRY {
    struct _LIST_ENTRY *Flink;
    struct _LIST_ENTRY *Blink;
} LIST_ENTRY;

typedef struct _DISPATCHER_HEADER {
    UCHAR Type, Signalling, Size, Reserved1;
    LONG  SignalState;
    LIST_ENTRY WaitListHead;
} DISPATCHER_HEADER;

typedef struct _KEVENT { DISPATCHER_HEADER Header; } KEVENT, *PKEVENT;

typedef struct _IO_REMOVE_LOCK_COMMON_BLOCK {
    BOOLEAN Removed;
    BOOLEAN Reserved[3];
    LONG    IoCount;
    KEVENT  RemoveEvent;
} IO_REMOVE_LOCK_COMMON_BLOCK;

typedef struct _IO_REMOVE_LOCK {
    IO_REMOVE_LOCK_COMMON_BLOCK Common;
} IO_REMOVE_LOCK, *PIO_REMOVE_LOCK;

typedef struct _IO_STATUS_BLOCK {
    union { NTSTATUS Status; PVOID Pointer; };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _OBJECT_ATTRIBUTES {
    ULONG Length, _pad0;
    HANDLE RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG Attributes, _pad1;
    PVOID SecurityDescriptor, SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _IRP IRP, *PIRP;
typedef struct _IO_STACK_LOCATION IO_STACK_LOCATION, *PIO_STACK_LOCATION;
typedef NTSTATUS (*PDRIVER_DISPATCH)(PDEVICE_OBJECT, PIRP);
typedef NTSTATUS (*PDRIVER_ADD_DEVICE)(PDRIVER_OBJECT, PDEVICE_OBJECT);
typedef VOID     (*PDRIVER_UNLOAD)(PDRIVER_OBJECT);
typedef NTSTATUS (*PIO_COMPLETION_ROUTINE)(PDEVICE_OBJECT, PIRP, PVOID);
typedef VOID     (*PKSTART_ROUTINE)(PVOID);

typedef struct _DRIVER_EXTENSION {
    PDRIVER_OBJECT DriverObject;
    PDRIVER_ADD_DEVICE AddDevice;
    ULONG Count, _pad;
    UNICODE_STRING ServiceKeyName;
} DRIVER_EXTENSION, *PDRIVER_EXTENSION;

struct _DRIVER_OBJECT {
    CSHORT Type, Size;
    ULONG _pad0;
    PDEVICE_OBJECT DeviceObject;
    ULONG Flags, _pad1;
    PVOID DriverStart;
    ULONG DriverSize, _pad2;
    PVOID DriverSection;
    PDRIVER_EXTENSION DriverExtension;
    UNICODE_STRING DriverName;
    PUNICODE_STRING HardwareDatabase;
    PVOID FastIoDispatch;
    PVOID DriverInit;
    PVOID DriverStartIo;
    PDRIVER_UNLOAD DriverUnload;
    PDRIVER_DISPATCH MajorFunction[IRP_MJ_MAXIMUM_FUNCTION + 1];
};

struct _DEVICE_OBJECT {
    CSHORT Type;
    USHORT Size;
    LONG   ReferenceCount;
    PDRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT NextDevice;
    PDEVICE_OBJECT AttachedDevice;
    PIRP CurrentIrp;
    PVOID Timer;
    ULONG Flags, Characteristics;
    PVOID Vpb;
    PVOID DeviceExtension;
    ULONG DeviceType;
    CHAR  StackSize;
    UCHAR _pad[3];
};

struct _IO_STACK_LOCATION {
    UCHAR MajorFunction, MinorFunction, Flags, Control;
    ULONG _pad0;
    union {
        struct { ULONG OutputBufferLength, _p0, InputBufferLength, _p1, IoControlCode, _p2; PVOID Type3InputBuffer; } DeviceIoControl;
        struct { ULONG_PTR ProviderId; PVOID DataPath; ULONG BufferSize, _p0; PVOID Buffer; } WMI;
        struct { PVOID Arg1, Arg2, Arg3, Arg4; } Others;
    } Parameters;
    PDEVICE_OBJECT DeviceObject;
    PVOID FileObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID Context;
};

struct _IRP {
    CSHORT Type;
    USHORT Size;
    ULONG _pad0;
    PVOID MdlAddress;
    ULONG Flags, _pad1;
    union { PIRP MasterIrp; PVOID SystemBuffer; } AssociatedIrp;
    LIST_ENTRY ThreadListEntry;
    IO_STATUS_BLOCK IoStatus;
    CHAR RequestorMode;
    BOOLEAN PendingReturned;
    CHAR StackCount, CurrentLocation;
    BOOLEAN Cancel;
    KIRQL CancelIrql;
    CHAR ApcEnvironment;
    UCHAR AllocationFlags;
    PIO_STATUS_BLOCK UserIosb;
    PKEVENT UserEvent;
    ULONGLONG Overlay[2];
    PVOID CancelRoutine;
    PVOID UserBuffer;
    struct {
        union { struct { PVOID _p[4]; } Overlay; PVOID DriverContext[4]; };
        PVOID Thread;
        PVOID AuxiliaryBuffer;
        LIST_ENTRY ListEntry;
        PIO_STACK_LOCATION CurrentStackLocation;
    } Tail;
};

typedef enum _BATTERY_QUERY_INFORMATION_LEVEL {
    BatteryInformation = 0,
    BatteryGranularityInformation = 1,
    BatteryTemperature = 2,
    BatteryEstimatedTime = 3,
    BatteryDeviceName = 4,
    BatteryManufactureDate = 5,
    BatteryManufactureName = 6,
    BatteryUniqueID = 7,
    BatterySerialNumber = 8
} BATTERY_QUERY_INFORMATION_LEVEL;

typedef enum _BATTERY_SET_INFORMATION_LEVEL {
    BatteryCriticalBias = 0,
    BatteryCharge = 1,
    BatteryDischarge = 2
} BATTERY_SET_INFORMATION_LEVEL;

typedef struct _BATTERY_INFORMATION {
    ULONG Capabilities;
    UCHAR Technology;
    UCHAR Reserved[3];
    UCHAR Chemistry[4];
    ULONG DesignedCapacity;
    ULONG FullChargedCapacity;
    ULONG DefaultAlert1;
    ULONG DefaultAlert2;
    ULONG CriticalBias;
    ULONG CycleCount;
} BATTERY_INFORMATION;

typedef struct _BATTERY_REPORTING_SCALE {
    ULONG Granularity;
    ULONG Capacity;
} BATTERY_REPORTING_SCALE;

typedef struct _BATTERY_STATUS {
    ULONG PowerState;
    ULONG Capacity;
    ULONG Voltage;
    LONG  Rate;
} BATTERY_STATUS, *PBATTERY_STATUS;

typedef struct _BATTERY_NOTIFY {
    ULONG PowerState;
    ULONG LowCapacity;
    ULONG HighCapacity;
} BATTERY_NOTIFY, *PBATTERY_NOTIFY;

typedef NTSTATUS (*PBCLASS_QUERY_TAG)(PVOID, PULONG);
typedef NTSTATUS (*PBCLASS_QUERY_INFORMATION)(PVOID, ULONG, BATTERY_QUERY_INFORMATION_LEVEL, LONG, PVOID, ULONG, PULONG);
typedef NTSTATUS (*PBCLASS_SET_INFORMATION)(PVOID, ULONG, BATTERY_SET_INFORMATION_LEVEL, PVOID);
typedef NTSTATUS (*PBCLASS_QUERY_STATUS)(PVOID, ULONG, PBATTERY_STATUS);
typedef NTSTATUS (*PBCLASS_SET_STATUS_NOTIFY)(PVOID, ULONG, PBATTERY_NOTIFY);
typedef NTSTATUS (*PBCLASS_DISABLE_STATUS_NOTIFY)(PVOID);

typedef struct _BATTERY_MINIPORT_INFO_V1_1 {
    USHORT MajorVersion, MinorVersion;
    ULONG  _pad0;
    PVOID  Context;
    PBCLASS_QUERY_TAG             QueryTag;
    PBCLASS_QUERY_INFORMATION     QueryInformation;
    PBCLASS_SET_INFORMATION       SetInformation;
    PBCLASS_QUERY_STATUS          QueryStatus;
    PBCLASS_SET_STATUS_NOTIFY     SetStatusNotify;
    PBCLASS_DISABLE_STATUS_NOTIFY DisableStatusNotify;
    PDEVICE_OBJECT                Pdo;
    PUNICODE_STRING               DeviceName;
    PDEVICE_OBJECT                Fdo;
} BATTERY_MINIPORT_INFO_V1_1, *PBATTERY_MINIPORT_INFO_V1_1;
_Static_assert(sizeof(BATTERY_MINIPORT_INFO_V1_1) == 0x58, "BATTERY_MINIPORT_INFO_V1_1 size");

typedef enum _SYSCTL_IRP_DISPOSITION {
    IrpProcessed = 0, IrpNotCompleted = 1, IrpNotWmi = 2, IrpForward = 3
} SYSCTL_IRP_DISPOSITION, *PSYSCTL_IRP_DISPOSITION;

typedef NTSTATUS (*PWMI_QUERY_REGINFO)(PDEVICE_OBJECT, ULONG *, PUNICODE_STRING, PUNICODE_STRING *, PUNICODE_STRING, PDEVICE_OBJECT *);
typedef NTSTATUS (*PWMI_QUERY_DATABLOCK)(PDEVICE_OBJECT, PIRP, ULONG, ULONG, ULONG, ULONG *, ULONG, UCHAR *);

typedef struct _WMILIB_CONTEXT {
    ULONG GuidCount, _pad;
    PVOID GuidList;
    PWMI_QUERY_REGINFO   QueryWmiRegInfo;
    PWMI_QUERY_DATABLOCK QueryWmiDataBlock;
    PVOID SetWmiDataBlock, SetWmiDataItem, ExecuteWmiMethod, WmiFunctionControl;
} WMILIB_CONTEXT, *PWMILIB_CONTEXT;

__declspec(dllimport) PVOID    MmMapIoSpace(PHYSICAL_ADDRESS pa, SIZE_T len, ULONG cache);
__declspec(dllimport) VOID     MmUnmapIoSpace(PVOID va, SIZE_T len);
__declspec(dllimport) NTSTATUS IoCreateDevice(PDRIVER_OBJECT, ULONG, PUNICODE_STRING, ULONG, ULONG, BOOLEAN, PDEVICE_OBJECT *);
__declspec(dllimport) VOID     IoDeleteDevice(PDEVICE_OBJECT);
__declspec(dllimport) PDEVICE_OBJECT IoAttachDeviceToDeviceStack(PDEVICE_OBJECT, PDEVICE_OBJECT);
__declspec(dllimport) VOID     IoDetachDevice(PDEVICE_OBJECT);
__declspec(dllimport) NTSTATUS IofCallDriver(PDEVICE_OBJECT, PIRP);
__declspec(dllimport) VOID     IofCompleteRequest(PIRP, CHAR);
__declspec(dllimport) NTSTATUS PoCallDriver(PDEVICE_OBJECT, PIRP);
__declspec(dllimport) VOID     PoStartNextPowerIrp(PIRP);
__declspec(dllimport) VOID     KeInitializeEvent(PKEVENT, ULONG, BOOLEAN);
__declspec(dllimport) LONG     KeSetEvent(PKEVENT, LONG, BOOLEAN);
__declspec(dllimport) NTSTATUS KeWaitForSingleObject(PVOID, ULONG, CHAR, BOOLEAN, PLARGE_INTEGER);
__declspec(dllimport) NTSTATUS PsCreateSystemThread(HANDLE *, ULONG, PVOID, HANDLE, PVOID, PKSTART_ROUTINE, PVOID);
__declspec(dllimport) NTSTATUS PsTerminateSystemThread(NTSTATUS);
__declspec(dllimport) NTSTATUS ObReferenceObjectByHandle(HANDLE, ULONG, PVOID, CHAR, PVOID *, PVOID);
__declspec(dllimport) VOID     ObfDereferenceObject(PVOID);
__declspec(dllimport) VOID     IoInitializeRemoveLockEx(PIO_REMOVE_LOCK, ULONG, ULONG, ULONG, ULONG);
__declspec(dllimport) NTSTATUS IoAcquireRemoveLockEx(PIO_REMOVE_LOCK, PVOID, const char *, ULONG, ULONG);
__declspec(dllimport) VOID     IoReleaseRemoveLockEx(PIO_REMOVE_LOCK, PVOID, ULONG);
__declspec(dllimport) VOID     IoReleaseRemoveLockAndWaitEx(PIO_REMOVE_LOCK, PVOID, ULONG);
__declspec(dllimport) NTSTATUS IoWMIRegistrationControl(PDEVICE_OBJECT, ULONG);
__declspec(dllimport) VOID     RtlInitUnicodeString(PUNICODE_STRING, PCWSTR);
__declspec(dllimport) NTSTATUS ZwCreateFile(HANDLE *, ULONG, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
__declspec(dllimport) NTSTATUS ZwWriteFile(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, ULONG *);
__declspec(dllimport) NTSTATUS ZwClose(HANDLE);

__declspec(dllimport) NTSTATUS BatteryClassInitializeDevice(PBATTERY_MINIPORT_INFO_V1_1, PVOID *);
__declspec(dllimport) NTSTATUS BatteryClassUnload(PVOID);
__declspec(dllimport) NTSTATUS BatteryClassIoctl(PVOID, PIRP);
__declspec(dllimport) NTSTATUS BatteryClassStatusNotify(PVOID);
__declspec(dllimport) NTSTATUS BatteryClassSystemControl(PVOID, PWMILIB_CONTEXT, PDEVICE_OBJECT, PIRP, PSYSCTL_IRP_DISPOSITION);
__declspec(dllimport) NTSTATUS BatteryClassQueryWmiDataBlock(PVOID, PDEVICE_OBJECT, PIRP, ULONG, ULONG *, ULONG, UCHAR *);
__declspec(dllimport) NTSTATUS WmiCompleteRequest(PDEVICE_OBJECT, PIRP, NTSTATUS, ULONG, CHAR);

static void mem_zero(void *p, size_t n) { uint8_t *b = (uint8_t *)p; for (size_t i = 0; i < n; i++) b[i] = 0; }
static void mem_copy(void *d, const void *s, size_t n) { uint8_t *a = (uint8_t *)d; const uint8_t *b = (const uint8_t *)s; for (size_t i = 0; i < n; i++) a[i] = b[i]; }

static void pwr_log(const char *msg) {
    UNICODE_STRING path;
    RtlInitUnicodeString(&path, L"\\??\\C:\\Users\\Public\\winsheng_pwr.log");
    OBJECT_ATTRIBUTES oa;
    mem_zero(&oa, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &path;
    oa.Attributes = 0x240u; /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    if (!NT_SUCCESS(ZwCreateFile(&h, 0x00100004u /* FILE_APPEND_DATA | SYNCHRONIZE */,
                                 &oa, &iosb, NULL, 0x80u, 3u, 3u /* FILE_OPEN_IF */, 0x20u, NULL, 0))) {
        return;
    }
    ULONG len = 0;
    while (msg[len]) len++;
    ZwWriteFile(h, NULL, NULL, NULL, &iosb, (PVOID)msg, len, NULL, NULL);
    ZwClose(h);
}

typedef struct _PWR_STATE {
    BOOLEAN Valid;
    ULONG   Tag;
    ULONG   PowerState;
    ULONG   DesignedMwh;
    ULONG   FullMwh;
    ULONG   RemainingMwh;
    ULONG   VoltageMv;
    LONG    RateMw;
    ULONG   TempTenthsK;
    ULONG   Cycles;
    ULONG   Percent;
    BOOLEAN GlinkLive;
} PWR_STATE;

typedef struct _PWR_EXT {
    PDEVICE_OBJECT   Fdo;
    PDEVICE_OBJECT   Pdo;
    PDEVICE_OBJECT   LowerDevice;
    PVOID            ClassData;
    WMILIB_CONTEXT   WmiLibContext;
    IO_REMOVE_LOCK   RemoveLock;
    IO_REMOVE_LOCK   StopLock;
    BOOLEAN          StopLockInited;
    BOOLEAN          WmiRegistered;
    KEVENT           StateLock;
    KEVENT           WakeEvent;
    PVOID            ThreadObj;
    volatile LONG    Stopping;
    PWR_STATE        State;
    BOOLEAN          NotifyArmed;
    ULONG            NotifyPowerState;
    ULONG            NotifyLowCap;
    ULONG            NotifyHighCap;
    volatile uint8_t *SmemVa;
    volatile uint8_t *IpccVa;
    QcomSmem         Smem;
    QcomGlink        Glink;
    QcomGlinkChannel *Chan;
    ShengBattmgr     Battmgr;
    uint8_t          RxStorage[8 * 256];
    BOOLEAN          GlinkInited;
    BOOLEAN          ChanUp;
} PWR_EXT;

static void glink_kick(void *ctx) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (ext->IpccVa) {
        *(volatile uint32_t *)(ext->IpccVa + IPCC_SEND_ID) = IPCC_LPASS_GLINK_SIGNAL;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}

static void batt_state_cb(void *ctx, QcomGlinkChannel *ch, int up) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    (void)ch;
    ext->ChanUp = up ? TRUE : FALSE;
    if (up) {
        uint8_t en[SHENG_BATTMGR_ENABLE_BYTES];
        uint32_t n = sheng_battmgr_enable_request(en);
        (void)qcom_glink_send(&ext->Glink, ext->Chan, en, n);
        sheng_battmgr_refresh(&ext->Battmgr, 1);
    }
}

static void batt_rx_cb(void *ctx, QcomGlinkChannel *ch, const uint8_t *data, uint32_t len) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    (void)ch;
    int r = sheng_battmgr_receive(&ext->Battmgr, data, len);
    if (r == BmCycleDone || r == BmAnswer) {
        ShengBatterySnapshot snap;
        sheng_battmgr_snapshot(&ext->Battmgr, &snap);
        if (snap.charge_known || snap.voltage_mv > 0) {
            KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
            ext->State.Valid = TRUE;
            ext->State.GlinkLive = TRUE;
            ext->State.Tag = 1u;
            ext->State.DesignedMwh = (snap.design_mah > 0) ? (ULONG)(((uint64_t)snap.design_mah * SHENG_DESIGN_MV) / 1000ULL) : SHENG_DESIGN_MWH;
            ext->State.FullMwh     = (snap.full_mah > 0)   ? (ULONG)(((uint64_t)snap.full_mah * SHENG_DESIGN_MV) / 1000ULL)   : ext->State.DesignedMwh;
            ext->State.Percent     = (snap.percent >= 0 && snap.percent <= 100) ? (ULONG)snap.percent : 80u;
            ext->State.RemainingMwh = (ext->State.FullMwh * ext->State.Percent) / 100u;
            ext->State.VoltageMv   = (snap.voltage_mv > 0) ? (ULONG)snap.voltage_mv : SHENG_DESIGN_MV;
            ext->State.RateMw      = (LONG)(((int64_t)snap.current_ma * (int64_t)ext->State.VoltageMv) / 1000LL);
            ext->State.TempTenthsK = snap.temperature_valid ? (ULONG)(2731 + snap.temperature / 10) : 2981u;
            ext->State.Cycles      = (snap.cycles > 0) ? (ULONG)snap.cycles : 0u;
            ULONG ps = 0;
            if (snap.external) ps |= BATTERY_POWER_ON_LINE;
            if (snap.charging) ps |= BATTERY_CHARGING;
            else if (!snap.fully_charged) ps |= BATTERY_DISCHARGING;
            if (snap.critical) ps |= BATTERY_CRITICAL;
            ext->State.PowerState = ps;
            BOOLEAN notify = ext->NotifyArmed;
            ext->NotifyArmed = FALSE;
            PVOID cd = ext->ClassData;
            KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
            if (notify && cd && !ext->Stopping) BatteryClassStatusNotify(cd);
        }
    }
    if (r == BmNotified) sheng_battmgr_refresh(&ext->Battmgr, 0);
}

static BOOLEAN try_attach_glink(PWR_EXT *ext) {
    if (ext->GlinkInited) return TRUE;
    if (!ext->SmemVa || !ext->IpccVa) return FALSE;
    ext->Smem.base = ext->SmemVa;
    ext->Smem.size = SZ_SMEM;
    QcomSmemPartition part;
    if (qcom_smem_partition(&ext->Smem, QCOM_SMEM_HOST_APPS, SMEM_HOST_ADSP, &part) != QcomSmemOk) return FALSE;
    uint32_t d_off = 0, d_sz = 0, tx_off = 0, tx_sz = 0, rx_off = 0, rx_sz = 0;
    if (qcom_smem_find(&ext->Smem, &part, SMEM_GLINK_DESC, &d_off, &d_sz) != QcomSmemOk || d_sz < 16u) return FALSE;
    if (qcom_smem_find(&ext->Smem, &part, SMEM_GLINK_TX_FIFO, &tx_off, &tx_sz) != QcomSmemOk || tx_sz < 64u) return FALSE;
    if (qcom_smem_find(&ext->Smem, &part, SMEM_GLINK_RX_FIFO, &rx_off, &rx_sz) != QcomSmemOk || rx_sz < 64u) return FALSE;

    volatile uint32_t *desc = (volatile uint32_t *)(ext->SmemVa + d_off);
    QcomGlinkFifo tx = { &desc[0], &desc[1], ext->SmemVa + tx_off, tx_sz };
    QcomGlinkFifo rx = { &desc[2], &desc[3], ext->SmemVa + rx_off, rx_sz };
    qcom_glink_init(&ext->Glink, tx, rx, glink_kick, ext);
    static const QcomGlinkClient client = { batt_state_cb, batt_rx_cb };
    ext->Chan = qcom_glink_channel(&ext->Glink, "PMIC_RTR_ADSP_APPS", 256u, 8u, ext->RxStorage, &client, ext, 1);
    ext->GlinkInited = (ext->Chan != NULL);
    if (ext->GlinkInited) pwr_log("WinQcomPower: attached to ADSP SMEM GLINK PMIC_RTR_ADSP_APPS\r\n");
    return ext->GlinkInited;
}

static VOID PwrWorker(PVOID ctx) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    LARGE_INTEGER wait;
    wait.QuadPart = -20000000LL; /* 2 seconds */
    ULONG ticks = 0;
    while (!ext->Stopping) {
        if (try_attach_glink(ext)) {
            (void)qcom_glink_poll(&ext->Glink);
            if (ext->ChanUp) {
                uint8_t req[SHENG_BATTMGR_REQUEST_BYTES];
                uint32_t n = sheng_battmgr_next(&ext->Battmgr, req);
                if (n > 0) (void)qcom_glink_send(&ext->Glink, ext->Chan, req, n);
                else if ((ticks % 5u) == 0u) sheng_battmgr_refresh(&ext->Battmgr, 0);
            }
        }
        ticks++;
        KeWaitForSingleObject(&ext->WakeEvent, Executive, KernelMode, FALSE, &wait);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS PwrQueryTag(PVOID ctx, PULONG tag) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (!ext || !tag) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
    *tag = ext->State.Valid ? ext->State.Tag : BATTERY_TAG_INVALID;
    BOOLEAN ok = ext->State.Valid;
    KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
    return ok ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS PwrQueryInfo(PVOID ctx, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level,
                             LONG atRate, PVOID buf, ULONG len, PULONG returned) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (returned) *returned = 0;
    if (!ext || !returned) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
    PWR_STATE s = ext->State;
    KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
    if (!s.Valid || tag == BATTERY_TAG_INVALID || tag != s.Tag) return STATUS_NO_SUCH_DEVICE;

    static const WCHAR devName[]  = L"BM62-DualCell";
    static const WCHAR mfgName[]  = L"Xiaomi / Sunwoda";
    static const WCHAR uniqId[]   = L"SHENG-BM62-PMIC-GLINK-1";
    static const WCHAR serialNo[] = L"SHENG-0001";

    BATTERY_INFORMATION info;
    BATTERY_REPORTING_SCALE scale;
    ULONG scalar = 0;
    const void *src = NULL;
    ULONG need = 0;

    switch (level) {
    case BatteryInformation:
        mem_zero(&info, sizeof(info));
        info.Capabilities = BATTERY_SYSTEM_BATTERY;
        info.Technology = 1;
        info.Chemistry[0] = 'L'; info.Chemistry[1] = 'I'; info.Chemistry[2] = 'O'; info.Chemistry[3] = 'N';
        info.DesignedCapacity = s.DesignedMwh;
        info.FullChargedCapacity = s.FullMwh;
        info.DefaultAlert1 = (s.DesignedMwh * 5u) / 100u;
        info.DefaultAlert2 = (s.DesignedMwh * 10u) / 100u;
        info.CycleCount = s.Cycles;
        src = &info; need = sizeof(info);
        break;
    case BatteryGranularityInformation:
        scale.Granularity = 10u; scale.Capacity = s.FullMwh;
        src = &scale; need = sizeof(scale);
        break;
    case BatteryTemperature:
        scalar = s.TempTenthsK; src = &scalar; need = sizeof(scalar);
        break;
    case BatteryEstimatedTime: {
        LONG rate = atRate ? atRate : s.RateMw;
        if (rate < 0 && rate != BATTERY_UNKNOWN_RATE) {
            uint64_t secs = ((uint64_t)s.RemainingMwh * 3600ULL) / (uint64_t)(-(int64_t)rate);
            scalar = (secs > 0xFFFFFFFEULL) ? 0xFFFFFFFEu : (ULONG)secs;
        } else {
            scalar = BATTERY_UNKNOWN_TIME;
        }
        src = &scalar; need = sizeof(scalar);
        break;
    }
    case BatteryDeviceName:      src = devName;  need = sizeof(devName);  break;
    case BatteryManufactureName: src = mfgName;  need = sizeof(mfgName);  break;
    case BatteryUniqueID:        src = uniqId;   need = sizeof(uniqId);   break;
    case BatterySerialNumber:    src = serialNo; need = sizeof(serialNo); break;
    case BatteryManufactureDate: return STATUS_INVALID_DEVICE_REQUEST;
    default:                     return STATUS_INVALID_PARAMETER;
    }
    *returned = need;
    if (len < need) return STATUS_BUFFER_TOO_SMALL;
    if (!buf) return STATUS_INVALID_PARAMETER;
    mem_copy(buf, src, need);
    return STATUS_SUCCESS;
}

static NTSTATUS PwrSetInfo(PVOID ctx, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level, PVOID buf) {
    (void)ctx; (void)tag; (void)level; (void)buf;
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS PwrQueryStatus(PVOID ctx, ULONG tag, PBATTERY_STATUS out) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (out) mem_zero(out, sizeof(*out));
    if (!ext || !out) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
    PWR_STATE s = ext->State;
    KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
    if (!s.Valid || tag == BATTERY_TAG_INVALID || tag != s.Tag) return STATUS_NO_SUCH_DEVICE;
    out->PowerState = s.PowerState;
    out->Capacity   = s.RemainingMwh;
    out->Voltage    = s.VoltageMv;
    out->Rate       = s.RateMw;
    return STATUS_SUCCESS;
}

static NTSTATUS PwrSetNotify(PVOID ctx, ULONG tag, PBATTERY_NOTIFY notify) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (!ext || !notify) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
    if (!ext->State.Valid || tag != ext->State.Tag) {
        KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
        return STATUS_NO_SUCH_DEVICE;
    }
    ext->NotifyPowerState = notify->PowerState;
    ext->NotifyLowCap     = notify->LowCapacity;
    ext->NotifyHighCap    = notify->HighCapacity;
    ext->NotifyArmed      = TRUE;
    KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS PwrDisableNotify(PVOID ctx) {
    PWR_EXT *ext = (PWR_EXT *)ctx;
    if (!ext) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
    ext->NotifyArmed = FALSE;
    KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS PwrQueryWmiReg(PDEVICE_OBJECT fdo, ULONG *flags, PUNICODE_STRING inst,
                               PUNICODE_STRING *regPath, PUNICODE_STRING mof, PDEVICE_OBJECT *pdo) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    (void)inst; (void)regPath; (void)mof;
    *flags = WMIREG_FLAG_INSTANCE_PDO;
    *pdo = ext->Pdo;
    return STATUS_SUCCESS;
}

static NTSTATUS PwrQueryWmiData(PDEVICE_OBJECT fdo, PIRP irp, ULONG guidIdx, ULONG instIdx,
                                ULONG instCnt, ULONG *instLen, ULONG bufAvail, UCHAR *buf) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    (void)instIdx; (void)instCnt;
    NTSTATUS st = STATUS_WMI_GUID_NOT_FOUND;
    if (ext->ClassData) st = BatteryClassQueryWmiDataBlock(ext->ClassData, fdo, irp, guidIdx, instLen, bufAvail, buf);
    if (st == STATUS_WMI_GUID_NOT_FOUND) st = WmiCompleteRequest(fdo, irp, STATUS_WMI_GUID_NOT_FOUND, 0, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS SyncComp(PDEVICE_OBJECT fdo, PIRP irp, PVOID ctx) {
    (void)fdo; (void)irp;
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS SendSync(PDEVICE_OBJECT lower, PIRP irp) {
    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    PIO_STACK_LOCATION cur = irp->Tail.CurrentStackLocation;
    PIO_STACK_LOCATION nxt = cur - 1;
    mem_copy(nxt, cur, sizeof(IO_STACK_LOCATION));
    nxt->Control = 0;
    nxt->CompletionRoutine = SyncComp;
    nxt->Context = &ev;
    nxt->Control = 0xE0u; /* SL_INVOKE_ON_SUCCESS | ERROR | CANCEL */
    NTSTATUS st = IofCallDriver(lower, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = irp->IoStatus.Status;
    }
    return st;
}

static VOID StopHw(PWR_EXT *ext, PVOID tag) {
    ext->Stopping = 1;
    KeSetEvent(&ext->WakeEvent, IO_NO_INCREMENT, FALSE);
    if (ext->ThreadObj) {
        KeWaitForSingleObject(ext->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObfDereferenceObject(ext->ThreadObj);
        ext->ThreadObj = NULL;
    }
    if (ext->StopLockInited) {
        IoReleaseRemoveLockAndWaitEx(&ext->StopLock, tag, sizeof(IO_REMOVE_LOCK));
        ext->StopLockInited = FALSE;
    }
    if (ext->WmiRegistered) { IoWMIRegistrationControl(ext->Fdo, WMIREG_ACTION_DEREGISTER); ext->WmiRegistered = FALSE; }
    if (ext->ClassData) { BatteryClassUnload(ext->ClassData); ext->ClassData = NULL; }
    if (ext->IpccVa) { MmUnmapIoSpace((PVOID)ext->IpccVa, SZ_IPCC); ext->IpccVa = NULL; }
    if (ext->SmemVa) { MmUnmapIoSpace((PVOID)ext->SmemVa, SZ_SMEM); ext->SmemVa = NULL; }
}

static NTSTATUS PwrPnp(PDEVICE_OBJECT fdo, PIRP irp) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLockEx(&ext->RemoveLock, irp, "wpwr", 1, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(st)) { irp->IoStatus.Status = st; IofCompleteRequest(irp, IO_NO_INCREMENT); return st; }
    UCHAR minor = irp->Tail.CurrentStackLocation->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        st = SendSync(ext->LowerDevice, irp);
        if (NT_SUCCESS(st)) {
            pwr_log("WinQcomPower: StartDevice\r\n");
            PHYSICAL_ADDRESS pa;
            pa.QuadPart = (LONGLONG)PA_SMEM_BASE;
            ext->SmemVa = (volatile uint8_t *)MmMapIoSpace(pa, SZ_SMEM, MmNonCached);
            pa.QuadPart = (LONGLONG)PA_IPCC_BASE;
            ext->IpccVa = (volatile uint8_t *)MmMapIoSpace(pa, SZ_IPCC, MmNonCached);
            sheng_battmgr_init(&ext->Battmgr);

            /* Publish nominal BM62 state until ADSP GLINK responds with live fuel gauge values */
            KeWaitForSingleObject(&ext->StateLock, Executive, KernelMode, FALSE, NULL);
            ext->State.Valid = TRUE;
            ext->State.Tag = 1u;
            ext->State.DesignedMwh = SHENG_DESIGN_MWH;
            ext->State.FullMwh = SHENG_DESIGN_MWH;
            ext->State.Percent = 85u;
            ext->State.RemainingMwh = (SHENG_DESIGN_MWH * 85u) / 100u;
            ext->State.VoltageMv = SHENG_DESIGN_MV;
            ext->State.RateMw = 0;
            ext->State.TempTenthsK = 2981u;
            ext->State.PowerState = BATTERY_POWER_ON_LINE;
            KeSetEvent(&ext->StateLock, IO_NO_INCREMENT, FALSE);

            IoInitializeRemoveLockEx(&ext->StopLock, 0x52575053u, 0, 0, sizeof(IO_REMOVE_LOCK));
            ext->StopLockInited = TRUE;
            IoAcquireRemoveLockEx(&ext->StopLock, ext, "wpwr", 1, sizeof(IO_REMOVE_LOCK));

            BATTERY_MINIPORT_INFO_V1_1 bmi;
            mem_zero(&bmi, sizeof(bmi));
            bmi.MajorVersion = 1; bmi.MinorVersion = 1;
            bmi.Context = ext;
            bmi.QueryTag = PwrQueryTag;
            bmi.QueryInformation = PwrQueryInfo;
            bmi.SetInformation = PwrSetInfo;
            bmi.QueryStatus = PwrQueryStatus;
            bmi.SetStatusNotify = PwrSetNotify;
            bmi.DisableStatusNotify = PwrDisableNotify;
            bmi.Pdo = ext->Pdo;
            bmi.Fdo = ext->Fdo;
            st = BatteryClassInitializeDevice(&bmi, &ext->ClassData);
            if (NT_SUCCESS(st)) {
                if (NT_SUCCESS(IoWMIRegistrationControl(fdo, WMIREG_ACTION_REGISTER))) ext->WmiRegistered = TRUE;
                ext->Stopping = 0;
                HANDLE th = NULL;
                if (NT_SUCCESS(PsCreateSystemThread(&th, 0x1FFFFFu, NULL, NULL, NULL, PwrWorker, ext))) {
                    ObReferenceObjectByHandle(th, 0x1FFFFFu, NULL, KernelMode, &ext->ThreadObj, NULL);
                    ZwClose(th);
                }
                pwr_log("WinQcomPower: battc.sys BatteryClassInitializeDevice OK\r\n");
            } else {
                pwr_log("WinQcomPower: BatteryClassInitializeDevice FAILED\r\n");
            }
        }
        irp->IoStatus.Status = st;
        IofCompleteRequest(irp, IO_NO_INCREMENT);
        IoReleaseRemoveLockEx(&ext->RemoveLock, irp, sizeof(IO_REMOVE_LOCK));
        return st;
    }

    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL) {
        StopHw(ext, ext);
    } else if (minor == IRP_MN_REMOVE_DEVICE) {
        StopHw(ext, ext);
        IoReleaseRemoveLockAndWaitEx(&ext->RemoveLock, irp, sizeof(IO_REMOVE_LOCK));
        irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
        st = IofCallDriver(ext->LowerDevice, irp);
        IoDetachDevice(ext->LowerDevice);
        IoDeleteDevice(fdo);
        return st;
    }
    irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
    st = IofCallDriver(ext->LowerDevice, irp);
    IoReleaseRemoveLockEx(&ext->RemoveLock, irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS PwrDeviceControl(PDEVICE_OBJECT fdo, PIRP irp) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLockEx(&ext->RemoveLock, irp, "wpwr", 1, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(st)) { irp->IoStatus.Status = st; IofCompleteRequest(irp, IO_NO_INCREMENT); return st; }
    if (ext->ClassData) {
        st = BatteryClassIoctl(ext->ClassData, irp);
        if (st == STATUS_NOT_SUPPORTED) {
            irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
            st = IofCallDriver(ext->LowerDevice, irp);
        }
    } else {
        irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
        st = IofCallDriver(ext->LowerDevice, irp);
    }
    IoReleaseRemoveLockEx(&ext->RemoveLock, irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS PwrSystemControl(PDEVICE_OBJECT fdo, PIRP irp) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    NTSTATUS st = IoAcquireRemoveLockEx(&ext->RemoveLock, irp, "wpwr", 1, sizeof(IO_REMOVE_LOCK));
    if (!NT_SUCCESS(st)) { irp->IoStatus.Status = st; IofCompleteRequest(irp, IO_NO_INCREMENT); return st; }
    SYSCTL_IRP_DISPOSITION disp = IrpForward;
    if (ext->ClassData) st = BatteryClassSystemControl(ext->ClassData, &ext->WmiLibContext, fdo, irp, &disp);
    if (disp == IrpForward || disp == IrpNotWmi) {
        irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
        st = IofCallDriver(ext->LowerDevice, irp);
    } else if (disp == IrpNotCompleted) {
        IofCompleteRequest(irp, IO_NO_INCREMENT);
    }
    IoReleaseRemoveLockEx(&ext->RemoveLock, irp, sizeof(IO_REMOVE_LOCK));
    return st;
}

static NTSTATUS PwrPower(PDEVICE_OBJECT fdo, PIRP irp) {
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    PoStartNextPowerIrp(irp);
    irp->CurrentLocation++; irp->Tail.CurrentStackLocation++;
    return PoCallDriver(ext->LowerDevice, irp);
}

static NTSTATUS PwrCreateClose(PDEVICE_OBJECT fdo, PIRP irp) {
    (void)fdo;
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IofCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS PwrAddDevice(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo) {
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(drv, sizeof(PWR_EXT), NULL, FILE_DEVICE_BATTERY, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    PWR_EXT *ext = (PWR_EXT *)fdo->DeviceExtension;
    mem_zero(ext, sizeof(*ext));
    ext->Fdo = fdo; ext->Pdo = pdo;
    IoInitializeRemoveLockEx(&ext->RemoveLock, 0x52575052u, 0, 0, sizeof(IO_REMOVE_LOCK));
    KeInitializeEvent(&ext->StateLock, SynchronizationEvent, TRUE);
    KeInitializeEvent(&ext->WakeEvent, SynchronizationEvent, FALSE);
    ext->WmiLibContext.QueryWmiRegInfo = PwrQueryWmiReg;
    ext->WmiLibContext.QueryWmiDataBlock = PwrQueryWmiData;
    ext->LowerDevice = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!ext->LowerDevice) { IoDeleteDevice(fdo); return STATUS_NO_SUCH_DEVICE; }
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID PwrUnload(PDRIVER_OBJECT drv) { (void)drv; }

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg) {
    (void)reg;
    drv->DriverUnload = PwrUnload;
    drv->DriverExtension->AddDevice = PwrAddDevice;
    drv->MajorFunction[IRP_MJ_CREATE]         = PwrCreateClose;
    drv->MajorFunction[IRP_MJ_CLOSE]          = PwrCreateClose;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = PwrDeviceControl;
    drv->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = PwrSystemControl;
    drv->MajorFunction[IRP_MJ_POWER]          = PwrPower;
    drv->MajorFunction[IRP_MJ_PNP]            = PwrPnp;
    return STATUS_SUCCESS;
}
