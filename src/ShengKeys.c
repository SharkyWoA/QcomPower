/*
 * WinShengKeys.c - Mainline-grade Zero-Polling Interrupt-Driven Physical Buttons
 * HIDClass Minidriver for Xiaomi Pad 6S Pro (sheng, SM8550 / PMK8550 + PM8550).
 *
 * Hardware (verified against UniXNU-sheng ButtonProbe.cpp & sm8550-xiaomi-sheng.dts):
 *   - SPMI Arbiter v7:
 *       CORE   = 0x0C400000 (0x3000)
 *       CNFG   = 0x0C42D000 (0x4000)
 *       OBSRVR = 0x0C440000 (read-only)
 *       CHNLS  = 0x0C500000 (owner EE=0 write channels + per-APID IRQ regs)
 *       INTR   = 0x0C4C0000 (owner EE=0 accumulated interrupt status words)
 *   - PDC v3.2 = 0x0B220000 (0x2000): pin 1 -> GIC SPI 481 (ACPI GSIV 513 / 0x201)
 *   - PMK8550 PON_HLOS (SID 0, PPID 0x013): bit 7 = Power, bit 6 = Volume Down
 *   - PM8550  GPIO 6   (SID 1, PPID 0x18D): bit 0 = Volume Up (active low)
 *
 * Architecture:
 *   - ZERO polling! Connects ACPI GSIV 513 via IoConnectInterruptEx.
 *   - ISR acknowledges SPMI arbiter + peripheral latched IRQ, queues DPC -> WorkItem.
 *   - WorkItem reads real-time status via SPMI Observer and completes HID READ_REPORT IRP.
 *   - Standard Windows HID Collections:
 *       Report ID 1: Consumer Control (Vol Up 0xE9, Vol Down 0xEA)
 *       Report ID 2: Generic Desktop System Control (System Power Down 0x81)
 *       Report ID 3: Vendor FF58 Power + Volume events and listener mask
 *       Reports 4 and 5: Vendor FF58 rear torch power/status and brightness
 *   - Write-through log: C:\Users\Public\winsheng_keys.log
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"
#include "sm8550_tlmm.h"
#include "shengkeys_hall.h"
#include "ShengKeyChords.h"
#include "ShengTorch.h"
/* Leave room for decisions on tablets with a full 64 KiB bring-up log. */
#define WS_LOG_MAX_BYTES (256U * 1024U)
#include "win_file_log.h"
#include "WinShengFpcWakeIpc.h"

#define KEYS_VENDOR_ID      0x2717U /* Xiaomi */
#define KEYS_PRODUCT_ID     0x5850U /* Sheng Keys */

#define PA_SPMI_CORE        0x0C400000ULL
#define PA_SPMI_CNFG        0x0C42D000ULL
#define PA_SPMI_OBSRVR      0x0C440000ULL
#define PA_SPMI_INTR        0x0C4C0000ULL
#define PA_SPMI_CHNLS       0x0C500000ULL
#define PA_PDC              0x0B220000ULL

#define SPMI_FEATURES       0x0004U
#define SPMI_APID_MAP       0x2000U
#define SPMI_OBS_STRIDE     0x0020U
#define SPMI_CHNL_STRIDE    0x1000U
#define SPMI_ACC_ENABLE     0x0100U
#define SPMI_IRQ_STATUS     0x0104U
#define SPMI_IRQ_CLEAR      0x0108U

#define PPID_PON_HLOS       0x013U
#define PPID_PM8550_GPIO6   0x18DU
#define PON_WAKE_IRQ        (1U << 8) /* Display was off at the power IRQ. */
#define KEYS_UNKNOWN_IRQ     (1U << 9) /* No status bits, acknowledge without synthesizing a tap. */
#define PON_CANCELLED_CLOSE (1U << 10) /* Watchdog saw the power IRQ before the worker. */
#define BIT_POWER           (1U << 7)
#define BIT_RESIN_VOLDN     (1U << 6)
#define BIT_GPIO_VOLUP      (1U << 0)

#define REG_RT_STS          0x10U
#define REG_SET_TYPE        0x11U
#define REG_POL_HIGH        0x12U
#define REG_POL_LOW         0x13U
#define REG_LATCHED_CLR     0x14U
#define REG_LATCHED_STS     0x18U
#define REG_EN_SET          0x15U

#define PDC_PIN             1U
#define PDC_VERSION         0x1000U
#define PDC_IRQ_CFG         0x0110U
#define PDC_ENABLE_BANK     0x0010U

static const uint8_t g_KeysReportDesc[] = {
    /* Collection 1: Consumer Control (Volume Up / Down) */
    0x05, 0x0C,       /* Usage Page (Consumer) */
    0x09, 0x01,       /* Usage (Consumer Control) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x01,       /*   Report ID (1) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x02,       /*   Report Count (2) */
    0x09, 0xE9,       /*   Usage (Volume Increment) */
    0x09, 0xEA,       /*   Usage (Volume Decrement) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */
    0x75, 0x06,       /*   Report Size (6) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x03,       /*   Input (Const) */
    0xC0,             /* End Collection */

    /* Collection 2: System Control (Power Down 0x81 / Sleep 0x82 / Wake Up 0x83) */
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x80,       /* Usage (System Control) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, 0x02,       /*   Report ID (2) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x03,       /*   Report Count (3) */
    0x09, 0x81,       /*   Usage (System Power Down) */
    0x09, 0x82,       /*   Usage (System Sleep - Hall Lid Close) */
    0x09, 0x83,       /*   Usage (System Wake Up - Hall Lid Open) */
    0x81, 0x02,       /*   Input (Data, Var, Abs) */
    0x75, 0x05,       /*   Report Size (5) */
    0x95, 0x01,       /*   Report Count (1) */
    0x81, 0x03,       /*   Input (Const) */
    0xC0,             /* End Collection */

    /* Vendor-defined Power + Volume events and listener mask. */
    0x06, 0x58, 0xFF, 0x09, 0x01, 0xA1, 0x01,
    0x85, CHORD_REPORT, 0x15, 0x00, 0x25, 0x03, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x02, 0x81, 0x02, /* Input: 1 Up, 2 Down */
    0x09, 0x03, 0xB1, 0x02, /* Feature: enabled mask */
    0xC0,

    /* Independent feature-only collection, FF58:4. Two-byte reports.
     * GET 4 status, SET 4 off/start/renew. GET/SET 5 level 1..16. */
    0x06, 0x58, 0xFF, 0x09, 0x04, 0xA1, 0x01,
    0x85, TORCH_POWER_REPORT, 0x15, 0x00, 0x25, 0x08, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x05, 0xB1, 0x02,
    0x85, TORCH_LEVEL_REPORT, 0x15, 0x01, 0x25, TORCH_LEVELS,
    0x09, 0x06, 0xB1, 0x02, 0xC0
};

static const HID_DESCRIPTOR g_KeysHidDesc = {
    sizeof(HID_DESCRIPTOR), 0x21, 0x0100, 0x00, 0x01,
    { { 0x22, (USHORT)sizeof(g_KeysReportDesc) } }
};

typedef struct _KEYS_EXT {
    volatile void *core_va;
    volatile void *cnfg_va;
    volatile void *obs_va;
    volatile void *intr_va;
    volatile void *chn_va;
    volatile void *pdc_va;
    volatile void *tlmm_va;
    size_t         obs_sz;
    size_t         chn_sz;
    uint32_t       apids;
    int            pon_apid;
    int            gpio_apid;
    CHORD_STATE    keys; /* pending_lock protects input, lease and queued reports. */
    int            torch_apid;
    TORCH_CONTROL  torch;       /* pending_lock */
    TORCH_HW       torch_hw;    /* watchdog only */
    BOOLEAN        torch_cleanup;
    PIRP           torch_power_irp[2]; /* SystemPowerState / DevicePowerState */
    PDEVICE_OBJECT torch_power_next;
    uint32_t       spurious;
    uint32_t       irq_count;
    PKINTERRUPT    irq_obj;
    KDPC           irq_dpc;
    PIO_WORKITEM   work_item;
    HID_READ_SLOT  read;
    EX_RUNDOWN_REF rundown;
    volatile LONG  work_queued;
    volatile LONG  stopping;
    volatile LONG  resume_pending;
    volatile uint64_t isr_latched_pon; /* High word is the first Power IRQ generation. */
    volatile uint64_t power_irq_ms; /* Published before BIT_POWER, read before rearming PON. */
    volatile ULONG isr_latched_gpio;
    uint32_t       pdc_ver;
    KEVENT         wd_exited;
    KEVENT         wd_wake_ev;
    PVOID          wd_thread;
    PVOID          lpe_cb_handle;
    volatile LONG  in_s0ix;
    BOOLEAN        draining;
    KSPIN_LOCK     pending_lock;
    PCALLBACK_OBJECT hall_cb_obj;
    PVOID          hall_cb_reg;
    SHENGKEYS_HALL hall; /* pending_lock serializes decisions with report order. */
    /* Fingerprint wake-on-touch bridge (WinShengFpc.sys -> HID System Wake Up) */
    PCALLBACK_OBJECT fpc_wake_cb_obj;
    PVOID          fpc_wake_cb_reg;
    uint64_t       fpc_wake_last_ms; /* pending_lock: 2s re-trigger throttle. */
} KEYS_EXT;

static KEYS_EXT *get_ext(PDEVICE_OBJECT Dev) {
    HID_DEVICE_EXTENSION *h = (HID_DEVICE_EXTENSION *)Dev->DeviceExtension;
    return (KEYS_EXT *)h->MiniDeviceExtension;
}

static volatile void *kmap(uint64_t pa, size_t sz) {
    PHYSICAL_ADDRESS p = { .QuadPart = (LONGLONG)pa };
    return MmMapIoSpace(p, sz, MmNonCached);
}

static BOOLEAN spmi_obs_read8(KEYS_EXT *ext, int apid, uint8_t reg, uint8_t *out) {
    uint32_t off = (uint32_t)apid * SPMI_OBS_STRIDE;
    /* Opcode 1 = EXT_READL, reg at bits 4..11, byte_cnt=0 (1 byte) */
    mmio_write32(ext->obs_va, off + 0x00U, (1U << 27) | ((uint32_t)reg << 4));
    for (uint32_t i = 0; i < 1000U; i++) {
        uint32_t st = mmio_read32(ext->obs_va, off + 0x08U);
        if (st & 1U) {
            if (st & 0xFEU) return FALSE;
            *out = (uint8_t)(mmio_read32(ext->obs_va, off + 0x18U) & 0xFFU);
            return TRUE;
        }
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

static void spmi_post_write8(KEYS_EXT *ext, int apid, uint8_t reg, uint8_t val) {
    uint32_t off = (uint32_t)apid * SPMI_CHNL_STRIDE;
    mmio_write32(ext->chn_va, off + 0x10U, (uint32_t)val);
    /* Opcode 0 = EXT_WRITEL */
    mmio_write32(ext->chn_va, off + 0x00U, ((uint32_t)reg << 4));
}

static BOOLEAN spmi_wait_write(KEYS_EXT *ext, int apid) {
    uint32_t off = (uint32_t)apid * SPMI_CHNL_STRIDE;
    for (uint32_t i = 0; i < 1000U; i++) {
        uint32_t st = mmio_read32(ext->chn_va, off + 0x08U);
        if (st & 1U) return (st & 0xFEU) == 0U;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

static BOOLEAN spmi_chn_write8(KEYS_EXT *ext, int apid, uint8_t reg, uint8_t val) {
    spmi_post_write8(ext, apid, reg, val);
    return spmi_wait_write(ext, apid);
}

static int spmi_find_apid(KEYS_EXT *ext, uint32_t ppid) {
    int found = -1;
    for (uint32_t i = 0; i < ext->apids; i++) {
        uint32_t map = mmio_read32(ext->core_va, SPMI_APID_MAP + 4U * i);
        if (!map || ((map >> 8) & 0xFFFU) != ppid) continue;
        BOOLEAN irq_owner = ((map >> 24) & 1U) != 0U;
        uint32_t owner = mmio_read32(ext->cnfg_va, 4U * i) & 7U;
        if (irq_owner && owner == 0U) found = (int)i;
    }
    return found;
}

static BOOLEAN arm_peripheral(KEYS_EXT *ext, int apid, uint8_t bits) {
    for (int attempt = 0; attempt < 4; attempt++) {
        uint8_t type = 0, hi = 0, lo = 0;
        if (spmi_obs_read8(ext, apid, REG_SET_TYPE, &type) &&
            spmi_obs_read8(ext, apid, REG_POL_HIGH, &hi) &&
            spmi_obs_read8(ext, apid, REG_POL_LOW, &lo) &&
            spmi_chn_write8(ext, apid, REG_SET_TYPE, (uint8_t)(type | bits)) &&
            spmi_chn_write8(ext, apid, REG_POL_HIGH, (uint8_t)(hi | bits)) &&
            spmi_chn_write8(ext, apid, REG_POL_LOW, (uint8_t)(lo | bits)) &&
            spmi_chn_write8(ext, apid, REG_LATCHED_CLR, bits) &&
            spmi_chn_write8(ext, apid, REG_EN_SET, bits)) {
            mmio_write32(ext->chn_va, (uint32_t)apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE, 1U);
            return TRUE;
        }
        ws_sleep_ms(25);
    }
    return FALSE;
}

/* The IRQ has already been acknowledged. Retry a transient observer error
 * here, since a held key need not interrupt again until it is released. */
static BOOLEAN keys_read_status(KEYS_EXT *ext, int apid, uint8_t *value) {
    if (apid < 0) return FALSE;
    for (unsigned i = 0; i < 3; ++i)
        if (spmi_obs_read8(ext, apid, REG_RT_STS, value)) return TRUE;
    return FALSE;
}

static KEY_SAMPLE read_pressed_mask(KEYS_EXT *ext) {
    uint8_t pon, gpio;
    KEY_SAMPLE sample = {0};
    if (keys_read_status(ext, ext->pon_apid, &pon)) {
        sample.valid_mask |= MASK_POWER | MASK_VOL_DOWN;
        if (pon & BIT_POWER) sample.mask |= MASK_POWER;
        if (pon & BIT_RESIN_VOLDN) sample.mask |= MASK_VOL_DOWN;
    }
    if (keys_read_status(ext, ext->gpio_apid, &gpio)) {
        sample.valid_mask |= MASK_VOL_UP;
        if ((gpio & BIT_GPIO_VOLUP) == 0U) sample.mask |= MASK_VOL_UP;
    }
    return sample;
}

static uint32_t keys_hall_sample(KEYS_EXT *ext) {
    uint32_t mask = 0;
    if (!sm8550_gpio_read(ext->tlmm_va, SHENG_GPIO_HALL_LID)) mask |= SHENG_HALL_LID;
    if (!sm8550_gpio_read(ext->tlmm_va, SHENG_GPIO_HALL_TABLET)) mask |= SHENG_HALL_TABLET;
    return mask;
}

static uint64_t keys_now_ms(void) {
    LARGE_INTEGER freq;
    uint64_t ticks = (uint64_t)KeQueryPerformanceCounter(&freq).QuadPart;
    uint64_t hz = (uint64_t)freq.QuadPart;
    return (ticks / hz) * 1000U + (ticks % hz) * 1000U / hz;
}

/* Only the watchdog talks to the flash peripheral. The button ISR and the
 * worker use different APIDs. Check bus 0 ownership even after resume. */
static int torch_owned(KEYS_EXT *ext, uint32_t apid) {
    return apid < ext->apids &&
           ((mmio_read32(ext->core_va, SPMI_APID_MAP + 4U * apid) >> 8) & 0xfffU) == 0x1eeU &&
           (mmio_read32(ext->cnfg_va, 4U * apid) & 7U) == 0;
}

static int torch_read(void *ctx, uint8_t reg, uint8_t *val) {
    KEYS_EXT *ext = ctx;
    return torch_owned(ext, ext->torch_apid) && spmi_obs_read8(ext, ext->torch_apid, reg, val);
}

static int torch_write(void *ctx, uint8_t reg, uint8_t val) {
    KEYS_EXT *ext = ctx;
    if (!torch_owned(ext, ext->torch_apid)) return 0;
    TORCH_HW *hw = &ext->torch_hw;
    int live_adjust = reg == 0x42 && (hw->dirty & (1U << T_ENABLE));
    if (live_adjust || (reg == 0x4e && (val & 1)) || (reg == 0x46 && (val & 0x80))) {
        /* Serialize just the two MMIO stores with stop/suspend. Poll for
         * completion at PASSIVE_LEVEL after releasing the spin lock. */
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        uint64_t now = keys_now_ms();
        uint8_t code = live_adjust ? val & 0x7f : hw->current;
        int arm = (live_adjust ? torch_active(&ext->torch) : ext->torch.state == TORCH_STARTING) &&
                  code <= torch_code(hw, TORCH_LEVELS, now) &&
                  !ext->torch.blocked && !torch_expired(&ext->torch, now) &&
                  !__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE);
        if (arm) spmi_post_write8(ext, ext->torch_apid, reg, val);
        KeReleaseSpinLock(&ext->pending_lock, irql);
        return arm && spmi_wait_write(ext, ext->torch_apid);
    }
    return spmi_chn_write8(ext, ext->torch_apid, reg, val);
}

/* No IRQ routing required. Reject ambiguous mappings and non-APPS owners. */
static int torch_find_apid(KEYS_EXT *ext, uint32_t ver) {
    int found = -1;
    if ((ver >> 28) != 7) return -1;
    for (uint32_t i = 0; i < ext->apids; ++i) {
        if (!torch_owned(ext, i)) continue;
        if (found >= 0) return -1;
        found = (int)i;
    }
    return found;
}

static int keys_torch_cleanup(KEYS_EXT *ext) {
    TORCH_HW *h = &ext->torch_hw;
    if (!h->dirty) return 1;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (torch_stop(h, ext)) {
            h->next_peak = keys_now_ms() + TORCH_PEAK_MS;
            return 1;
        }
        ws_sleep_ms(2);
    }
    return 0;
}

/* A power-down that races a live torch is deferred to the watchdog. It
 * forwards the IRP after bounded cleanup, even on a permanent bus error.
 * No blocking waits in power dispatch, and no periodic retries in Dx. */
static void keys_torch_forward_power(KEYS_EXT *ext) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    PIRP device = ext->torch_power_irp[DevicePowerState];
    PIRP system = ext->torch_power_irp[SystemPowerState];
    PDEVICE_OBJECT next = ext->torch_power_next;
    ext->torch_power_irp[DevicePowerState] = ext->torch_power_irp[SystemPowerState] = NULL;
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (device) {
        PoStartNextPowerIrp(device);
        (void)PoCallDriver(next, device);
    }
    if (system) {
        PoStartNextPowerIrp(system);
        (void)PoCallDriver(next, system);
    }
}

/* A pending Dx is still ours. Once forwarded, even a failed cleanup
 * must wait until successful D0 completion before retrying the bus. */
static int keys_torch_in_dx(const KEYS_EXT *ext) {
    return (ext->torch.blocked & KEYS_DEVICE_SLEEP) && !ext->torch_power_irp[DevicePowerState];
}

/* Return the next absolute deadline, or zero for no torch work. */
static uint64_t keys_torch_tick(KEYS_EXT *ext) {
    TORCH_CONTROL *c = &ext->torch;
    TORCH_HW *h = &ext->torch_hw;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    uint8_t state = c->state, level = c->requested;
    uint64_t now = keys_now_ms();
    int expired = torch_active(c) && torch_expired(c, now);
    int run = torch_active(c) && !expired && !c->blocked;
    int idle = (!torch_active(c) && state != TORCH_STOPPING && !ext->torch_cleanup) ||
               keys_torch_in_dx(ext);
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (idle) return 0;

    uint8_t result = expired ? TORCH_TIMEOUT : TORCH_OFF;
    /* Leave a small scheduling margin for the current write. If the I/O
     * itself crosses this point, the next deadline is already due. */
    uint64_t sample = state == TORCH_STARTING ? now : now + 25U;
    if (run) {
        result = state == TORCH_STARTING ? torch_start(h, ext, level, now)
                                        : torch_update(h, ext, level, sample);
    }
    irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    now = keys_now_ms();
    if (c->state == TORCH_STOPPING || c->blocked ||
        __atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) result = TORCH_OFF;
    else if (torch_active(c) && torch_expired(c, now)) result = TORCH_TIMEOUT;
    if (result == TORCH_ON) {
        c->state = TORCH_ON;
        c->applied = level;
        uint64_t next = now + 250U;
        if (h->peak_end > sample && h->peak_end - 25U < next) next = h->peak_end - 25U;
        if (c->expires < next) next = c->expires;
        if (c->end < next) next = c->end;
        KeReleaseSpinLock(&ext->pending_lock, irql);
        return next;
    }
    c->state = TORCH_STOPPING;
    KeReleaseSpinLock(&ext->pending_lock, irql);

    int clean = keys_torch_cleanup(ext);
    irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    ext->torch_cleanup = !clean;
    if (!ext->keys.display_registered || ext->torch_apid < 0) result = TORCH_UNSUPPORTED;
    c->state = clean ? result : TORCH_FAULT;
    int dx = (c->blocked & KEYS_DEVICE_SLEEP) != 0;
    KeReleaseSpinLock(&ext->pending_lock, irql);
    keys_torch_forward_power(ext);
    return clean || dx ? 0 : keys_now_ms() + 1000U;
}

/* Keep the independent display, device and system sleep bits in sync.
 * The caller holds pending_lock for the entire transition. */
static void keys_suspend_locked(KEYS_EXT *ext, uint8_t reason, int entering) {
    keys_suspend(&ext->keys, reason, entering);
    torch_block(&ext->torch, reason, entering);
}

static NTSTATUS keys_torch_feature(KEYS_EXT *ext, HID_XFER_PACKET *p, int write) {
    NTSTATUS result = STATUS_SUCCESS;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    TORCH_CONTROL *c = &ext->torch;
    if (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) {
        result = STATUS_DEVICE_NOT_READY;
    } else if (write) {
        if (ext->torch_cleanup || !torch_request(c, p->reportId, p->reportBuffer[1], keys_now_ms()))
            result = STATUS_INVALID_PARAMETER;
    } else {
        p->reportBuffer[0] = p->reportId;
        p->reportBuffer[1] = p->reportId == TORCH_POWER_REPORT ? torch_status(c)
                             : c->state == TORCH_ON ? c->applied : c->requested;
    }
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (write && NT_SUCCESS(result)) KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
    return result;
}

/* Both producers and READ_REPORT enqueue first, then drain. Complete IRPs
 * outside the spin lock, with a single drainer even on synchronous reentry. */
static void drain_reports(KEYS_EXT *ext) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    if (ext->draining) {
        KeReleaseSpinLock(&ext->pending_lock, irql);
        return;
    }
    ext->draining = TRUE;
    KEY_QUEUE *q = &ext->keys.queue;
    while (q->tail != q->head && !__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) {
        /* Expiry can occur while a read is suspended or during completion. */
        chord_mask(&ext->keys, keys_now_ms());
        if (q->tail == q->head) break;
        PIRP irp = hid_take_read(&ext->read, FALSE);
        if (!irp) break;
        KEY_REPORT pkt = keys_take_report(q);
        ((uint8_t *)irp->UserBuffer)[0] = pkt.id;
        ((uint8_t *)irp->UserBuffer)[1] = pkt.bits;
        KeReleaseSpinLock(&ext->pending_lock, irql);
        hid_complete_irp(irp, STATUS_SUCCESS, 2);
        irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    }
    ext->draining = FALSE;
    KeReleaseSpinLock(&ext->pending_lock, irql);
}

static void keys_rearm_pdc(KEYS_EXT *ext) {
    if (!ext->pdc_va) return;
    if (ext->pdc_ver >= 0x30200U) {
        mmio_write32(ext->pdc_va, PDC_IRQ_CFG + 4U * PDC_PIN, (1U << 3) | 4U);
    } else {
        mmio_write32(ext->pdc_va, PDC_IRQ_CFG + 4U * PDC_PIN, 4U);
        uint32_t en = mmio_read32(ext->pdc_va, PDC_ENABLE_BANK);
        mmio_write32(ext->pdc_va, PDC_ENABLE_BANK, en | (1U << PDC_PIN));
    }
}

static void keys_rearm_all(KEYS_EXT *ext, const char *reason) {
    if (ext->pon_apid >= 0) {
        (void)arm_peripheral(ext, ext->pon_apid, BIT_POWER | BIT_RESIN_VOLDN);
    }
    if (ext->gpio_apid >= 0) {
        (void)arm_peripheral(ext, ext->gpio_apid, BIT_GPIO_VOLUP);
    }
    keys_rearm_pdc(ext);
    /* Preserve the pre-resume mask until the worker reports any power edge. */
    ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", reason);
}

static VOID KeysWorkRoutine(PDEVICE_OBJECT Dev, PVOID Ctx) {
    (void)Dev;
    KEYS_EXT *ext = (KEYS_EXT *)Ctx;

    if (__atomic_exchange_n(&ext->resume_pending, 0, __ATOMIC_ACQ_REL) != 0) {
        keys_rearm_all(ext, "KeysRecover: re-armed PON+GPIO6+PDC\r\n");
    }

    /* Clear latched SPMI peripheral IRQs at PASSIVE_LEVEL (never spin 5ms inside DIRQL ISR!) */
    /* Transfer IRQ ownership under the same lock used to commit Hall sleep. */
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    uint64_t batch = __atomic_exchange_n(&ext->isr_latched_pon, 0, __ATOMIC_ACQ_REL);
    ULONG lpon = (ULONG)batch;
    uint32_t generation = (lpon & BIT_POWER) ? (uint32_t)(batch >> 32) : ext->keys.generation;
    uint64_t power_irq_ms = (lpon & BIT_POWER) ?
        __atomic_load_n(&ext->power_irq_ms, __ATOMIC_ACQUIRE) : 0;
    uint32_t was_power = ext->keys.last_mask & MASK_POWER;
    BOOLEAN cancelled = (lpon & PON_CANCELLED_CLOSE) ||
                        ((lpon & BIT_POWER) && ext->hall.deadline_ms);
    if (cancelled) ext->hall.deadline_ms = 0;
    KeReleaseSpinLock(&ext->pending_lock, irql);
    ULONG lgpio = __atomic_exchange_n(&ext->isr_latched_gpio, 0U, __ATOMIC_ACQ_REL);
    if (lpon && ext->pon_apid >= 0) {
        /* PON shares a masked APID. Collect the other button if it
         * latched between the arbiter snapshot and peripheral W1C. */
        uint8_t pending;
        if (spmi_obs_read8(ext, ext->pon_apid, REG_LATCHED_STS, &pending))
            lpon |= pending & (BIT_POWER | BIT_RESIN_VOLDN);
        uint8_t ack = (lpon & KEYS_UNKNOWN_IRQ) ? BIT_POWER | BIT_RESIN_VOLDN : (uint8_t)lpon;
        for (int tries = 0; tries < 3; tries++) {
            if (spmi_chn_write8(ext, ext->pon_apid, REG_LATCHED_CLR, ack)) break;
            ws_sleep_ms(2);
        }
        mmio_write32(ext->chn_va, (uint32_t)ext->pon_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE, 1U);
    }
    if (lgpio && ext->gpio_apid >= 0) {
        uint8_t pending;
        if (!(lgpio & BIT_GPIO_VOLUP) &&
            spmi_obs_read8(ext, ext->gpio_apid, REG_LATCHED_STS, &pending))
            lgpio |= pending & BIT_GPIO_VOLUP;
        for (int tries = 0; tries < 3; tries++) {
            if (spmi_chn_write8(ext, ext->gpio_apid, REG_LATCHED_CLR, BIT_GPIO_VOLUP)) break;
            ws_sleep_ms(2);
        }
        mmio_write32(ext->chn_va, (uint32_t)ext->gpio_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE, 1U);
    }

    KEY_SAMPLE sample = read_pressed_mask(ext);
    uint32_t first_volume = 0;
    /* A leading IRQ with an idle first level could be a complete tap or
     * a status read ahead of the settled level. Recheck only that case. */
    if ((lpon & BIT_POWER) && !was_power && !(sample.mask & MASK_POWER) &&
        (sample.valid_mask & MASK_POWER)) {
        ws_sleep_ms(1);
        KEY_SAMPLE retry = read_pressed_mask(ext);
        if (retry.mask & MASK_POWER) {
            first_volume = sample.mask & MASK_VOLUME;
            sample.mask = keys_merge_sample(sample.mask, retry);
            sample.valid_mask |= retry.valid_mask;
        }
    }
    BOOLEAN wake_timer = FALSE;
    const char *decision = NULL;
    uint32_t trace[6];
    irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    if (!__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) {
        BOOLEAN off = (lpon & PON_WAKE_IRQ) || __atomic_load_n(&ext->in_s0ix, __ATOMIC_ACQUIRE);
        uint32_t latched = first_volume | ((lpon & BIT_POWER) ? MASK_POWER : 0U) |
                           ((lpon & BIT_RESIN_VOLDN) ? MASK_VOL_DOWN : 0U) |
                           ((lgpio & BIT_GPIO_VOLUP) ? MASK_VOL_UP : 0U);
        trace[0] = ext->keys.last_mask;
        trace[1] = sample.mask;
        trace[2] = sample.valid_mask;
        trace[3] = latched;
        /* Power may have interrupted a Volume worker during the SPMI read. */
        if (!power_irq_ms && (sample.mask & MASK_POWER) &&
            (__atomic_load_n(&ext->isr_latched_pon, __ATOMIC_ACQUIRE) & BIT_POWER))
            power_irq_ms = __atomic_load_n(&ext->power_irq_ms, __ATOMIC_ACQUIRE);
        wake_timer = ext->keys.pending_volume != 0;
        cancelled = keys_process_sample_at(&ext->keys, &ext->hall, sample, latched, off,
                                           cancelled, generation, keys_now_ms(), power_irq_ms);
        wake_timer |= ext->keys.pending_volume != 0;
        trace[4] = ext->keys.mask;
        trace[5] = ext->keys.suspended;
        decision = ext->keys.decision;
        if (!decision && (latched & ~sample.valid_mask)) decision = "read-failed";
    }
    KeReleaseSpinLock(&ext->pending_lock, irql);
    drain_reports(ext);

    /* Clear work_queued ONLY after all SPMI writes complete (prevents concurrent re-entry on same work_item!) */
    __atomic_store_n(&ext->work_queued, 0, __ATOMIC_SEQ_CST);
    if (cancelled || wake_timer) KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
    if (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) == 0 &&
        (__atomic_load_n(&ext->isr_latched_pon, __ATOMIC_ACQUIRE) != 0U ||
         __atomic_load_n(&ext->isr_latched_gpio, __ATOMIC_ACQUIRE) != 0U ||
         __atomic_load_n(&ext->resume_pending, __ATOMIC_ACQUIRE) != 0)) {
        KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
    }
    /* Don't hold up the next sample or the torch watchdog on file I/O. */
    if (decision) {
        static const char *const labels[] = {" prev=", " now=", " valid=", " irq=", " lease=", " suspend="};
        char line[144];
        size_t pos = 0;
        ws_append_str(line, sizeof(line), &pos, "Chord ");
        ws_append_str(line, sizeof(line), &pos, decision);
        for (unsigned i = 0; i < 6; ++i) {
            ws_append_str(line, sizeof(line), &pos, labels[i]);
            ws_append_u64(line, sizeof(line), &pos, trace[i], 0);
        }
        ws_append_str(line, sizeof(line), &pos, "\r\n");
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", line);
    }
    ExReleaseRundownProtection(&ext->rundown);
}

/* GUID_CONSOLE_DISPLAY_STATE = {6fe69556-704a-47a0-8f24-c28d936fda47} (0=all displays off / Modern Standby, 1=on, 2=dim) */
static const uint8_t g_KeysGuidConsoleDisplayState[16] = {
    0x56, 0x95, 0xE6, 0x6F, 0x4A, 0x70, 0xA0, 0x47,
    0x8F, 0x24, 0xC2, 0x8D, 0x93, 0x6F, 0xDA, 0x47
};

static NTSTATUS NTAPI KeysDisplayStateCb(const void *SettingGuid, PVOID Value, ULONG ValueLength, PVOID Context) {
    (void)SettingGuid;
    KEYS_EXT *ext = (KEYS_EXT *)Context;
    if (!ext || !Value || ValueLength < sizeof(ULONG)) return STATUS_SUCCESS;
    LONG entering = (*(const ULONG *)Value == 0U) ? 1L : 0L;
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    LONG prev = __atomic_exchange_n(&ext->in_s0ix, entering, __ATOMIC_ACQ_REL);
    keys_suspend_locked(ext, KEYS_DISPLAY_OFF, entering);
    BOOLEAN release = entering && ext->keys.queue.delivered_volume;
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (release) drain_reports(ext);
    if (prev != entering) {
        KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

static VOID NTAPI KeysWatchdogThread(PVOID Context) {
    KEYS_EXT *ext = (KEYS_EXT *)Context;
    uint64_t check_at = 0;
    while (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) == 0) {
        uint64_t torch_at = keys_torch_tick(ext);
        /* An auto-reset event covers changes between unlocking and waiting.
         * Recheck the absolute deadline on every wake, including early ones. */
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        uint64_t deadline = ext->hall.deadline_ms;
        uint64_t now = keys_now_ms();
        BOOLEAN off = __atomic_load_n(&ext->in_s0ix, __ATOMIC_ACQUIRE) != 0;
        if (deadline && now >= deadline) {
            uint32_t live = keys_hall_sample(ext);
            BOOLEAN power_irq = (__atomic_load_n(&ext->isr_latched_pon, __ATOMIC_ACQUIRE) & BIT_POWER) != 0;
            if (off || (ext->keys.last_mask & MASK_POWER) || power_irq) {
                /* The worker takes the latch under pending_lock. Preserve the
                 * cancellation for this press before resetting the deadline. */
                if (power_irq)
                    __atomic_fetch_or(&ext->isr_latched_pon, PON_CANCELLED_CLOSE, __ATOMIC_RELEASE);
                /* Never queue a stale sleep while off or racing a power IRQ. */
                shengkeys_hall_init(&ext->hall, live);
            } else {
                uint8_t bits = shengkeys_hall_expire(&ext->hall, now, live);
                if (bits) {
                    keys_sleep(&ext->keys);
                    queue_system_locked(&ext->keys.queue, bits, TRUE);
                }
            }
            KeReleaseSpinLock(&ext->pending_lock, irql);
            drain_reports(ext);
            continue;
        }
        if (ext->keys.pending_volume) {
            int sampling = __atomic_load_n(&ext->work_queued, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&ext->isr_latched_pon, __ATOMIC_ACQUIRE) ||
                           __atomic_load_n(&ext->isr_latched_gpio, __ATOMIC_ACQUIRE);
            uint64_t volume_at = keys_volume_tick(&ext->keys, now, sampling);
            if (!volume_at) {
                KeReleaseSpinLock(&ext->pending_lock, irql);
                drain_reports(ext);
                continue;
            }
            if (!deadline || volume_at < deadline) deadline = volume_at;
        }
        KeReleaseSpinLock(&ext->pending_lock, irql);

        if (torch_at && (!deadline || torch_at < deadline)) deadline = torch_at;
        if (!off) {
            if (!check_at) check_at = now + 4000U;
            if (!deadline || check_at < deadline) deadline = check_at;
        } else check_at = 0;
        LARGE_INTEGER interval;
        interval.QuadPart = deadline > now ? -(LONGLONG)(deadline - now) * 10000LL : 0;
        (void)KeWaitForSingleObject(&ext->wd_wake_ev, Executive, KernelMode, FALSE,
                                    deadline ? &interval : NULL);
        if (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) != 0)
            break;
        if (__atomic_load_n(&ext->in_s0ix, __ATOMIC_ACQUIRE) || keys_now_ms() < check_at)
            continue;
        check_at = 0;
        if (!ext->chn_va || !ext->pdc_va || !ext->irq_obj)
            continue;
        if (__atomic_load_n(&ext->work_queued, __ATOMIC_ACQUIRE) != 0)
            continue;
        BOOLEAN need_rearm = FALSE;
        if (ext->pon_apid >= 0 &&
            (mmio_read32(ext->chn_va, (uint32_t)ext->pon_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE) & 1U) == 0U) {
            need_rearm = TRUE;
        }
        if (ext->gpio_apid >= 0 &&
            (mmio_read32(ext->chn_va, (uint32_t)ext->gpio_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE) & 1U) == 0U) {
            need_rearm = TRUE;
        }
        if (ext->pdc_ver >= 0x30200U) {
            uint32_t pcfg = mmio_read32(ext->pdc_va, PDC_IRQ_CFG + 4U * PDC_PIN);
            if ((pcfg & 0xFU) != ((1U << 3) | 4U)) need_rearm = TRUE;
        } else {
            uint32_t pen = mmio_read32(ext->pdc_va, PDC_ENABLE_BANK);
            if ((pen & (1U << PDC_PIN)) == 0U) need_rearm = TRUE;
        }
        if (need_rearm) {
            __atomic_store_n(&ext->resume_pending, 1, __ATOMIC_RELEASE);
            KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
        }
    }
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    int dx = keys_torch_in_dx(ext);
    KeReleaseSpinLock(&ext->pending_lock, irql);
    int failed = ext->torch_hw.dirty && (dx || !keys_torch_cleanup(ext));
    keys_torch_forward_power(ext);
    if (failed)
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStop: torch cleanup failed\r\n");
    KeSetEvent(&ext->wd_exited, 0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID KeysDpc(PKDPC Dpc, PVOID Ctx, PVOID A1, PVOID A2) {
    (void)Dpc; (void)A1; (void)A2;
    PDEVICE_OBJECT dev = (PDEVICE_OBJECT)Ctx;
    KEYS_EXT *ext = get_ext(dev);
    if (__atomic_exchange_n(&ext->work_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        if (ExAcquireRundownProtection(&ext->rundown)) {
            IoQueueWorkItem(ext->work_item, KeysWorkRoutine, CriticalWorkQueue, ext);
        } else {
            __atomic_store_n(&ext->work_queued, 0, __ATOMIC_RELEASE);
        }
    }
}

static BOOLEAN KeysIsr(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    (void)Interrupt;
    PDEVICE_OBJECT dev = (PDEVICE_OBJECT)ServiceContext;
    KEYS_EXT *ext = get_ext(dev);
    BOOLEAN ours = FALSE;

    for (uint32_t w = 0; w * 32U < ext->apids; w++) {
        uint32_t pending = mmio_read32(ext->intr_va, 4U * w);
        while (pending) {
            uint32_t bit = (uint32_t)__builtin_ctz(pending);
            int apid = (int)(w * 32U + bit);
            pending &= pending - 1U;
            /* The last accumulator word may extend beyond bus zero. */
            if ((uint32_t)apid >= ext->apids) continue;
            uint32_t off = (uint32_t)apid * SPMI_CHNL_STRIDE;
            if (apid != ext->pon_apid && apid != ext->gpio_apid) {
                /* Keep the dedicated PDC line usable on stray interrupts.
                 * Only mask an APPS IRQ owner, never clear another device's
                 * status or infer IRQ ownership from flash write access. */
                uint32_t map = mmio_read32(ext->core_va, SPMI_APID_MAP + 4U * (uint32_t)apid);
                if ((map & (1U << 24)) &&
                    !(mmio_read32(ext->cnfg_va, 4U * (uint32_t)apid) & 7U))
                    mmio_write32(ext->chn_va, off + SPMI_ACC_ENABLE, 0U);
                continue;
            }
            uint32_t st = mmio_read32(ext->chn_va, off + SPMI_IRQ_STATUS);
            /* Mask APID in DIRQL and defer SPMI peripheral write (REG_LATCHED_CLR) to CriticalWorkQueue */
            mmio_write32(ext->chn_va, off + SPMI_ACC_ENABLE, 0U);
            mmio_write32(ext->chn_va, off + SPMI_IRQ_CLEAR, st ? st : 0xFFU);
            if (apid == ext->pon_apid) {
                ULONG flags = (st & 0xFFU) ? (st & 0xFFU) : KEYS_UNKNOWN_IRQ;
                uint64_t gen = __atomic_load_n(&ext->keys.generation, __ATOMIC_ACQUIRE);
                if ((flags & BIT_POWER) && __atomic_load_n(&ext->in_s0ix, __ATOMIC_ACQUIRE))
                    flags |= PON_WAKE_IRQ;
                /* Publish flags and generation together. A subsequent IRQ
                 * must not retag an earlier press across a lease change. */
                uint64_t old = __atomic_load_n(&ext->isr_latched_pon, __ATOMIC_RELAXED);
                if ((flags & BIT_POWER) && !(old & BIT_POWER))
                    __atomic_store_n(&ext->power_irq_ms, keys_now_ms(), __ATOMIC_RELEASE);
                uint64_t next;
                do {
                    next = old | flags;
                    if ((flags & BIT_POWER) && !(old & BIT_POWER)) next |= gen << 32;
                } while (!__atomic_compare_exchange_n(&ext->isr_latched_pon, &old, next,
                                                       0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
            } else if (apid == ext->gpio_apid)
                __atomic_fetch_or(&ext->isr_latched_gpio, st ? st : KEYS_UNKNOWN_IRQ, __ATOMIC_RELEASE);
            ours = TRUE;
        }
    }
    if (!ours) {
        return FALSE;
    }
    ext->spurious = 0;
    ext->irq_count++;
    KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
    return TRUE;
}


/* Callback and registration reconciliation run at <= DISPATCH_LEVEL.
 * No waits, allocation, SPMI access or file logging on this path. */
static void keys_hall_update(KEYS_EXT *ext, ULONG mask, BOOLEAN sample) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    if (sample) mask = keys_hall_sample(ext);
    uint64_t old_deadline = ext->hall.deadline_ms;
    uint8_t bits = shengkeys_hall_update(&ext->hall, mask, keys_now_ms());
    if (ext->keys.last_mask & MASK_POWER) ext->hall.deadline_ms = 0;
    BOOLEAN changed = old_deadline != ext->hall.deadline_ms;
    if (bits) queue_system_locked(&ext->keys.queue, bits, TRUE);
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (changed) KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
    if (bits) drain_reports(ext);
}

static VOID KeysHallCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2) {
    (void)Argument2;
    KEYS_EXT *ext = (KEYS_EXT *)CallbackContext;
    if (!ext || __atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) return;
    keys_hall_update(ext, (ULONG)(uintptr_t)Argument1, FALSE);
}

/* Fingerprint wake-on-touch: WinShengFpc.sys detected a finger while all
 * displays were off (Modern Standby S0ix). Emit the same System Wake Up pulse
 * the Hall lid-open path uses, so Windows turns the display on through the
 * input stack. Runs at <= DISPATCH_LEVEL: no waits, allocation or file I/O.
 * A committed lid-close owns the sleep, so a covered sensor never wakes it. */
static VOID KeysFpcWakeCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2) {
    (void)Argument2;
    KEYS_EXT *ext = (KEYS_EXT *)CallbackContext;
    if (!ext || __atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) return;
    if ((ULONG)(uintptr_t)Argument1 != WINSHENG_FPC_WAKE_ARG_TOUCH) return;

    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    uint64_t now = keys_now_ms();
    uint32_t live = ext->tlmm_va ? keys_hall_sample(ext) : ext->hall.mask;
    BOOLEAN allow = shengkeys_fpc_wake_allowed(&ext->hall, live, ext->fpc_wake_last_ms, now);
    if (allow) {
        ext->fpc_wake_last_ms = now;
        queue_system_locked(&ext->keys.queue, SHENG_SYSTEM_WAKE, TRUE);
    }
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (allow) drain_reports(ext);
}

static NTSTATUS KeysStart(PDEVICE_OBJECT Dev, PDEVICE_OBJECT Pdo, KEYS_EXT *ext) {
    ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: begin\r\n");
    ext->pon_apid = -1;
    ext->gpio_apid = -1;
    ext->core_va = kmap(PA_SPMI_CORE, 0x3000U);
    ext->cnfg_va = kmap(PA_SPMI_CNFG, 0x4000U);
    ext->intr_va = kmap(PA_SPMI_INTR, 0x1000U);
    ext->pdc_va  = kmap(PA_PDC, 0x2000U);
    if (!ext->core_va || !ext->cnfg_va || !ext->intr_va || !ext->pdc_va) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL map base\r\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    uint32_t ver = mmio_read32(ext->core_va, 0x00U);
    ext->apids = mmio_read32(ext->core_va, SPMI_FEATURES) & 0x7FFU;
    if (ver < 0x70000000U || ext->apids == 0U || ext->apids > 1024U) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL spmi version/apids\r\n");
        return STATUS_DEVICE_NOT_READY;
    }

    ext->obs_sz = ((size_t)SPMI_OBS_STRIDE * ext->apids + 0xFFFU) & ~(size_t)0xFFFU;
    ext->chn_sz = (size_t)SPMI_CHNL_STRIDE * ext->apids;
    ext->obs_va = kmap(PA_SPMI_OBSRVR, ext->obs_sz);
    ext->chn_va = kmap(PA_SPMI_CHNLS, ext->chn_sz);
    if (!ext->obs_va || !ext->chn_va) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL map obs/chn\r\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ext->pon_apid  = spmi_find_apid(ext, PPID_PON_HLOS);
    ext->gpio_apid = spmi_find_apid(ext, PPID_PM8550_GPIO6);
    if (ext->pon_apid < 0) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL pon_apid not found\r\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (!arm_peripheral(ext, ext->pon_apid, BIT_POWER | BIT_RESIN_VOLDN)) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL arm PON\r\n");
        return STATUS_DEVICE_NOT_READY;
    }
    if (ext->gpio_apid >= 0) {
        (void)arm_peripheral(ext, ext->gpio_apid, BIT_GPIO_VOLUP);
    }

    ext->pdc_ver = mmio_read32(ext->pdc_va, PDC_VERSION);
    keys_rearm_pdc(ext);

    KEY_SAMPLE baseline = read_pressed_mask(ext);
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    keys_start_session(&ext->keys, baseline);
    ext->fpc_wake_last_ms = 0;
    KeReleaseSpinLock(&ext->pending_lock, irql);
    /* Read only. QcomSensors owns GPIO configuration and interrupts. */
    ext->tlmm_va = kmap(SM8550_PA_TLMM, SM8550_SZ_TLMM);
    shengkeys_hall_init(&ext->hall, ext->tlmm_va ? keys_hall_sample(ext) : 0);
    KeInitializeEvent(&ext->wd_exited, NotificationEvent, FALSE);
    KeInitializeEvent(&ext->wd_wake_ev, SynchronizationEvent, FALSE);
    __atomic_store_n(&ext->stopping, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ext->in_s0ix, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ext->resume_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ext->isr_latched_pon, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ext->isr_latched_gpio, 0, __ATOMIC_RELEASE);
    ext->torch_apid = torch_find_apid(ext, ver);
    ext->torch = (TORCH_CONTROL){ .state = ext->torch_apid >= 0 ? TORCH_OFF : TORCH_UNSUPPORTED,
                                  .requested = TORCH_LEVELS, .applied = TORCH_LEVELS };
    /* Preserve an unfinished rollback and peak cooldown across PnP stop. */
    ext->torch_cleanup = ext->torch_hw.dirty != 0;
    if (ext->torch_cleanup) ext->torch.state = TORCH_FAULT;
    ExInitializeRundownProtection(&ext->rundown);
    KeInitializeDpc(&ext->irq_dpc, KeysDpc, Dev);
    ext->work_item = IoAllocateWorkItem(Dev);
    if (!ext->work_item) return STATUS_INSUFFICIENT_RESOURCES;

    IO_CONNECT_INTERRUPT_PARAMETERS p;
    for (size_t i = 0; i < sizeof(p); i++) ((uint8_t *)&p)[i] = 0;
    p.Version = CONNECT_LINE_BASED;
    p.LineBased.PhysicalDeviceObject = Pdo;
    p.LineBased.InterruptObject = &ext->irq_obj;
    p.LineBased.ServiceRoutine = KeysIsr;
    p.LineBased.ServiceContext = Dev;
    NTSTATUS st = IoConnectInterruptEx(&p);
    if (!NT_SUCCESS(st)) {
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: FAIL IoConnectInterruptEx\r\n");
        return st;
    }
    hid_enable_read(&ext->read);
    st = PoRegisterPowerSettingCallback(Dev, g_KeysGuidConsoleDisplayState,
                                        KeysDisplayStateCb, ext, &ext->lpe_cb_handle);
    if (NT_SUCCESS(st) && ext->lpe_cb_handle) {
        irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        ext->keys.display_registered = 1;
        KeReleaseSpinLock(&ext->pending_lock, irql);
    } else {
        ext->lpe_cb_handle = NULL;
        ext->torch.state = TORCH_UNSUPPORTED;
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log",
                     "KeysStart: display callback unavailable, native Power only\r\n");
    }
    HANDLE th = NULL;
    st = PsCreateSystemThread(&th, 0x001FFFFFUL, NULL, NULL, NULL, KeysWatchdogThread, ext);
    if (!NT_SUCCESS(st)) return st;
    st = ObReferenceObjectByHandle(th, 0x001FFFFFUL, NULL, KernelMode, &ext->wd_thread, NULL);
    ZwClose(th);
    if (!NT_SUCCESS(st)) {
        __atomic_store_n(&ext->stopping, 1, __ATOMIC_RELEASE);
        KeSetEvent(&ext->wd_wake_ev, 0, FALSE);
        (void)KeWaitForSingleObject(&ext->wd_exited, Executive, KernelMode, FALSE, NULL);
        return st;
    }
    if (ext->tlmm_va) {
        static const WCHAR cb_name[] = L"\\Callback\\ShengHallState";
        UNICODE_STRING u; OBJECT_ATTRIBUTES oa;
        RtlInitUnicodeString(&u, cb_name);
        InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&ext->hall_cb_obj, &oa, TRUE, TRUE)) && ext->hall_cb_obj) {
            ext->hall_cb_reg = ExRegisterCallback(ext->hall_cb_obj, KeysHallCallback, ext);
            /* Catch changes between the baseline and callback registration. */
            if (ext->hall_cb_reg) keys_hall_update(ext, 0, TRUE);
        }
    }
    if (!ext->hall_cb_reg)
        ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: Hall unavailable, buttons only\r\n");
    /* Fingerprint wake-on-touch bridge: WinShengFpc.sys notifies this object when
     * a finger touches the sensor while the display is off. Register last so the
     * watchdog and work item are already live when the first notification lands. */
    {
        UNICODE_STRING u; OBJECT_ATTRIBUTES oa;
        RtlInitUnicodeString(&u, WINSHENG_FPC_WAKE_CB_NAME);
        InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&ext->fpc_wake_cb_obj, &oa, TRUE, TRUE)) && ext->fpc_wake_cb_obj) {
            ext->fpc_wake_cb_reg = ExRegisterCallback(ext->fpc_wake_cb_obj, KeysFpcWakeCallback, ext);
        }
        if (ext->fpc_wake_cb_reg)
            ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: ShengFpcWake listener registered\r\n");
        else
            ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart: ShengFpcWake unavailable, no fingerprint wake\r\n");
    }
    ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart v2.3.1.3: OK torch HID + PDC SPI 481 + Hall arbitration + FPC wake-on-touch + D0/4s SPMI self-heal\r\n");
    return STATUS_SUCCESS;
}

static VOID KeysStop(KEYS_EXT *ext) {
    KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
    __atomic_store_n(&ext->stopping, 1, __ATOMIC_RELEASE);
    keys_stop_session(&ext->keys);
    KeReleaseSpinLock(&ext->pending_lock, irql);
    if (ext->lpe_cb_handle) {
        PoUnregisterPowerSettingCallback(ext->lpe_cb_handle);
        ext->lpe_cb_handle = NULL;
    }
    if (ext->wd_thread) {
        KeSetEvent(&ext->wd_wake_ev, 0, FALSE);
        (void)KeWaitForSingleObject(ext->wd_thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ext->wd_thread);
        ext->wd_thread = NULL;
    }
    if (ext->fpc_wake_cb_reg) { ExUnregisterCallback(ext->fpc_wake_cb_reg); ext->fpc_wake_cb_reg = NULL; }
    if (ext->fpc_wake_cb_obj) { ObDereferenceObject(ext->fpc_wake_cb_obj); ext->fpc_wake_cb_obj = NULL; }
    if (ext->hall_cb_reg) { ExUnregisterCallback(ext->hall_cb_reg); ext->hall_cb_reg = NULL; }
    if (ext->hall_cb_obj) { ObDereferenceObject(ext->hall_cb_obj); ext->hall_cb_obj = NULL; }
    if (ext->irq_obj) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_LINE_BASED, { ext->irq_obj } };
        IoDisconnectInterruptEx(&d);
        ext->irq_obj = NULL;
    }
    if (ext->work_item) {
        ExWaitForRundownProtectionRelease(&ext->rundown);
        KeRemoveQueueDpc(&ext->irq_dpc);
        KeFlushQueuedDpcs();
        IoFreeWorkItem(ext->work_item);
        ext->work_item = NULL;
    }
    hid_stop_reads(&ext->read, STATUS_CANCELLED);
    if (ext->tlmm_va) { MmUnmapIoSpace((PVOID)ext->tlmm_va, SM8550_SZ_TLMM); ext->tlmm_va = NULL; }
    if (ext->chn_va)  { MmUnmapIoSpace((PVOID)ext->chn_va, ext->chn_sz); ext->chn_va = NULL; }
    if (ext->obs_va)  { MmUnmapIoSpace((PVOID)ext->obs_va, ext->obs_sz); ext->obs_va = NULL; }
    if (ext->pdc_va)  { MmUnmapIoSpace((PVOID)ext->pdc_va, 0x2000U); ext->pdc_va = NULL; }
    if (ext->intr_va) { MmUnmapIoSpace((PVOID)ext->intr_va, 0x1000U); ext->intr_va = NULL; }
    if (ext->cnfg_va) { MmUnmapIoSpace((PVOID)ext->cnfg_va, 0x4000U); ext->cnfg_va = NULL; }
    if (ext->core_va) { MmUnmapIoSpace((PVOID)ext->core_va, 0x3000U); ext->core_va = NULL; }
}

static NTSTATUS KeysInternalIoctl(PDEVICE_OBJECT Dev, PIRP Irp) {
    KEYS_EXT *ext = get_ext(Dev);
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sl->Parameters.DeviceIoControl.IoControlCode;
    ULONG out_len = sl->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->UserBuffer;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        if (out_len < sizeof(g_KeysHidDesc) || !buf) st = STATUS_BUFFER_TOO_SMALL;
        else { *(HID_DESCRIPTOR *)buf = g_KeysHidDesc; info = sizeof(g_KeysHidDesc); }
        break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        if (out_len < sizeof(g_KeysReportDesc) || !buf) st = STATUS_BUFFER_TOO_SMALL;
        else {
            for (size_t i = 0; i < sizeof(g_KeysReportDesc); i++) ((uint8_t *)buf)[i] = g_KeysReportDesc[i];
            info = sizeof(g_KeysReportDesc);
        }
        break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        if (out_len < sizeof(HID_DEVICE_ATTRIBUTES) || !buf) st = STATUS_BUFFER_TOO_SMALL;
        else {
            HID_DEVICE_ATTRIBUTES *a = (HID_DEVICE_ATTRIBUTES *)buf;
            a->Size = sizeof(*a); a->VendorID = KEYS_VENDOR_ID; a->ProductID = KEYS_PRODUCT_ID; a->VersionNumber = 0x0100;
            info = sizeof(*a);
        }
        break;
    case IOCTL_HID_SET_FEATURE:
    case IOCTL_HID_GET_FEATURE: {
        HID_XFER_PACKET *packet = (HID_XFER_PACKET *)buf;
        if (!packet || !packet->reportBuffer ||
            packet->reportBufferLen != 2U ||
            (code == IOCTL_HID_SET_FEATURE && packet->reportBuffer[0] != packet->reportId)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (packet->reportId == TORCH_POWER_REPORT || packet->reportId == TORCH_LEVEL_REPORT) {
            st = keys_torch_feature(ext, packet, code == IOCTL_HID_SET_FEATURE);
            if (NT_SUCCESS(st)) info = 2U;
            break;
        }
        if (packet->reportId != CHORD_REPORT) { st = STATUS_INVALID_PARAMETER; break; }
        uint8_t mask = code == IOCTL_HID_SET_FEATURE ? packet->reportBuffer[1] : 0;
        if (mask > MASK_VOLUME) { st = STATUS_INVALID_PARAMETER; break; }
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        uint64_t now = keys_now_ms();
        BOOLEAN pending = ext->keys.pending_volume != 0;
        if (code == IOCTL_HID_SET_FEATURE) {
            keys_set_mask(&ext->keys, mask, now);
        } else {
            mask = (uint8_t)chord_mask(&ext->keys, now);
        }
        BOOLEAN flushed = pending && !ext->keys.pending_volume;
        KeReleaseSpinLock(&ext->pending_lock, irql);
        if (flushed) {
            KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
            drain_reports(ext);
        }
        if (code == IOCTL_HID_GET_FEATURE) {
            packet->reportBuffer[0] = CHORD_REPORT;
            packet->reportBuffer[1] = mask;
        }
        info = 2U;
        break;
    }
    case IOCTL_HID_READ_REPORT:
        if (out_len < 2 || !buf) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        st = hid_queue_read(&ext->read, Irp);
        if (st == STATUS_PENDING) drain_reports(ext);
        return st;
    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }
    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS KeysPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    KEYS_EXT *ext = get_ext(Dev);
    HID_DEVICE_EXTENSION *h = (HID_DEVICE_EXTENSION *)Dev->DeviceExtension;
    UCHAR minor = IoGetCurrentIrpStackLocation(Irp)->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = STATUS_UNSUCCESSFUL;
        if (IoForwardIrpSynchronously(h->NextDeviceObject, Irp)) {
            st = Irp->IoStatus.Status;
            if (NT_SUCCESS(st)) {
                st = KeysStart(Dev, h->PhysicalDeviceObject, ext);
                if (!NT_SUCCESS(st)) KeysStop(ext);
            }
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_REMOVE_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL) {
        KeysStop(ext);
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(h->NextDeviceObject, Irp);
}

static NTSTATUS KeysAddDevice(PDRIVER_OBJECT Drv, PDEVICE_OBJECT Fdo) {
    (void)Drv;
    KEYS_EXT *ext = get_ext(Fdo);
    for (size_t i = 0; i < sizeof(*ext); i++) ((uint8_t *)ext)[i] = 0;
    ext->stopping = 1;
    KeInitializeSpinLock(&ext->pending_lock);
    Fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

/* Equivalent to IoCopyCurrentIrpStackLocationToNext in the full WDK. A
 * pending request must keep its own stack location and pending flag. */
static PIO_STACK_LOCATION keys_copy_power(PIO_STACK_LOCATION sl) {
    PIO_STACK_LOCATION next = sl - 1;
    next->MajorFunction = sl->MajorFunction;
    next->MinorFunction = sl->MinorFunction;
    next->Flags = sl->Flags;
    next->Control = 0;
    next->Parameters = sl->Parameters;
    next->FileObject = sl->FileObject;
    return next;
}

static NTSTATUS NTAPI KeysD0Complete(PDEVICE_OBJECT Dev, PIRP Irp, PVOID Context) {
    (void)Dev;
    KEYS_EXT *ext = Context;
    if (Irp->PendingReturned) IoMarkIrpPending(Irp);
    if (NT_SUCCESS(Irp->IoStatus.Status) && !__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) {
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        keys_suspend_locked(ext, KEYS_DEVICE_SLEEP, 0);
        KeReleaseSpinLock(&ext->pending_lock, irql);
        KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
        __atomic_store_n(&ext->resume_pending, 1, __ATOMIC_RELEASE);
        KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
    }
    ExReleaseRundownProtection(&ext->rundown);
    return STATUS_SUCCESS;
}

static NTSTATUS KeysPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    HID_DEVICE_EXTENSION *h = (HID_DEVICE_EXTENSION *)Dev->DeviceExtension;
    KEYS_EXT *ext = get_ext(Dev);
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (sl->MinorFunction == IRP_MN_SET_POWER &&
        ext && ext->irq_obj && ext->chn_va && ext->pdc_va &&
        !__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) {
        ULONG type = sl->Parameters.Power.Type;
        ULONG state = sl->Parameters.Power.State;
        if (type == DevicePowerState && state == PowerDeviceD0) {
            if (ExAcquireRundownProtection(&ext->rundown)) {
                PIO_STACK_LOCATION next = keys_copy_power(sl);
                next->CompletionRoutine = (PVOID)KeysD0Complete;
                next->Context = ext;
                next->Control = 0xe0; /* success, error, cancel */
                PoStartNextPowerIrp(Irp);
                return PoCallDriver(h->NextDeviceObject, Irp);
            }
        } else if (type == DevicePowerState || type == SystemPowerState) {
            int device = type == DevicePowerState;
            int entering = device || state != 1U /* PowerSystemWorking */;
            KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
            int dx = keys_torch_in_dx(ext);
            keys_suspend_locked(ext, device ? KEYS_DEVICE_SLEEP : KEYS_SYSTEM_SLEEP, entering);
            BOOLEAN release = entering && ext->keys.queue.delivered_volume;
            int defer = entering && !dx && (ext->torch.state == TORCH_STOPPING || ext->torch_cleanup) &&
                        !ext->torch_power_irp[type] && !__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE);
            if (defer) {
                keys_copy_power(sl);
                IoMarkIrpPending(Irp);
                ext->torch_power_irp[type] = Irp;
                ext->torch_power_next = h->NextDeviceObject;
            }
            KeReleaseSpinLock(&ext->pending_lock, irql);
            KeSetEvent(&ext->wd_wake_ev, IO_NO_INCREMENT, FALSE);
            if (release) drain_reports(ext);
            if (defer) return STATUS_PENDING;
        }
    }
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(h->NextDeviceObject, Irp);
}

static NTSTATUS KeysPassThrough(PDEVICE_OBJECT Dev, PIRP Irp) {
    HID_DEVICE_EXTENSION *h = (HID_DEVICE_EXTENSION *)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(h->NextDeviceObject, Irp);
}

static VOID KeysUnload(PDRIVER_OBJECT Drv) { (void)Drv; }

NTSTATUS DriverEntry(PDRIVER_OBJECT Drv, PUNICODE_STRING RegPath) {
    Drv->DriverUnload = KeysUnload;
    Drv->DriverExtension->AddDevice = KeysAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) Drv->MajorFunction[i] = KeysPassThrough;
    Drv->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = KeysInternalIoctl;
    Drv->MajorFunction[IRP_MJ_POWER] = KeysPower;
    Drv->MajorFunction[IRP_MJ_PNP] = KeysPnp;

    HID_MINIDRIVER_REGISTRATION reg;
    for (size_t i = 0; i < sizeof(reg); i++) ((uint8_t *)&reg)[i] = 0;
    reg.Revision = 1U;
    reg.DriverObject = Drv;
    reg.RegistryPath = RegPath;
    reg.DeviceExtensionSize = sizeof(KEYS_EXT);
    reg.DevicesArePolled = FALSE;
    return HidRegisterMinidriver(&reg);
}
