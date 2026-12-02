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
 *   - Write-through log: C:\Users\Public\winsheng_keys.log
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"
#include "win_file_log.h"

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
#define BIT_POWER           (1U << 7)
#define BIT_RESIN_VOLDN     (1U << 6)
#define BIT_GPIO_VOLUP      (1U << 0)

#define REG_RT_STS          0x10U
#define REG_SET_TYPE        0x11U
#define REG_POL_HIGH        0x12U
#define REG_POL_LOW         0x13U
#define REG_LATCHED_CLR     0x14U
#define REG_EN_SET          0x15U

#define PDC_PIN             1U
#define PDC_VERSION         0x1000U
#define PDC_IRQ_CFG         0x0110U
#define PDC_ENABLE_BANK     0x0010U

#define MASK_VOL_UP         (1U << 0)
#define MASK_VOL_DOWN       (1U << 1)
#define MASK_POWER          (1U << 2)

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
    0xC0              /* End Collection */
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
    size_t         obs_sz;
    size_t         chn_sz;
    uint32_t       apids;
    int            pon_apid;
    int            gpio_apid;
    uint32_t       last_mask;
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
    volatile ULONG isr_latched_pon;
    volatile ULONG isr_latched_gpio;
    uint32_t       pdc_ver;
    KEVENT         stop_ev;
    PVOID          wd_thread;
    uint8_t        pending_ring[8][2];
    volatile ULONG pending_head;
    volatile ULONG pending_tail;
    KSPIN_LOCK     pending_lock;
    PCALLBACK_OBJECT hall_cb_obj;
    PVOID          hall_cb_reg;
    LONG           last_lid_closed;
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

static BOOLEAN spmi_chn_write8(KEYS_EXT *ext, int apid, uint8_t reg, uint8_t val) {
    uint32_t off = (uint32_t)apid * SPMI_CHNL_STRIDE;
    mmio_write32(ext->chn_va, off + 0x10U, (uint32_t)val);
    /* Opcode 0 = EXT_WRITEL */
    mmio_write32(ext->chn_va, off + 0x00U, ((uint32_t)reg << 4));
    for (uint32_t i = 0; i < 1000U; i++) {
        uint32_t st = mmio_read32(ext->chn_va, off + 0x08U);
        if (st & 1U) return (st & 0xFEU) == 0U;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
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

static uint32_t read_pressed_mask(KEYS_EXT *ext) {
    uint8_t pon = 0, gpio = 0xFFU;
    uint32_t mask = 0;
    if (ext->pon_apid >= 0 && spmi_obs_read8(ext, ext->pon_apid, REG_RT_STS, &pon)) {
        if (pon & BIT_POWER) mask |= MASK_POWER;
        if (pon & BIT_RESIN_VOLDN) mask |= MASK_VOL_DOWN;
    }
    if (ext->gpio_apid >= 0 && spmi_obs_read8(ext, ext->gpio_apid, REG_RT_STS, &gpio)) {
        if ((gpio & BIT_GPIO_VOLUP) == 0U) mask |= MASK_VOL_UP;
    }
    return mask;
}

static void emit_report(KEYS_EXT *ext, uint8_t report_id, uint8_t bits) {
    uint8_t pkt[2] = { report_id, bits };
    PIRP irp = hid_take_read(&ext->read, FALSE);
    if (irp) {
        if (irp->UserBuffer) {
            ((uint8_t *)irp->UserBuffer)[0] = pkt[0];
            ((uint8_t *)irp->UserBuffer)[1] = pkt[1];
        }
        hid_complete_irp(irp, STATUS_SUCCESS, sizeof(pkt));
    } else {
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        ULONG next = (ext->pending_head + 1U) & 7U;
        if (next != ext->pending_tail) {
            ext->pending_ring[ext->pending_head][0] = pkt[0];
            ext->pending_ring[ext->pending_head][1] = pkt[1];
            ext->pending_head = next;
        }
        KeReleaseSpinLock(&ext->pending_lock, irql);
    }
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
    ext->last_mask = read_pressed_mask(ext);
    ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", reason);
}

static VOID KeysWorkRoutine(PDEVICE_OBJECT Dev, PVOID Ctx) {
    (void)Dev;
    KEYS_EXT *ext = (KEYS_EXT *)Ctx;

    if (__atomic_exchange_n(&ext->resume_pending, 0, __ATOMIC_ACQ_REL) != 0) {
        keys_rearm_all(ext, "KeysRecover: re-armed PON+GPIO6+PDC\r\n");
    }

    /* Clear latched SPMI peripheral IRQs at PASSIVE_LEVEL (never spin 5ms inside DIRQL ISR!) */
    ULONG lpon  = __atomic_exchange_n(&ext->isr_latched_pon, 0U, __ATOMIC_ACQ_REL);
    ULONG lgpio = __atomic_exchange_n(&ext->isr_latched_gpio, 0U, __ATOMIC_ACQ_REL);
    if (lpon && ext->pon_apid >= 0) {
        for (int tries = 0; tries < 3; tries++) {
            if (spmi_chn_write8(ext, ext->pon_apid, REG_LATCHED_CLR, (uint8_t)lpon)) break;
            ws_sleep_ms(2);
        }
        mmio_write32(ext->chn_va, (uint32_t)ext->pon_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE, 1U);
    }
    if (lgpio && ext->gpio_apid >= 0) {
        for (int tries = 0; tries < 3; tries++) {
            if (spmi_chn_write8(ext, ext->gpio_apid, REG_LATCHED_CLR, (uint8_t)lgpio)) break;
            ws_sleep_ms(2);
        }
        mmio_write32(ext->chn_va, (uint32_t)ext->gpio_apid * SPMI_CHNL_STRIDE + SPMI_ACC_ENABLE, 1U);
    }

    uint32_t cur = read_pressed_mask(ext);
    uint32_t prev = ext->last_mask;
    if (cur != prev) {
        ext->last_mask = cur;
        if ((cur & (MASK_VOL_UP | MASK_VOL_DOWN)) != (prev & (MASK_VOL_UP | MASK_VOL_DOWN))) {
            emit_report(ext, 1U, (uint8_t)(cur & 3U));
        }
        if ((cur & MASK_POWER) != (prev & MASK_POWER)) {
            emit_report(ext, 2U, (uint8_t)((cur & MASK_POWER) ? 1U : 0U));
        }
    } else {
        /* Synthesize clean press+release for brief taps that already released before WorkItem ran */
        if ((lpon & BIT_POWER) && !(cur & MASK_POWER)) {
            emit_report(ext, 2U, 1U);
            emit_report(ext, 2U, 0U);
        }
        if ((lpon & BIT_RESIN_VOLDN) && !(cur & MASK_VOL_DOWN)) {
            emit_report(ext, 1U, (uint8_t)((cur & 3U) | MASK_VOL_DOWN));
            emit_report(ext, 1U, (uint8_t)(cur & 3U));
        }
        if ((lgpio & BIT_GPIO_VOLUP) && !(cur & MASK_VOL_UP)) {
            emit_report(ext, 1U, (uint8_t)((cur & 3U) | MASK_VOL_UP));
            emit_report(ext, 1U, (uint8_t)(cur & 3U));
        }
    }

    /* Clear work_queued ONLY after all SPMI writes complete (prevents concurrent re-entry on same work_item!) */
    __atomic_store_n(&ext->work_queued, 0, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) == 0 &&
        (__atomic_load_n(&ext->isr_latched_pon, __ATOMIC_ACQUIRE) != 0U ||
         __atomic_load_n(&ext->isr_latched_gpio, __ATOMIC_ACQUIRE) != 0U ||
         __atomic_load_n(&ext->resume_pending, __ATOMIC_ACQUIRE) != 0)) {
        KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
    }
    ExReleaseRundownProtection(&ext->rundown);
}

static VOID NTAPI KeysWatchdogThread(PVOID Context) {
    KEYS_EXT *ext = (KEYS_EXT *)Context;
    LARGE_INTEGER interval;
    interval.QuadPart = -40000000LL; /* 4-second zero-overhead SPMI/PDC health guard */
    while (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) == 0) {
        NTSTATUS wt = KeWaitForSingleObject(&ext->stop_ev, Executive, KernelMode, FALSE, &interval);
        if (wt == STATUS_SUCCESS || __atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE) != 0)
            break;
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
            uint32_t off = (uint32_t)apid * SPMI_CHNL_STRIDE;
            if (apid != ext->pon_apid && apid != ext->gpio_apid) {
                /* Mask only the unrelated stray APID — never kill PDC pin 1 permanently! */
                mmio_write32(ext->chn_va, off + SPMI_ACC_ENABLE, 0U);
                mmio_write32(ext->chn_va, off + SPMI_IRQ_CLEAR, 0xFFU);
                continue;
            }
            uint32_t st = mmio_read32(ext->chn_va, off + SPMI_IRQ_STATUS);
            /* Mask APID in DIRQL and defer SPMI peripheral write (REG_LATCHED_CLR) to CriticalWorkQueue */
            mmio_write32(ext->chn_va, off + SPMI_ACC_ENABLE, 0U);
            mmio_write32(ext->chn_va, off + SPMI_IRQ_CLEAR, st ? st : 0xFFU);
            if (apid == ext->pon_apid)
                __atomic_fetch_or(&ext->isr_latched_pon, st ? st : (BIT_POWER | BIT_RESIN_VOLDN), __ATOMIC_RELEASE);
            else if (apid == ext->gpio_apid)
                __atomic_fetch_or(&ext->isr_latched_gpio, st ? st : BIT_GPIO_VOLUP, __ATOMIC_RELEASE);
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


static VOID KeysHallCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2) {
    (void)Argument2;
    KEYS_EXT *ext = (KEYS_EXT *)CallbackContext;
    if (!ext) return;
    ULONG mask = (ULONG)(uintptr_t)Argument1;
    LONG closed = (mask & 1U) ? 1 : 0;
    LONG prev = __atomic_exchange_n(&ext->last_lid_closed, closed, __ATOMIC_ACQ_REL);
    if (prev < 0) return; /* initial state broadcast */
    if (closed != prev) {
        /* Bit 1 (0x02) = System Sleep on lid close; Bit 2 (0x04) = System Wake Up on lid open */
        uint8_t bit = closed ? 0x02U : 0x04U;
        emit_report(ext, 2U, bit);
        emit_report(ext, 2U, 0x00U);
    }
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

    ext->last_mask = read_pressed_mask(ext);
    KeInitializeSpinLock(&ext->pending_lock);
    ext->pending_head = 0;
    ext->pending_tail = 0;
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
    ext->last_lid_closed = 0; /* Boot with lid open so first real lid-close is never dropped! */
    {
        static const WCHAR cb_name[] = L"\\Callback\\ShengHallState";
        UNICODE_STRING u; OBJECT_ATTRIBUTES oa;
        RtlInitUnicodeString(&u, cb_name);
        InitializeObjectAttributes(&oa, &u, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (NT_SUCCESS(ExCreateCallback(&ext->hall_cb_obj, &oa, TRUE, TRUE)) && ext->hall_cb_obj) {
            ext->hall_cb_reg = ExRegisterCallback(ext->hall_cb_obj, KeysHallCallback, ext);
        }
    }
    hid_enable_read(&ext->read);
    KeInitializeEvent(&ext->stop_ev, NotificationEvent, FALSE);
    HANDLE th = NULL;
    if (NT_SUCCESS(PsCreateSystemThread(&th, 0x001FFFFFUL, NULL, NULL, NULL, KeysWatchdogThread, ext)) && th) {
        (void)ObReferenceObjectByHandle(th, 0x001FFFFFUL, NULL, KernelMode, &ext->wd_thread, NULL);
        ZwClose(th);
    }
    ws_log_write(L"\\??\\C:\\Users\\Public\\winsheng_keys.log", "KeysStart v2.2.0.0: OK PDC SPI 481 + Hall Lid + D0/4s SPMI self-heal\r\n");
    return STATUS_SUCCESS;
}

static VOID KeysStop(KEYS_EXT *ext) {
    __atomic_store_n(&ext->stopping, 1, __ATOMIC_RELEASE);
    if (ext->wd_thread) {
        KeSetEvent(&ext->stop_ev, 0, FALSE);
        (void)KeWaitForSingleObject(ext->wd_thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ext->wd_thread);
        ext->wd_thread = NULL;
    }
    if (ext->hall_cb_reg) { ExUnregisterCallback(ext->hall_cb_reg); ext->hall_cb_reg = NULL; }
    if (ext->hall_cb_obj) { ObDereferenceObject(ext->hall_cb_obj); ext->hall_cb_obj = NULL; }
    if (ext->irq_obj) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS d = { CONNECT_LINE_BASED, { ext->irq_obj } };
        IoDisconnectInterruptEx(&d);
        ext->irq_obj = NULL;
    }
    if (ext->work_item) {
        ExWaitForRundownProtectionRelease(&ext->rundown);
        IoFreeWorkItem(ext->work_item);
        ext->work_item = NULL;
    }
    PIRP pending = hid_take_read(&ext->read, TRUE);
    if (pending) hid_complete_irp(pending, STATUS_CANCELLED, 0);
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
    case IOCTL_HID_READ_REPORT: {
        uint8_t pkt[2];
        BOOLEAN has = FALSE;
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&ext->pending_lock);
        if (ext->pending_tail != ext->pending_head) {
            pkt[0] = ext->pending_ring[ext->pending_tail][0];
            pkt[1] = ext->pending_ring[ext->pending_tail][1];
            ext->pending_tail = (ext->pending_tail + 1U) & 7U;
            has = TRUE;
        }
        KeReleaseSpinLock(&ext->pending_lock, irql);
        if (has) {
            if (out_len < sizeof(pkt) || !buf) {
                st = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            ((uint8_t *)buf)[0] = pkt[0];
            ((uint8_t *)buf)[1] = pkt[1];
            hid_complete_irp(Irp, STATUS_SUCCESS, sizeof(pkt));
            return STATUS_SUCCESS;
        }
        return hid_queue_read(&ext->read, Irp);
    }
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
            if (NT_SUCCESS(st)) st = KeysStart(Dev, h->PhysicalDeviceObject, ext);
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
    Fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static NTSTATUS KeysPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    HID_DEVICE_EXTENSION *h = (HID_DEVICE_EXTENSION *)Dev->DeviceExtension;
    KEYS_EXT *ext = get_ext(Dev);
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    if (sl->MinorFunction == IRP_MN_SET_POWER &&
        sl->Parameters.Power.Type == DevicePowerState &&
        sl->Parameters.Power.State == PowerDeviceD0 &&
        ext && ext->irq_obj && ext->chn_va && ext->pdc_va) {
        __atomic_store_n(&ext->resume_pending, 1, __ATOMIC_RELEASE);
        KeInsertQueueDpc(&ext->irq_dpc, NULL, NULL);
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
