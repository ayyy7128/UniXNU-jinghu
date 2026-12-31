// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuGoodixTouch.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * Goodix 7997F SPI9 + FF-A xsp1 + SPMI + THP Touch Producer for macOS 27.3.
 *
 * Publishes 10-finger coordinates into the ShengHidInput / NativeHidInput
 * seqlock interface (native_touch_seq / native_touch_count / native_touch_xs /
 * native_touch_ys / native_touch_ids + native_touch_set_sink).
 *
 * Hardware verified on device jinghu-hardware (jinghu):
 *   - SPI9 @ 0xE1507000, LPIS HW spinlock @ 0xE1500000
 *   - DW GPIO2 @ 0xE000C100 (CS=bit16 DR1, RESET=bit10 DR0, IRQ=bit12 EXT active-low)
 *   - SPMI CH1 @ 0xE0001000 (SID=15: mldo1 1.80V 0x0A0C/0x0A0F=0x0F, hldo5 3.30V 0x0A30/0x0A33=0x18)
 *   - EL3 SMC & FF-A xsp1 (0x8001) pinned to CPU 0 via thread_bind(master_processor)
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "JinghuGoodixCore.h"

extern "C" {
int printf(const char *fmt, ...);
int snprintf(char *str, size_t size, const char *format, ...);
void kprintf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern processor_t cpu_to_processor(int cpu);
extern processor_t thread_bind(processor_t processor);

/* Shared seqlock & sink interface consumed by NativeHidInput.cpp */
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile uint32_t native_touch_hid_reports = 0;
volatile int native_touch_xs[12] = {};
volatile int native_touch_ys[12] = {};
volatile int native_touch_ids[12] = {};

/* Active Stylus seqlock & sink interface consumed by NativeHidInput.cpp (Report 4) */
volatile uint32_t native_stylus_seq = 0;
volatile uint32_t native_stylus_hid_reports = 0;
volatile uint32_t native_stylus_flags = 0;
volatile uint32_t native_stylus_x = 0;
volatile uint32_t native_stylus_y = 0;
volatile uint32_t native_stylus_pressure = 0;
volatile int32_t  native_stylus_tilt_x = 0;
volatile int32_t  native_stylus_tilt_y = 0;

/* Diagnostic telemetry printed by JinghuHeartbeatThread */
volatile uint32_t jinghu_touch_stage = 0;
volatile uint32_t jinghu_touch_frames = 0;
volatile uint32_t jinghu_touch_contacts = 0;
volatile uint32_t jinghu_touch_sclk_khz = 0;
volatile uint32_t jinghu_touch_full_frame = 0;
volatile int jinghu_touch_error = 0;
volatile uint32_t jinghu_stylus_stage = 0;
volatile uint32_t jinghu_stylus_frames = 0;
volatile uint32_t jinghu_stylus_in_range = 0;
char jinghu_stylus_diag_str[192] = "init";
char jinghu_stylus_raw_str[256] = "";
extern volatile uint32_t jinghu_hall_lid_closed __attribute__((weak_import));
extern volatile uint32_t jinghu_dock_tx_state __attribute__((weak_import));
extern volatile uint32_t jinghu_dock_present __attribute__((weak_import));
extern volatile uint32_t xring_batt_ext __attribute__((weak_import));
extern uint32_t jinghu_backlight_is_display_blank(void) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kSpmiPhys       = 0xE0001000ULL;
constexpr uint64_t kDwGpio2Page    = 0xE000C000ULL;
constexpr uint32_t kDwGpio2Off     = 0x100u;
constexpr uint64_t kLpisLockPhys   = 0xE1500000ULL;
constexpr uint64_t kSpi9Phys       = 0xE1507000ULL;

constexpr uint32_t kGpio2ResetBit  = 10u; /* PAD_GPIO_074 -> DR0 bit 10 */
constexpr uint32_t kGpio2IrqBit    = 12u; /* PAD_GPIO_076 -> EXT bit 12 (active low) */
constexpr uint32_t kGpio2CsBit     = 16u; /* PAD_GPIO_080 -> DR1 bit 0 */

constexpr uint32_t kDwGpioDdr      = 0x04u;
constexpr uint32_t kDwGpioDr0      = 0x08u;
constexpr uint32_t kDwGpioDr1      = 0x0Cu;
constexpr uint32_t kDwGpioIntEn    = 0x30u;
constexpr uint32_t kDwGpioIntMask  = 0x34u;
constexpr uint32_t kDwGpioExt      = 0x50u;

constexpr uint32_t kSpi9LockReq    = 0x00001003u;
constexpr uint32_t kSpi9LockRel    = 0x00100003u;
constexpr uint32_t kSpi9LockMaster = 3u;

constexpr uint32_t kDwSpiCtrlr0    = 0x00u;
constexpr uint32_t kDwSpiCtrlr1    = 0x04u;
constexpr uint32_t kDwSpiSsienr    = 0x08u;
constexpr uint32_t kDwSpiSer       = 0x10u;
constexpr uint32_t kDwSpiBaudr     = 0x14u;
constexpr uint32_t kDwSpiTxftlr    = 0x18u;
constexpr uint32_t kDwSpiRxftlr    = 0x1Cu;
constexpr uint32_t kDwSpiSr        = 0x28u;
constexpr uint32_t kDwSpiImr       = 0x2Cu;
constexpr uint32_t kDwSpiIcr       = 0x48u;
constexpr uint32_t kDwSpiDmacr     = 0x4Cu;
constexpr uint32_t kDwSpiDr        = 0x60u;
constexpr uint32_t kDwSpiRxSampDly = 0xF0u;
constexpr uint32_t kSpiDmaWrapSel  = 0x160u;
constexpr uint32_t kSpiDmaWrapMask = 0x180u;

constexpr uint32_t kSpiSrBusy      = (1u << 0);
constexpr uint32_t kSpiSrTfnf      = (1u << 1);
constexpr uint32_t kSpiSrTfe       = (1u << 2);
constexpr uint32_t kSpiSrRfne      = (1u << 3);
constexpr uint32_t kSpiCtrlr0Dfs8  = (7u << 16);
constexpr uint32_t kSpiCtrlr0End   = (1u << 25);

constexpr uint32_t kSpmiCh1Data    = 0x1A0u;
constexpr uint32_t kSpmiCh1Entry   = 0x1B0u;
constexpr uint32_t kSpmiSid        = 15u;
constexpr uint32_t kSpmiExtWriteL  = 0x30u;
constexpr uint32_t kSpmiExtReadL   = 0x38u;
constexpr uint32_t kSpmiEnd        = (1u << 29);
constexpr uint32_t kSpmiErr        = (1u << 30);

constexpr uint16_t kPmicMldo1En      = 0x0A0Cu;
constexpr uint16_t kPmicMldo1Vsel    = 0x0A0Fu;
constexpr uint8_t  kPmicMldo1_1v80   = 0x0Fu;
constexpr uint16_t kPmicHldo5En      = 0x0A30u;
constexpr uint16_t kPmicHldo5VselCfg = 0x0A32u;
constexpr uint16_t kPmicHldo5Vsel    = 0x0A33u;
constexpr uint8_t  kPmicHldo5_3v30   = 0x18u;

constexpr uint64_t kFfaSuccess32    = 0x84000061ULL;
constexpr uint64_t kFfaInterrupt32  = 0x84000062ULL;
constexpr uint64_t kFfaVersion32    = 0x84000063ULL;
constexpr uint64_t kFfaIdGet32      = 0x84000069ULL;
constexpr uint64_t kFfaRun32        = 0x8400006DULL;
constexpr uint64_t kFfaDirectReq64  = 0xC400006FULL;
constexpr uint64_t kFfaDirectResp64 = 0xC4000070ULL;
constexpr uint16_t kFfaXsp1Id       = 0x8001u;

constexpr uint64_t kFfaFidResetSet  = 0xC3001400ULL;
constexpr uint64_t kFfaFidIocCfgGet = 0xC3001D00ULL;
constexpr uint64_t kFfaFidIocCfgSet = 0xC3001D01ULL;
constexpr uint64_t kFfaFidIocFnGet  = 0xC3001D02ULL;
constexpr uint64_t kFfaFidIocFnSet  = 0xC3001D03ULL;
constexpr uint64_t kFfaFidClkSecDiv = 0xC3002803ULL;
constexpr uint64_t kFfaFidClkSecGt  = 0xC3002804ULL;
constexpr uint64_t kSmcFidSpiPin    = 0xC3002C00ULL;

struct TouchHw {
    volatile uint32_t *gpio2 = nullptr;
    volatile uint32_t *spi = nullptr;
    volatile uint32_t *hwlock = nullptr;
    volatile uint32_t *spmi = nullptr;
    uint32_t fifoLen = 16u;
    uint16_t ffaHostId = 0u;
    uint32_t rotation = 3u; /* 90 deg CCW: portrait (21360x32000) -> landscape (3200x2136) */
    uint32_t swapXy = 0u;
    uint32_t invX = 0u;
    uint32_t invY = 0u;
};

static TouchHw gHw;
static bool gStarted = false;
static void (*volatile gSinkFn)(void *) = nullptr;
static void *volatile gSinkCtx = nullptr;
static void (*volatile gStylusSinkFn)(void *) = nullptr;
static void *volatile gStylusSinkCtx = nullptr;

static void smcCpu0(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                    uint64_t out[8])
{
    processor_t prev = thread_bind(cpu_to_processor(0));
    thread_block(THREAD_CONTINUE_NULL);
    register uint64_t r0 __asm__("x0") = a0;
    register uint64_t r1 __asm__("x1") = a1;
    register uint64_t r2 __asm__("x2") = a2;
    register uint64_t r3 __asm__("x3") = a3;
    register uint64_t r4 __asm__("x4") = a4;
    register uint64_t r5 __asm__("x5") = a5;
    register uint64_t r6 __asm__("x6") = a6;
    register uint64_t r7 __asm__("x7") = a7;
    __asm__ volatile("smc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
                       "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
                     :
                     : "memory");
    thread_bind(prev);
    if (out) {
        out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3;
        out[4] = r4; out[5] = r5; out[6] = r6; out[7] = r7;
    }
}

static int ffaInit(TouchHw *hw)
{
    uint64_t out[8] = {};
    smcCpu0(kFfaVersion32, 0x00010001ULL, 0, 0, 0, 0, 0, 0, out);
    if (static_cast<int32_t>(static_cast<uint32_t>(out[0])) < 0) {
        smcCpu0(kFfaVersion32, 0x00010000ULL, 0, 0, 0, 0, 0, 0, out);
        if (static_cast<int32_t>(static_cast<uint32_t>(out[0])) < 0) return -1;
    }
    smcCpu0(kFfaIdGet32, 0, 0, 0, 0, 0, 0, 0, out);
    if (static_cast<uint32_t>(out[0]) != static_cast<uint32_t>(kFfaSuccess32)) return -2;
    hw->ffaHostId = static_cast<uint16_t>(out[2] & 0xFFFFu);
    return 0;
}

static int ffaReq(TouchHw *hw, uint64_t fid, uint64_t d0, uint64_t d1,
                  uint64_t d2, uint64_t d3, uint64_t *r0, uint64_t *r2)
{
    uint64_t ids = (static_cast<uint64_t>(hw->ffaHostId) << 16) | static_cast<uint64_t>(kFfaXsp1Id);
    uint64_t out[8] = {};
    smcCpu0(kFfaDirectReq64, ids, 0, fid, d0, d1, d2, d3, out);
    for (unsigned i = 0; i < 64u && static_cast<uint32_t>(out[0]) == static_cast<uint32_t>(kFfaInterrupt32); ++i) {
        smcCpu0(kFfaRun32, out[1], 0, 0, 0, 0, 0, 0, out);
    }
    if (out[0] != kFfaDirectResp64) return -1;
    if (r0) *r0 = out[3];
    if (r2) *r2 = out[5];
    return 0;
}

static int spmiXfer(TouchHw *hw, uint16_t reg, uint8_t *val, bool write)
{
    if (!hw->spmi || !val) return -1;
    volatile uint32_t *entry = hw->spmi + (kSpmiCh1Entry / 4u);
    volatile uint32_t *data  = hw->spmi + (kSpmiCh1Data / 4u);
    uint32_t cmd = 0x80000000u |
                   (kSpmiSid << 24) |
                   (static_cast<uint32_t>(reg) << 8) |
                   (write ? kSpmiExtWriteL : kSpmiExtReadL);
    if (write) {
        __asm__ volatile("dsb st" ::: "memory");
        *data = static_cast<uint32_t>(*val);
    }
    __asm__ volatile("dsb st" ::: "memory");
    *entry = cmd;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned t = 0; t < 2000u; ++t) {
        uint32_t st = *entry;
        __asm__ volatile("dsb ld" ::: "memory");
        if (st & kSpmiErr) return -2;
        if (st & kSpmiEnd) {
            if (!write) {
                uint32_t v = *data;
                __asm__ volatile("dsb ld" ::: "memory");
                *val = static_cast<uint8_t>(v & 0xFFu);
            }
            return 0;
        }
        IODelay(10);
    }
    return -3;
}

static void gpio2Set(TouchHw *hw, uint32_t bit, bool high)
{
    uint32_t regOff = (bit < 16u) ? kDwGpioDr0 : kDwGpioDr1;
    uint32_t b = bit & 15u;
    uint32_t val = (1u << (b + 16u)) | ((high ? 1u : 0u) << b);
    __asm__ volatile("dsb st" ::: "memory");
    hw->gpio2[regOff / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t spi9Rd(TouchHw *hw, uint32_t off)
{
    uint32_t v = hw->spi[off / 4u];
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static void spi9Wr(TouchHw *hw, uint32_t off, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    hw->spi[off / 4u] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void spi9Init(TouchHw *hw, uint32_t baudr, int endianBit)
{
    gpio2Set(hw, kGpio2CsBit, true);
    spi9Wr(hw, kDwSpiSsienr, 0u);
    spi9Wr(hw, kDwSpiImr, 0u);
    spi9Wr(hw, kSpiDmaWrapMask, 0x3u);
    spi9Wr(hw, kSpiDmaWrapSel, 0u);
    spi9Wr(hw, kDwSpiDmacr, 0u);
    (void)spi9Rd(hw, kDwSpiIcr);
    spi9Wr(hw, kDwSpiSer, 0u);

    uint32_t fifo = 1u;
    for (; fifo < 64u; ++fifo) {
        spi9Wr(hw, kDwSpiTxftlr, fifo);
        if (spi9Rd(hw, kDwSpiTxftlr) != fifo) break;
    }
    spi9Wr(hw, kDwSpiTxftlr, 0u);
    spi9Wr(hw, kDwSpiRxftlr, 0u);
    hw->fifoLen = (fifo <= 1u) ? 16u : fifo;

    uint32_t cr0 = kSpiCtrlr0Dfs8 | (endianBit ? kSpiCtrlr0End : 0u);
    spi9Wr(hw, kDwSpiCtrlr0, cr0);
    spi9Wr(hw, kDwSpiCtrlr1, 0u);
    spi9Wr(hw, kDwSpiBaudr, baudr);
    spi9Wr(hw, kDwSpiRxSampDly, baudr >> 1);
    spi9Wr(hw, kDwSpiSer, 1u);
    spi9Wr(hw, kDwSpiSsienr, 1u);
}

static inline void touchSpinUs(uint32_t us)
{
    if (us == 0u) return;
    uint64_t t0 = 0, freq = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0\n\tmrs %1, cntfrq_el0" : "=r"(t0), "=r"(freq));
    if (freq == 0ULL) freq = 24000000ULL;
    const uint64_t target = t0 + (static_cast<uint64_t>(us) * freq + 999999ULL) / 1000000ULL;
    for (;;) {
        uint64_t now = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if (now >= target) break;
        __asm__ volatile("yield" ::: "memory");
    }
}

static int hwlockAcquire(TouchHw *hw)
{
    if (!hw->hwlock) return 0;
    for (unsigned i = 0; i < 20u; ++i) {
        uint32_t owner = hw->hwlock[2] & 0xFFu;
        __asm__ volatile("dsb ld" ::: "memory");
        if (owner == 0u) {
            __asm__ volatile("dsb st" ::: "memory");
            hw->hwlock[0] = kSpi9LockReq;
            __asm__ volatile("dsb sy" ::: "memory");
            owner = hw->hwlock[2] & 0xFFu;
            __asm__ volatile("dsb ld" ::: "memory");
            if (owner == kSpi9LockMaster) return 1;
        } else if (owner == 0xFFu) {
            return 0;
        }
        touchSpinUs(10u);
    }
    return 0;
}

static void hwlockRelease(TouchHw *hw)
{
    if (!hw->hwlock) return;
    __asm__ volatile("dsb st" ::: "memory");
    hw->hwlock[0] = kSpi9LockRel;
    __asm__ volatile("dsb sy" ::: "memory");
}

static int gtpBusXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    TouchHw *hw = static_cast<TouchHw *>(ctx);
    int locked = hwlockAcquire(hw);
    uint32_t maxIn = (hw->fifoLen > 4u) ? (hw->fifoLen - 2u) : hw->fifoLen;
    if (maxIn < 1u) maxIn = 1u;
    if (maxIn > 32u) maxIn = 32u;

    volatile uint32_t *srReg = hw->spi + (kDwSpiSr / 4u);
    volatile uint32_t *drReg = hw->spi + (kDwSpiDr / 4u);
    for (unsigned d = 0; d < 256u && (*srReg & kSpiSrRfne); ++d) {
        (void)*drReg;
    }

    gpio2Set(hw, kGpio2CsBit, false);
    touchSpinUs(2u);

    size_t txd = 0, rxd = 0;
    unsigned stalls = 0;
    int rc = 0;
    while (rxd < len) {
        int prog = 0;
        uint32_t sr = *srReg;
        while (txd < len && (txd - rxd) < maxIn && (sr & kSpiSrTfnf)) {
            *drReg = tx ? static_cast<uint32_t>(tx[txd]) : 0xFFu;
            ++txd; prog = 1;
            sr = *srReg;
        }
        while (rxd < txd && (sr & kSpiSrRfne)) {
            uint8_t b = static_cast<uint8_t>(*drReg & 0xFFu);
            if (rx) rx[rxd] = b;
            ++rxd; prog = 1;
            sr = *srReg;
        }
        if (prog) {
            stalls = 0;
        } else if (++stalls > 200000u) {
            rc = -2;
            break;
        }
    }
    for (unsigned w = 0; w < 200000u; ++w) {
        uint32_t sr = *srReg;
        if ((sr & kSpiSrTfe) && !(sr & kSpiSrBusy)) break;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    touchSpinUs(2u);
    gpio2Set(hw, kGpio2CsBit, true);
    if (locked) hwlockRelease(hw);
    return rc;
}

static int gtpBusIrq(void *ctx)
{
    TouchHw *hw = static_cast<TouchHw *>(ctx);
    uint32_t v = hw->gpio2[kDwGpioExt / 4u];
    __asm__ volatile("dsb ld" ::: "memory");
    return static_cast<int>((v >> kGpio2IrqBit) & 1u);
}

static void gtpBusWaitUs(void *, unsigned us)
{
    if (us == 0u) return;
    if (us <= 200u) {
        touchSpinUs(us);
    } else {
        IOSleep((us + 999u) / 1000u);
    }
}

static void gtpBusWaitMs(void *, unsigned ms)
{
    if (ms > 0u) IOSleep(ms);
}

static void pulseReset(TouchHw *hw)
{
    gpio2Set(hw, kGpio2ResetBit, false);
    IOSleep(20);
    gpio2Set(hw, kGpio2ResetBit, true);
    IOSleep(120);
}

static void transformCoord(const TouchHw *hw, uint16_t inX, uint16_t inY, int *outX, int *outY)
{
    uint16_t x = inX;
    uint16_t y = inY;
    if (hw->swapXy) {
        uint16_t t = x; x = y; y = t;
    }
    if (hw->invX) x = static_cast<uint16_t>(32767u - x);
    if (hw->invY) y = static_cast<uint16_t>(32767u - y);
    switch (hw->rotation & 3u) {
    case 1u: { uint16_t nx = static_cast<uint16_t>(32767u - y); uint16_t ny = x; x = nx; y = ny; break; }
    case 2u: { x = static_cast<uint16_t>(32767u - x); y = static_cast<uint16_t>(32767u - y); break; }
    case 3u: { uint16_t nx = y; uint16_t ny = static_cast<uint16_t>(32767u - x); x = nx; y = ny; break; }
    default: break;
    }
    /* NativeHidInput consumes exact lossless 0..32767 normalized coordinates directly. */
    *outX = static_cast<int>(x);
    *outY = static_cast<int>(y);
}

extern "C" void jinghu_dvfs_touch_kick(void) __attribute__((weak_import));
extern "C" size_t jinghu_bt_stylus_format_status(char *out, size_t cap) __attribute__((weak_import));

/* Goodix 7997F Active Pen & Charger constants (binary-verified from goodix_core_jinghu.ko) */
constexpr uint8_t  kGtpCmdStylusStatus    = 0xA4u; /* brl_send_stylus_status */
constexpr uint8_t  kGtpCmdChargerOn       = 0xAFu; /* brl_charger_on (live-verified ACK 0/80) */
constexpr uint8_t  kGtpCmdSetPenFreq      = 0x6Du; /* goodix_set_ic_pen_freq */
constexpr uint16_t kGtpThpTlvStylusTx1    = 0x000Cu;
constexpr uint16_t kGtpThpTlvStylusTx2    = 0x000Du;
constexpr uint16_t kGtpPenMaxPressure     = 8192u;
constexpr uint32_t kStylusFlagTip         = (1u << 0);
constexpr uint32_t kStylusFlagBarrel      = (1u << 1);
constexpr uint32_t kStylusFlagInvert      = (1u << 2);
constexpr uint32_t kStylusFlagEraser      = (1u << 3);
constexpr uint32_t kStylusFlagSecBarrel   = (1u << 4);
constexpr uint32_t kStylusFlagInRange     = (1u << 5);
constexpr uint32_t kStylusFlagConfidence  = (1u << 6);

/* Live BLE HOGP stylus state fed passively by JinghuBtUart.cpp (XringBtStylusTapCore.h) */
static volatile uint32_t gBleModel = 0u;
static volatile uint32_t gBleConnected = 0u;
static volatile uint32_t gBleBattery = 0u;
static volatile uint32_t gBlePressRaw = 0u;
static volatile uint64_t gBlePressNs = 0ULL;
static volatile uint32_t gBleKeyFlags = 0u;
static volatile uint32_t gBlePressRx = 0u;
static volatile uint32_t gBleKeyRx = 0u;

/* Live sysctl control mailbox (consumed inside jinghuTouchWorker -> zero SPI9 contention) */
static volatile uint32_t gTouchPendingCmd = 0u;
static volatile uint32_t gTouchOpMode = 0u; /* 0=THP(0x90=01), 1=THP-B(0x90=07), 2=ModeA(0x91=81) */
static int32_t  gPenRc90 = -99, gPenRc91 = -99;
static uint8_t  gPenAck90 = 0xFFu, gPenAck91 = 0xFFu;
static uint32_t gLastCmdVal = 0u;
static int32_t  gLastCmdRc = 0;
static uint8_t  gLastCmdAck = 0xFFu;
static char     gRawDumpStr[192] = "";
static char     gTouchHealthStr[160] = "init";

static uint64_t touchNowNs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static int8_t clampTiltDeg(int32_t d)
{
    if (d < -90) return -90;
    if (d > 90) return 90;
    return static_cast<int8_t>(d);
}

static void rotateStylusCoordTilt(const TouchHw *hw, uint16_t nx, uint16_t ny,
                                  int8_t ntx, int8_t nty,
                                  uint16_t *ox, uint16_t *oy, int8_t *otx, int8_t *oty)
{
    uint16_t rx = nx, ry = ny;
    int32_t rtx = ntx, rty = nty;
    switch (hw->rotation & 3u) {
    case 1u: rx = static_cast<uint16_t>(32767u - ny); ry = nx; rtx = -nty; rty = ntx; break;
    case 2u: rx = static_cast<uint16_t>(32767u - nx); ry = static_cast<uint16_t>(32767u - ny); rtx = -ntx; rty = -nty; break;
    case 3u: rx = ny; ry = static_cast<uint16_t>(32767u - nx); rtx = nty; rty = -ntx; break;
    default: break;
    }
    *ox = rx; *oy = ry; *otx = clampTiltDeg(rtx); *oty = clampTiltDeg(rty);
}

static void publishStylus(uint32_t flags, uint16_t x, uint16_t y, uint16_t pressure, int8_t tx, int8_t ty)
{
    uint32_t seq = native_stylus_seq;
    native_stylus_seq = seq + 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    native_stylus_flags = flags;
    native_stylus_x = x;
    native_stylus_y = y;
    native_stylus_pressure = pressure;
    native_stylus_tilt_x = tx;
    native_stylus_tilt_y = ty;
    __asm__ volatile("dmb ish" ::: "memory");
    native_stylus_seq = seq + 2u;

    __atomic_store_n(&jinghu_stylus_in_range, (flags & kStylusFlagInRange) ? 1u : 0u, __ATOMIC_RELEASE);
    if (flags & kStylusFlagInRange) {
        __atomic_fetch_add(&jinghu_stylus_frames, 1u, __ATOMIC_RELAXED);
        if (&jinghu_dvfs_touch_kick != nullptr) jinghu_dvfs_touch_kick();
    }
    auto cb = __atomic_load_n(&gStylusSinkFn, __ATOMIC_ACQUIRE);
    auto ctx = __atomic_load_n(&gStylusSinkCtx, __ATOMIC_ACQUIRE);
    if (cb) cb(ctx);
}

static int32_t gPenRcA4 = -99, gPenRc6D = -99, gPenRcAF = -99;
static uint8_t gPenAckA4 = 0xFFu, gPenAck6D = 0xFFu, gPenAckAF = 0xFFu;
static uint8_t gChargerModeSent = 0u, gStylusModeSent = 1u;
static uint32_t gBleFusedPenHits = 0u;
static uint32_t gBleSelfCapHits = 0u;
static uint32_t gBleStreamTipHits = 0u;
static int32_t  gBlePenMaxDiff = 0, gBlePenMaxSelf = 0;
static uint32_t gBlePressMax = 0u;
static uint32_t gBlePressNzRx = 0u;
static uint32_t gBleLastPressLen = 0u;
static uint8_t  gBleLastPressBytes[8] = {};
static uint8_t  gBleStreamCandFrames = 0u;
static int32_t  gBleStreamCandR = -1, gBleStreamCandC = -1;
static bool     gBlePenHavePos = false;
static int32_t  gBlePenFxQ4 = 0, gBlePenFyQ4 = 0;
static int32_t  gBlePenLastR = -1, gBlePenLastC = -1;
static bool     gPen5aHavePos = false;
static int32_t  gPen5aFxQ4 = 0, gPen5aFyQ4 = 0;
static bool     gPen5aEntValid = false;
static uint16_t gPen5aEntX = 0u, gPen5aEntY = 0u;
static bool     gPen5aJumpPend = false;
static uint16_t gPen5aJumpX = 0u, gPen5aJumpY = 0u;
static uint8_t  gPen5aMissCnt = 0u;
static uint32_t gPen5aRejSnr = 0u, gPen5aRejEnt = 0u, gPen5aRejJmp = 0u;
static bool     gSelfBaseReady = false;
static uint16_t gSelfBaseFrames = 0u;
static int32_t  gSelfBaseQ4[GTP_THP_MAX_ROWS + GTP_THP_MAX_COLS] = {};
static int32_t  gSelfDiff[GTP_THP_MAX_ROWS + GTP_THP_MAX_COLS] = {};
static bool     gSelfDiffValid = false;
static uint8_t gLastModeAB0 = 0u, gLastModeAB8 = 0u;
static int32_t gMaxTlvPeak[8] = {};
static uint32_t gMaxFlen = 0u, gMaxNsub = 0u, gSeen5a = 0u;
constexpr uint16_t kGtpThpTlvStylus5A = 0x005Au; /* Verified from libtouchreport_hal.so goodix_decode_frame_data_core jump table */

/* Mode-A: Try reading 26-byte Goodix 7997F on-chip Active Pen packet at touch_data_addr. */
static bool tryPollGoodixPenModeA(GTP_STATE *gtp, const TouchHw *hw,
                                  uint32_t *outFlags, uint16_t *outX, uint16_t *outY,
                                  uint16_t *outP, int8_t *outTx, int8_t *outTy)
{
    if (!gtp || gtp->info.touch_data_addr == 0u) return false;
    uint8_t buf[26] = {};
    if (gtp_spi_read(gtp, gtp->info.touch_data_addr, buf, sizeof(buf)) != 0) return false;
    gLastModeAB0 = buf[0];
    gLastModeAB8 = buf[8];
    if ((buf[0] & 0x80u) == 0u) return false;
    if (!gtp_checksum_ok(buf, 8u)) return false;
    if ((buf[8] & 0x0Du) != 0x01u) return false;
    if (!gtp_checksum_ok(buf + 8u, 18u)) return false;

    uint16_t rawX = gtp_le16(buf + 10u);
    uint16_t rawY = gtp_le16(buf + 12u);
    uint16_t rawP = gtp_le16(buf + 14u);
    int16_t  rawTx = static_cast<int16_t>(gtp_le16(buf + 16u));
    int16_t  rawTy = static_cast<int16_t>(gtp_le16(buf + 18u));
    if (rawP > kGtpPenMaxPressure) rawP = kGtpPenMaxPressure;

    uint16_t nx = (rawX >= GTP_PANEL_MAX_X) ? 32767u : static_cast<uint16_t>((static_cast<uint64_t>(rawX) * 32767ULL) / GTP_PANEL_MAX_X);
    uint16_t ny = (rawY >= GTP_PANEL_MAX_Y) ? 32767u : static_cast<uint16_t>((static_cast<uint64_t>(rawY) * 32767ULL) / GTP_PANEL_MAX_Y);
    rotateStylusCoordTilt(hw, nx, ny, clampTiltDeg(rawTx / 100), clampTiltDeg(rawTy / 100),
                          outX, outY, outTx, outTy);

    uint32_t flags = kStylusFlagInRange | kStylusFlagConfidence;
    const bool barrel = ((buf[3] >> 1) & 1u) != 0u;
    const bool sec    = ((buf[3] >> 2) & 1u) != 0u;
    if (rawP > 0u) {
        if (sec) flags |= (kStylusFlagInvert | kStylusFlagEraser);
        else     flags |= kStylusFlagTip;
    } else if (sec) {
        flags |= kStylusFlagInvert;
    }
    if (barrel) flags |= kStylusFlagBarrel;
    if (sec)    flags |= kStylusFlagSecBarrel;
    *outFlags = flags;
    *outP = rawP;
    /* Clear ready bit after consuming pen packet */
    uint8_t z = 0u;
    (void)gtp_spi_write(gtp, gtp->info.touch_data_addr, &z, 1u);
    return true;
}

static void updateStylusDiag(const GTP_STATE *gtp)
{
    if (!gtp) return;
    char buf[192] = {};
    int pos = snprintf(buf, sizeof(buf), "a4=%d/%02x 6d=%d/%02x fl=%u/%u n=%u/%u s5a=%u ta=0x%x(%02x,%02x) tlv=",
                       gPenRcA4, gPenAckA4, gPenRc6D, gPenAck6D,
                       gtp->thp.frame_len, gMaxFlen, gtp->thp.nsub, gMaxNsub, gSeen5a,
                       gtp->info.touch_data_addr, gLastModeAB0, gLastModeAB8);
    if (pos < 0) pos = 0;
    for (unsigned i = 0; i < gtp->thp.tlv_count && i < 8u && static_cast<size_t>(pos) + 18u < sizeof(buf); ++i) {
        int w = snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos), "%s%x:%u(%d)",
                         i ? "," : "", gtp->thp.tlv_types[i], gtp->thp.tlv_lens[i], gMaxTlvPeak[i]);
        if (w > 0) pos += w;
    }
    memcpy(jinghu_stylus_diag_str, buf, sizeof(jinghu_stylus_diag_str));
}

/* Mode-B: Scan already-fetched full THP frame for Goodix 7997F Active Stylus TLV 0x5A (90),
 * verified directly from odm/lib64/libtouchreport_hal.so::goodix_decode_frame_data_core (0x23b2c):
 *   tlv+4: tx1[rows*(I16,Q16)], rx1[cols*(I16,Q16)], tx2[rows*(I16,Q16)], rx2[cols*(I16,Q16)]
 *   tlv+4+8*(rows+cols): trailer [u16 pressure][u8 btn/status]... */
static bool tryDecodeGoodixPenModeB(const GTP_STATE *gtp, const TouchHw *hw,
                                    uint32_t *outFlags, uint16_t *outX, uint16_t *outY,
                                    uint16_t *outP, int8_t *outTx, int8_t *outTy)
{
    if (!gtp || !gtp->thp.use_full_frame || gtp->thp.frame_len <= GTP_THP_HDR_LEN + 4u) return false;
    const uint32_t rows = gtp->thp.rows;
    const uint32_t cols = gtp->thp.cols;
    const uint8_t *f = gtp->thp_full;
    const uint32_t flen = gtp->thp.frame_len;
    const uint32_t nsub = gtp->thp.nsub;
    if (flen > gMaxFlen) gMaxFlen = flen;
    if (nsub > gMaxNsub) gMaxNsub = nsub;

    const uint8_t *s5a = nullptr;
    uint16_t s5aLen = 0u;
    uint16_t seenTypes[12] = {};
    uint16_t seenLens[12] = {};
    unsigned seenCnt = 0u;

    uint32_t off = GTP_THP_HDR_LEN;
    for (unsigned i = 0; i < nsub && i < 16u && off + 4u <= flen; ++i) {
        uint16_t slen = gtp_le16(f + off);
        uint16_t stype = gtp_le16(f + off + 2u);
        if (slen < 4u || off + slen > flen) break;
        if (seenCnt < 12u) {
            seenTypes[seenCnt] = stype;
            seenLens[seenCnt] = slen;
            ++seenCnt;
        }
        if (i < 8u && stype != GTP_THP_SUB_TYPE_MUTUAL && slen > 12u) {
            const int16_t *p = reinterpret_cast<const int16_t *>(f + off + 12u);
            unsigned cnt = (slen - 12u) / 2u;
            int32_t pk = 0;
            for (unsigned k = 0; k < cnt && k < 512u; ++k) {
                int32_t av = p[k] < 0 ? -static_cast<int32_t>(p[k]) : static_cast<int32_t>(p[k]);
                if (av > pk) pk = av;
            }
            if (pk > gMaxTlvPeak[i]) gMaxTlvPeak[i] = pk;
        }
        if (stype == kGtpThpTlvStylus5A) {
            s5a = f + off;
            s5aLen = slen;
            ++gSeen5a;
        }
        off += slen;
    }

    /* Publish live seen TLV list until 0x5A arrives; immediately capture any unusual/non-9026 frame! */
    if (!s5a) {
        if (gSeen5a == 0u && (flen != 9026u || (gtp->thp.good_frames & 63u) == 1u)) {
            int pos = snprintf(jinghu_stylus_raw_str, sizeof(jinghu_stylus_raw_str), "live(fl=%u,n=%u):", flen, nsub);
            for (unsigned k = 0; k < seenCnt && pos > 0 && static_cast<size_t>(pos) + 12u < sizeof(jinghu_stylus_raw_str); ++k) {
                int w = snprintf(jinghu_stylus_raw_str + pos, sizeof(jinghu_stylus_raw_str) - static_cast<size_t>(pos),
                                 "%s%x:%u", k ? "," : "", seenTypes[k], seenLens[k]);
                if (w > 0) pos += w;
            }
        }
        return false;
    }

    /* Decode TLV 0x5A: EXACT byte order verified BOTH from libtouchreport_hal.so::goodix_decode_frame_data_core
     * (0x234f4/0x23684..0x23ba8: w8=drv_num=rows=51, w9=sen_num=cols=76) AND Boot 129 live hardware test:
     *   +0                : tip_row  (4*rows = 204B = rows*2 int16, short axis 2136, physical UP/DOWN)
     *   +4*rows           : tip_col  (4*cols = 304B = cols*2 int16, long axis 3200, physical LEFT/RIGHT)
     *   +4*rows+4*cols    : ring_row (4*rows = 204B)
     *   +8*rows+4*cols    : ring_col (4*cols = 304B)
     *   +8*(rows+cols)    : trailer (pressure, buttons, status, freq-hop nibbles) */
    const uint32_t iqTotal = 8u * (rows + cols);
    if (s5aLen < 4u + iqTotal + 4u || rows == 0u || cols == 0u || rows > GTP_THP_MAX_ROWS || cols > GTP_THP_MAX_COLS) {
        snprintf(jinghu_stylus_raw_str, sizeof(jinghu_stylus_raw_str),
                 "5a_short(len=%u need=%u r=%u c=%u)", s5aLen, 4u + iqTotal + 4u, rows, cols);
        return false;
    }
    const uint8_t *pay = s5a + 4u;
    const int16_t *tipRowBuf = reinterpret_cast<const int16_t *>(pay);
    const int16_t *tipColBuf = reinterpret_cast<const int16_t *>(pay + rows * 4u);
    const uint8_t *tr = pay + iqTotal;

    /* Boot 131: Hard-lock to hardware-verified interleaved (I,Q) (5aI) encoding!
     * Removing dynamic useSplit prevents weak/noisy frames from flipping to 5aS and teleporting
     * the cursor to the wrong half of the screen. Use alpha-max-beta-min Euclidean norm. */
    auto iqMag = [](int32_t v0, int32_t v1) -> int32_t {
        int32_t a = (v0 < 0) ? -v0 : v0;
        int32_t b = (v1 < 0) ? -v1 : v1;
        return (a > b) ? (a + ((b * 3) >> 3)) : (b + ((a * 3) >> 3));
    };
    int32_t rMag[GTP_THP_MAX_ROWS] = {};
    int32_t cMag[GTP_THP_MAX_COLS] = {};
    uint32_t br = 0u, bc = 0u;
    int32_t rRawMax = -1, cRawMax = -1;
    for (uint32_t r = 0; r < rows; ++r) {
        int32_t m = iqMag(tipRowBuf[r * 2u], tipRowBuf[r * 2u + 1u]);
        rMag[r] = m;
        if (m > rRawMax) { rRawMax = m; br = r; }
    }
    for (uint32_t c = 0; c < cols; ++c) {
        int32_t m = iqMag(tipColBuf[c * 2u], tipColBuf[c * 2u + 1u]);
        cMag[c] = m;
        if (m > cRawMax) { cRawMax = m; bc = c; }
    }

    /* Compute far-field baseline & far-field max (|i - peak| >= 5) so the pen's own peak
     * never biases its baseline, and broadband/multi-peak RF interference is cleanly rejected! */
    auto evalAxisSnr = [](int32_t *mag, uint32_t n, uint32_t pkIdx, int32_t *outFarMax) -> int32_t {
        int64_t farSum = 0;
        uint32_t farCnt = 0u;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t d = (i >= pkIdx) ? (i - pkIdx) : (pkIdx - i);
            if (d >= 5u) { farSum += mag[i]; ++farCnt; }
        }
        int32_t base = (farCnt > 0u) ? static_cast<int32_t>(farSum / static_cast<int64_t>(farCnt)) : 0;
        int32_t farMax = 0;
        for (uint32_t i = 0; i < n; ++i) {
            int32_t v = mag[i] - base;
            mag[i] = v;
            uint32_t d = (i >= pkIdx) ? (i - pkIdx) : (pkIdx - i);
            if (d >= 5u && v > farMax) farMax = v;
        }
        *outFarMax = farMax;
        return mag[pkIdx];
    };
    int32_t rFarMax = 0, cFarMax = 0;
    int32_t brVal = evalAxisSnr(rMag, rows, br, &rFarMax);
    int32_t bcVal = evalAxisSnr(cMag, cols, bc, &cFarMax);

    uint16_t rawPress = static_cast<uint16_t>(tr[0] | (static_cast<uint16_t>(tr[1]) << 8));
    uint8_t btnByte = tr[2];
    snprintf(jinghu_stylus_raw_str, sizeof(jinghu_stylus_raw_str),
             "5aI(len=%u,cnt=%u,pk=%d/%d@r%u,%d/%d@c%u,p=%u,rej=%u/%u/%u,tr=%02x%02x%02x%02x)",
             s5aLen, gSeen5a, brVal, rFarMax, br, bcVal, cFarMax, bc, rawPress,
             gPen5aRejSnr, gPen5aRejEnt, gPen5aRejJmp, tr[0], tr[1], tr[2], tr[3]);

    int32_t best = (brVal < bcVal) ? brVal : bcVal;
    if (best < 220) return false;
    /* Far-field SNR gate: true localized pen tip must stand >= 1.8x above strongest far-field noise channel */
    if ((rFarMax > 60 && brVal * 10 < rFarMax * 18) || (cFarMax > 60 && bcVal * 10 < cFarMax * 18)) {
        ++gPen5aRejSnr;
        return false;
    }

    /* 3-tap weighted sub-channel centroid with Q8 precision */
    int64_t srw = 0, sr = 0, scw = 0, sc = 0;
    uint32_t r0 = (br > 0u) ? (br - 1u) : 0u, r1 = (br + 1u < rows) ? (br + 1u) : (rows - 1u);
    uint32_t c0 = (bc > 0u) ? (bc - 1u) : 0u, c1 = (bc + 1u < cols) ? (bc + 1u) : (cols - 1u);
    for (uint32_t r = r0; r <= r1; ++r) {
        if (rMag[r] > 0) { srw += rMag[r]; sr += static_cast<int64_t>(rMag[r]) * (static_cast<int64_t>(r) << 8); }
    }
    for (uint32_t c = c0; c <= c1; ++c) {
        if (cMag[c] > 0) { scw += cMag[c]; sc += static_cast<int64_t>(cMag[c]) * (static_cast<int64_t>(c) << 8); }
    }
    if (srw <= 0 || scw <= 0) return false;
    uint16_t nx = static_cast<uint16_t>((static_cast<uint64_t>(sr / srw) * 32767ULL) / (static_cast<uint64_t>(rows - 1u) << 8));
    uint16_t ny = static_cast<uint16_t>((static_cast<uint64_t>(sc / scw) * 32767ULL) / (static_cast<uint64_t>(cols - 1u) << 8));
    uint16_t rx = 0u, ry = 0u;
    rotateStylusCoordTilt(hw, nx, ny, 0, 0, &rx, &ry, outTx, outTy);

    /* Boot 131: 2-frame spatial entry confirmation + 2-frame mid-stroke teleport/outlier rejector!
     * Eliminates both idle/hover-edge ghost spikes and single-frame RF/EMI cursor teleports. */
    if (!gPen5aHavePos) {
        if (!gPen5aEntValid) {
            gPen5aEntX = rx; gPen5aEntY = ry; gPen5aEntValid = true;
            return false;
        }
        int32_t edx = static_cast<int32_t>(rx) - static_cast<int32_t>(gPen5aEntX);
        int32_t edy = static_cast<int32_t>(ry) - static_cast<int32_t>(gPen5aEntY);
        if (static_cast<int64_t>(edx) * edx + static_cast<int64_t>(edy) * edy > 2200LL * 2200LL) {
            ++gPen5aRejEnt;
            gPen5aEntX = rx; gPen5aEntY = ry;
            return false;
        }
        gPen5aEntValid = false;
        gPen5aJumpPend = false;
        gPen5aFxQ4 = static_cast<int32_t>(rx) << 4;
        gPen5aFyQ4 = static_cast<int32_t>(ry) << 4;
        gPen5aHavePos = true;
    } else {
        int32_t curX = (gPen5aFxQ4 + 8) >> 4;
        int32_t curY = (gPen5aFyQ4 + 8) >> 4;
        int32_t dx = static_cast<int32_t>(rx) - curX;
        int32_t dy = static_cast<int32_t>(ry) - curY;
        int64_t d2 = static_cast<int64_t>(dx) * dx + static_cast<int64_t>(dy) * dy;
        if (d2 > 2600LL * 2600LL) {
            if (gPen5aJumpPend) {
                int32_t jdx = static_cast<int32_t>(rx) - static_cast<int32_t>(gPen5aJumpX);
                int32_t jdy = static_cast<int32_t>(ry) - static_cast<int32_t>(gPen5aJumpY);
                if (static_cast<int64_t>(jdx) * jdx + static_cast<int64_t>(jdy) * jdy <= 1800LL * 1800LL) {
                    /* Confirmed real relocation on 2 consecutive frames */
                    gPen5aJumpPend = false;
                    gPen5aFxQ4 = static_cast<int32_t>(rx) << 4;
                    gPen5aFyQ4 = static_cast<int32_t>(ry) << 4;
                } else {
                    ++gPen5aRejJmp;
                    gPen5aJumpX = rx; gPen5aJumpY = ry;
                    rx = static_cast<uint16_t>(curX < 0 ? 0 : (curX > 32767 ? 32767 : curX));
                    ry = static_cast<uint16_t>(curY < 0 ? 0 : (curY > 32767 ? 32767 : curY));
                }
            } else {
                ++gPen5aRejJmp;
                gPen5aJumpPend = true;
                gPen5aJumpX = rx; gPen5aJumpY = ry;
                rx = static_cast<uint16_t>(curX < 0 ? 0 : (curX > 32767 ? 32767 : curX));
                ry = static_cast<uint16_t>(curY < 0 ? 0 : (curY > 32767 ? 32767 : curY));
            }
        } else {
            gPen5aJumpPend = false;
            int32_t txQ4 = static_cast<int32_t>(rx) << 4;
            int32_t tyQ4 = static_cast<int32_t>(ry) << 4;
            int32_t ex = txQ4 - gPen5aFxQ4;
            int32_t ey = tyQ4 - gPen5aFyQ4;
            int32_t alpha = (d2 < 36LL * 36LL) ? 5 : ((d2 < 160LL * 160LL) ? 10 : ((d2 < 600LL * 600LL) ? 14 : 16));
            gPen5aFxQ4 += (ex >= 0) ? ((alpha * ex + 8) >> 4) : -((alpha * (-ex) + 8) >> 4);
            gPen5aFyQ4 += (ey >= 0) ? ((alpha * ey + 8) >> 4) : -((alpha * (-ey) + 8) >> 4);
            int32_t fx = (gPen5aFxQ4 + 8) >> 4;
            int32_t fy = (gPen5aFyQ4 + 8) >> 4;
            if (fx < 0) fx = 0; if (fx > 32767) fx = 32767;
            if (fy < 0) fy = 0; if (fy > 32767) fy = 32767;
            rx = static_cast<uint16_t>(fx);
            ry = static_cast<uint16_t>(fy);
        }
    }
    *outX = rx;
    *outY = ry;

    uint32_t flags = kStylusFlagInRange | kStylusFlagConfidence;
    uint16_t press = (rawPress > kGtpPenMaxPressure) ? kGtpPenMaxPressure : rawPress;
    /* Fuse fresh BLE HOGP Report 0x05 pressure (8192 levels) & Report 0x02 side buttons */
    const bool bleConn = (__atomic_load_n(&gBleConnected, __ATOMIC_ACQUIRE) != 0u);
    const uint64_t bleAgeNs = touchNowNs() - __atomic_load_n(&gBlePressNs, __ATOMIC_ACQUIRE);
    if (bleConn && bleAgeNs < 300000000ULL) {
        uint32_t bp = __atomic_load_n(&gBlePressRaw, __ATOMIC_ACQUIRE);
        if (bp > kGtpPenMaxPressure) bp = kGtpPenMaxPressure;
        if (bp > press) press = static_cast<uint16_t>(bp);
    }
    const uint32_t bleKeys = __atomic_load_n(&gBleKeyFlags, __ATOMIC_ACQUIRE);
    /* When BLE is connected, trust Focus Pen M80P's hardware pressure sensor (>= 16) for tip-down
     * so hovering close to the glass tracks smoothly without false clicks! Only fall back to RF
     * peak threshold when BLE is disconnected (unpaired pen). */
    const bool tipDown = (press >= 16u) || (!bleConn && best >= 1800);
    if (tipDown) {
        if (bleKeys & kStylusFlagSecBarrel) flags |= (kStylusFlagInvert | kStylusFlagEraser);
        else                                flags |= kStylusFlagTip;
        if (press == 0u) {
            int32_t p = ((best - 1800) * static_cast<int32_t>(kGtpPenMaxPressure)) / 6000;
            if (p < 128) p = 128;
            if (p > static_cast<int32_t>(kGtpPenMaxPressure)) p = static_cast<int32_t>(kGtpPenMaxPressure);
            press = static_cast<uint16_t>(p);
        }
    } else if (bleKeys & kStylusFlagSecBarrel) {
        flags |= kStylusFlagInvert;
    }
    if ((btnByte & 0x01u) || (bleKeys & kStylusFlagBarrel))    flags |= kStylusFlagBarrel;
    if ((btnByte & 0x02u) || (bleKeys & kStylusFlagSecBarrel)) flags |= kStylusFlagSecBarrel;
    *outFlags = flags;
    *outP = press;
    return true;
}

/* Update running baseline for Self-Capacitance TLV 0x14 (51 TX rows + 76 RX cols = 127 int16)
 * straight from the already-fetched full THP frame (0 extra SPI cost). A 1mm active stylus tip
 * produces a much sharper self-cap spike than mutual-cap when grounded by the user's hand. */
static void updateSelfCapFromFrame(const GTP_STATE *gtp, bool fingerOrPenActive)
{
    gSelfDiffValid = false;
    if (!gtp || !gtp->thp.use_full_frame || gtp->thp.frame_len <= GTP_THP_HDR_LEN + 16u) return;
    const uint32_t rows = gtp->thp.rows;
    const uint32_t cols = gtp->thp.cols;
    const uint32_t total = rows + cols;
    if (total == 0u || total > GTP_THP_MAX_ROWS + GTP_THP_MAX_COLS) return;

    const uint8_t *f = gtp->thp_full;
    const uint32_t flen = gtp->thp.frame_len;
    const uint32_t nsub = gtp->thp.nsub;
    const int16_t *sc = nullptr;
    uint32_t off = GTP_THP_HDR_LEN;
    for (unsigned i = 0u; i < nsub && i < 16u && off + 4u <= flen; ++i) {
        uint16_t slen = gtp_le16(f + off);
        uint16_t stype = gtp_le16(f + off + 2u);
        if (slen < 4u || off + slen > flen) break;
        if (stype == 0x0014u && slen >= 14u + total * 2u) {
            /* Binary-verified from libtouchreport_hal.so@0x239bc: TLV 0x14 self-cap array starts at +0x0E (14B) */
            sc = reinterpret_cast<const int16_t *>(f + off + 14u);
            break;
        }
        off += slen;
    }
    if (!sc) return;

    if (!gSelfBaseReady) {
        if (gSelfBaseFrames < 8u) {
            for (uint32_t i = 0u; i < total; ++i) {
                gSelfBaseQ4[i] += static_cast<int32_t>(sc[i]);
            }
            gSelfBaseFrames++;
            if (gSelfBaseFrames == 8u) {
                for (uint32_t i = 0u; i < total; ++i) {
                    gSelfBaseQ4[i] <<= 1; /* (sum / 8) * 16 */
                }
                gSelfBaseReady = true;
            }
        }
        return;
    }

    /* Compute signed delta & subtract per-axis median to remove common-mode shift */
    int64_t rSum = 0, cSum = 0;
    for (uint32_t r = 0u; r < rows; ++r) {
        int32_t d = static_cast<int32_t>(sc[r]) - (gSelfBaseQ4[r] >> 4);
        gSelfDiff[r] = d;
        rSum += d;
    }
    for (uint32_t c = 0u; c < cols; ++c) {
        int32_t d = static_cast<int32_t>(sc[rows + c]) - (gSelfBaseQ4[rows + c] >> 4);
        gSelfDiff[rows + c] = d;
        cSum += d;
    }
    const int32_t rAvg = static_cast<int32_t>(rSum / rows);
    const int32_t cAvg = static_cast<int32_t>(cSum / cols);
    for (uint32_t r = 0u; r < rows; ++r) gSelfDiff[r] -= rAvg;
    for (uint32_t c = 0u; c < cols; ++c) gSelfDiff[rows + c] -= cAvg;
    gSelfDiffValid = true;

    /* Adapt baseline smoothly while idle */
    if (!fingerOrPenActive) {
        for (uint32_t i = 0u; i < total; ++i) {
            int32_t d = static_cast<int32_t>(sc[i]) - (gSelfBaseQ4[i] >> 4);
            int32_t step = d >> 3;
            if (step == 0 && d != 0) step = (d > 0) ? 1 : -1;
            if (step > 32) step = 32;
            if (step < -32) step = -32;
            gSelfBaseQ4[i] += step;
        }
    }
}

/* Hybrid BLE-Pressure + Goodix Mutual/Self-Cap Pen Tip decoder:
 * Xiaomi Focus Pen M80P (VID 0x0022 PID 0x4D80) streams live 8192-level tip pressure over BLE Report 0x05.
 * Because a 1mm fine stylus tip produces a much smaller mutual-cap signal (~25..120) than a 10mm finger,
 * when BLE physically confirms tip contact (blePress >= 8), we use a sensitive BLE-gated threshold on
 * diff_mat (rejecting palm blobs >= 12 cells, with spatial continuity bonus) and fall back to Self-Cap
 * TLV 0x14 row+col cross-peak if mutual-cap is below threshold! */
static bool tryDecodeBleFusedPenTip(const GTP_STATE *gtp, const TouchHw *hw,
                                    uint16_t lastX, uint16_t lastY, bool prevInRange,
                                    uint32_t *outFlags, uint16_t *outX, uint16_t *outY,
                                    uint16_t *outP, int8_t *outTx, int8_t *outTy)
{
    if (!gtp || !hw || !gtp->thp.calibrated) return false;
    if (__atomic_load_n(&gBleConnected, __ATOMIC_ACQUIRE) == 0u) return false;
    const uint64_t pNs = __atomic_load_n(&gBlePressNs, __ATOMIC_ACQUIRE);
    if (pNs == 0ULL) return false;
    const uint64_t now = touchNowNs();
    uint32_t blePress = __atomic_load_n(&gBlePressRaw, __ATOMIC_ACQUIRE);
    if (blePress > kGtpPenMaxPressure) blePress = kGtpPenMaxPressure;
    const uint64_t ageNs = (now >= pNs) ? (now - pNs) : 0ULL;
    const bool bleStreaming = (ageNs < 300000000ULL);
    const uint64_t maxAgeNs = (blePress >= 1u) ? 600000000ULL : 300000000ULL;
    if (ageNs >= maxAgeNs) {
        gBlePenHavePos = false;
        gBlePenLastR = -1;
        gBlePenLastC = -1;
        gBleStreamCandFrames = 0u;
        gBleStreamCandR = -1;
        gBleStreamCandC = -1;
        return false;
    }

    const uint32_t bleKeys = __atomic_load_n(&gBleKeyFlags, __ATOMIC_ACQUIRE);

    /* Boot 129: CRITICAL FIX — NEVER hold prevInRange=true while blePress < 12!
     * Focus Pen M80P streams raw=0 BLE keepalive packets at 100 Hz for 29 seconds after a tap;
     * returning true on blePress < 12 && ageNs < 120ms locked prevStylusInRange=true and
     * palmRejectTicks=60 for 29 full seconds, completely killing finger touch!
     * Also keep capacitive fallback strictly ABOVE the panel noise floor (tipMinPk >= 2*nf,
     * selfCap >= 55) so random noise spikes never teleport the cursor to (1600, 0). */
    const bool streamFallback = false;
    if (blePress < 16u || ageNs >= 150000000ULL) {
        gBlePenHavePos = false;
        gBlePenLastR = -1;
        gBlePenLastC = -1;
        gBleStreamCandFrames = 0u;
        gBleStreamCandR = -1;
        gBleStreamCandC = -1;
        return false;
    }

    const uint32_t rows = gtp->thp.rows;
    const uint32_t cols = gtp->thp.cols;
    int32_t nf = gtp->thp.cal_noise_max;
    if (nf < 25) nf = 25;
    if (nf > 55) nf = 55;
    int32_t tipMinPk = (nf * 2) + 10;
    if (tipMinPk < 80) tipMinPk = 80;
    if (tipMinPk > 140) tipMinPk = 140;

    /* Pass 1: Find the best COMPACT (non-palm) local peak in mutual-cap diff_mat */
    int32_t bestScore = 0, bestVal = 0, rawMaxD = 0;
    int32_t bestR = -1, bestC = -1;
    for (uint32_t r = 0; r < rows; ++r) {
        uint32_t r0 = (r > 0u) ? (r - 1u) : 0u;
        uint32_t r1 = (r + 1u < rows) ? (r + 1u) : (rows - 1u);
        for (uint32_t c = 0; c < cols; ++c) {
            uint32_t idx = r * cols + c;
            int32_t v = static_cast<int32_t>(gtp->thp.diff_mat[idx]);
            if (v > rawMaxD) rawMaxD = v;
            if (v < tipMinPk) continue;
            uint32_t c0 = (c > 0u) ? (c - 1u) : 0u;
            uint32_t c1 = (c + 1u < cols) ? (c + 1u) : (cols - 1u);
            bool isMax = true;
            for (uint32_t nr = r0; nr <= r1 && isMax; ++nr) {
                for (uint32_t nc = c0; nc <= c1; ++nc) {
                    uint32_t nidx = nr * cols + nc;
                    if (nidx == idx) continue;
                    int32_t nv = static_cast<int32_t>(gtp->thp.diff_mat[nidx]);
                    if (nv > v || (nv == v && nidx < idx)) { isMax = false; break; }
                }
            }
            if (!isMax) continue;

            /* Connected-component palm exclusion: >= 12 cells (or >= 20 for strong sharp peak) is a resting palm;
             * in streamFallback (blePress==0), restrict to compact 1..6 cell stylus tips so fingers stay on finger path! */
            int32_t compThd = v / 3;
            if (compThd < 20) compThd = 20;
            const uint8_t maxComp = streamFallback ? 6u : ((v >= 60) ? 20u : 12u);
            uint16_t qbuf[22];
            uint8_t qn = 0u, qh = 0u;
            qbuf[qn++] = static_cast<uint16_t>(idx);
            while (qh < qn && qn < static_cast<uint8_t>(maxComp + 1u)) {
                uint16_t cur = qbuf[qh++];
                uint32_t cr = cur / cols, cc = cur % cols;
                static const int8_t drc[4][2] = { {-1,0}, {1,0}, {0,-1}, {0,1} };
                for (unsigned d = 0u; d < 4u && qn < static_cast<uint8_t>(maxComp + 1u); ++d) {
                    int32_t nr = static_cast<int32_t>(cr) + drc[d][0];
                    int32_t nc = static_cast<int32_t>(cc) + drc[d][1];
                    if (nr < 0 || nr >= static_cast<int32_t>(rows) || nc < 0 || nc >= static_cast<int32_t>(cols)) continue;
                    uint16_t nidx = static_cast<uint16_t>(static_cast<uint32_t>(nr) * cols + static_cast<uint32_t>(nc));
                    if (static_cast<int32_t>(gtp->thp.diff_mat[nidx]) < compThd) continue;
                    bool seen = false;
                    for (uint8_t s = 0u; s < qn; ++s) {
                        if (qbuf[s] == nidx) { seen = true; break; }
                    }
                    if (!seen) qbuf[qn++] = nidx;
                }
            }
            if (qn >= maxComp) continue; /* Skip resting palm blob; keep searching for sharp pen tip */

            /* Boot 126: Outlier jump rejection — during an active stroke, reject weak random spikes
             * far from the previous tip (> 16 cells away) unless the signal is unmistakably strong. */
            int32_t score = v;
            if (gBlePenLastR >= 0 && gBlePenLastC >= 0) {
                int32_t dr = static_cast<int32_t>(r) - gBlePenLastR;
                int32_t dc = static_cast<int32_t>(c) - gBlePenLastC;
                int32_t d2 = dr * dr + dc * dc;
                if (d2 <= 36) {
                    score = (v * 3) / 2;
                } else if (d2 > 256 && v < tipMinPk * 2) {
                    continue;
                }
            }
            if (score > bestScore) {
                bestScore = score;
                bestVal = v;
                bestR = static_cast<int32_t>(r);
                bestC = static_cast<int32_t>(c);
            }
        }
    }
    if (rawMaxD > gBlePenMaxDiff) gBlePenMaxDiff = rawMaxD;

    /* Pass 2: Always evaluate Self-Cap TLV 0x14 TX+RX cross-peak (updates telemetry and serves as primary
     * fallback when a 1mm POM stylus tip produces weak mutual-cap signal!) */
    int32_t srMax = 0, scMax = 0;
    int32_t srIdx = -1, scIdx = -1;
    if (gSelfDiffValid) {
        for (uint32_t r = 0u; r < rows; ++r) {
            int32_t av = gSelfDiff[r] < 0 ? -gSelfDiff[r] : gSelfDiff[r];
            if (av > srMax) { srMax = av; srIdx = static_cast<int32_t>(r); }
        }
        for (uint32_t c = 0u; c < cols; ++c) {
            int32_t av = gSelfDiff[rows + c] < 0 ? -gSelfDiff[rows + c] : gSelfDiff[rows + c];
            if (av > scMax) { scMax = av; scIdx = static_cast<int32_t>(c); }
        }
        int32_t sMin = (srMax < scMax) ? srMax : scMax;
        if (sMin > gBlePenMaxSelf) gBlePenMaxSelf = sMin;
    }

    bool usedSelfCap = false;
    int32_t row_q8 = 0, col_q8 = 0;
    if (bestR >= 0 && bestC >= 0) {
        if (streamFallback) {
            /* Require 2 consecutive frames within 2 cells in streamFallback mode so zero noise spikes click */
            if (gBleStreamCandR >= 0 && gBleStreamCandC >= 0) {
                int32_t dr = bestR - gBleStreamCandR;
                int32_t dc = bestC - gBleStreamCandC;
                if (dr * dr + dc * dc <= 9) {
                    if (gBleStreamCandFrames < 10u) gBleStreamCandFrames++;
                } else {
                    gBleStreamCandFrames = 1u;
                }
            } else {
                gBleStreamCandFrames = 1u;
            }
            gBleStreamCandR = bestR;
            gBleStreamCandC = bestC;
            if (gBleStreamCandFrames < 2u) {
                return false;
            }
            ++gBleStreamTipHits;
        }
        int32_t wmin = bestVal / 5;
        if (wmin < 6) wmin = 6;
        int32_t r0 = (bestR > 1) ? (bestR - 1) : 0;
        int32_t r1 = (bestR + 1 < static_cast<int32_t>(rows)) ? (bestR + 1) : (static_cast<int32_t>(rows) - 1);
        int32_t c0 = (bestC > 1) ? (bestC - 1) : 0;
        int32_t c1 = (bestC + 1 < static_cast<int32_t>(cols)) ? (bestC + 1) : (static_cast<int32_t>(cols) - 1);
        int64_t wsum = 0, rsum = 0, csum = 0;
        for (int32_t r = r0; r <= r1; ++r) {
            for (int32_t c = c0; c <= c1; ++c) {
                int32_t w = static_cast<int32_t>(gtp->thp.diff_mat[static_cast<uint32_t>(r) * cols + static_cast<uint32_t>(c)]);
                int32_t weff = w - wmin;
                if (weff > 0) {
                    wsum += weff;
                    rsum += static_cast<int64_t>(r) * weff;
                    csum += static_cast<int64_t>(c) * weff;
                }
            }
        }
        if (wsum <= 0) {
            wsum = bestVal;
            rsum = static_cast<int64_t>(bestR) * bestVal;
            csum = static_cast<int64_t>(bestC) * bestVal;
        }
        row_q8 = static_cast<int32_t>((rsum << 8) / wsum);
        col_q8 = static_cast<int32_t>((csum << 8) / wsum);
        gBlePenLastR = bestR;
        gBlePenLastC = bestC;
    } else if (!streamFallback && gSelfDiffValid) {
        int32_t sMin = (srMax < scMax) ? srMax : scMax;
        /* Boot 128: With real BLE pressure >= 12 confirming tip contact on glass, allow sensitive
         * self-cap cross-peak (>= 18) for 1mm POM stylus tips while keeping outlier jump guard. */
        bool jumpOk = true;
        if (gBlePenLastR >= 0 && gBlePenLastC >= 0 && srIdx >= 0 && scIdx >= 0) {
            int32_t dr = srIdx - gBlePenLastR;
            int32_t dc = scIdx - gBlePenLastC;
            if (dr * dr + dc * dc > 256 && sMin < 60) jumpOk = false;
        }
        if (srIdx >= 0 && scIdx >= 0 && sMin >= 55 && jumpOk) {
            int64_t rw = 0, rs = 0, cw = 0, cs = 0;
            int32_t r0 = (srIdx > 1) ? (srIdx - 1) : 0;
            int32_t r1 = (srIdx + 1 < static_cast<int32_t>(rows)) ? (srIdx + 1) : (static_cast<int32_t>(rows) - 1);
            int32_t c0 = (scIdx > 1) ? (scIdx - 1) : 0;
            int32_t c1 = (scIdx + 1 < static_cast<int32_t>(cols)) ? (scIdx + 1) : (static_cast<int32_t>(cols) - 1);
            for (int32_t r = r0; r <= r1; ++r) {
                int32_t av = gSelfDiff[r] < 0 ? -gSelfDiff[r] : gSelfDiff[r];
                if (av >= srMax / 3) { rw += av; rs += static_cast<int64_t>(r) * av; }
            }
            for (int32_t c = c0; c <= c1; ++c) {
                int32_t av = gSelfDiff[rows + c] < 0 ? -gSelfDiff[rows + c] : gSelfDiff[rows + c];
                if (av >= scMax / 3) { cw += av; cs += static_cast<int64_t>(c) * av; }
            }
            if (rw > 0 && cw > 0) {
                row_q8 = static_cast<int32_t>((rs << 8) / rw);
                col_q8 = static_cast<int32_t>((cs << 8) / cw);
                bestR = srIdx;
                bestC = scIdx;
                gBlePenLastR = srIdx;
                gBlePenLastC = scIdx;
                usedSelfCap = true;
                ++gBleSelfCapHits;
            }
        }
    }

    uint16_t sx = lastX, sy = lastY;
    if (bestR >= 0 && bestC >= 0) {
        const int32_t edge_z = 307;
        const int32_t rMaxQ8 = static_cast<int32_t>(rows - 1u) * 256;
        const int32_t cMaxQ8 = static_cast<int32_t>(cols - 1u) * 256;
        const int32_t rFullQ8 = static_cast<int32_t>(rows) * 256;
        const int32_t cFullQ8 = static_cast<int32_t>(cols) * 256;
        int32_t ur = (row_q8 < edge_z) ? ((row_q8 * (edge_z + 128)) / edge_z)
                   : ((row_q8 > rMaxQ8 - edge_z) ? (rFullQ8 - ((rMaxQ8 - row_q8) * (edge_z + 128)) / edge_z) : (row_q8 + 128));
        int32_t uc = (col_q8 < edge_z) ? ((col_q8 * (edge_z + 128)) / edge_z)
                   : ((col_q8 > cMaxQ8 - edge_z) ? (cFullQ8 - ((cMaxQ8 - col_q8) * (edge_z + 128)) / edge_z) : (col_q8 + 128));
        int32_t nx32 = static_cast<int32_t>((static_cast<int64_t>(ur) * 32767LL + (rFullQ8 / 2)) / rFullQ8);
        int32_t ny32 = static_cast<int32_t>((static_cast<int64_t>(uc) * 32767LL + (cFullQ8 / 2)) / cFullQ8);
        if (nx32 < 0) nx32 = 0; if (nx32 > 32767) nx32 = 32767;
        if (ny32 < 0) ny32 = 0; if (ny32 > 32767) ny32 = 32767;
        int8_t dtx = 0, dty = 0;
        rotateStylusCoordTilt(hw, static_cast<uint16_t>(nx32), static_cast<uint16_t>(ny32), 0, 0, &sx, &sy, &dtx, &dty);

        if (!gBlePenHavePos) {
            gBlePenFxQ4 = static_cast<int32_t>(sx) << 4;
            gBlePenFyQ4 = static_cast<int32_t>(sy) << 4;
            gBlePenHavePos = true;
        } else {
            int32_t txQ4 = static_cast<int32_t>(sx) << 4;
            int32_t tyQ4 = static_cast<int32_t>(sy) << 4;
            int32_t ex = txQ4 - gBlePenFxQ4;
            int32_t ey = tyQ4 - gBlePenFyQ4;
            int64_t d2 = (static_cast<int64_t>(ex >> 4) * (ex >> 4)) + (static_cast<int64_t>(ey >> 4) * (ey >> 4));
            int32_t alpha = usedSelfCap ? 5 : ((d2 < 80LL * 80LL) ? 6 : ((d2 < 320LL * 320LL) ? 11 : 16));
            gBlePenFxQ4 += (ex >= 0) ? ((alpha * ex + 8) >> 4) : -((alpha * (-ex) + 8) >> 4);
            gBlePenFyQ4 += (ey >= 0) ? ((alpha * ey + 8) >> 4) : -((alpha * (-ey) + 8) >> 4);
            int32_t fx = (gBlePenFxQ4 + 8) >> 4;
            int32_t fy = (gBlePenFyQ4 + 8) >> 4;
            if (fx < 0) fx = 0; if (fx > 32767) fx = 32767;
            if (fy < 0) fy = 0; if (fy > 32767) fy = 32767;
            sx = static_cast<uint16_t>(fx);
            sy = static_cast<uint16_t>(fy);
        }
    } else if (!gBlePenHavePos || streamFallback) {
        if (streamFallback) {
            gBleStreamCandFrames = 0u;
            gBleStreamCandR = -1;
            gBleStreamCandC = -1;
            gBlePenHavePos = false;
            gBlePenLastR = -1;
            gBlePenLastC = -1;
        }
        return false;
    }

    uint32_t flags = kStylusFlagInRange | kStylusFlagConfidence;
    if (bleKeys & kStylusFlagSecBarrel) flags |= (kStylusFlagInvert | kStylusFlagEraser | kStylusFlagSecBarrel);
    else                                flags |= kStylusFlagTip;
    if (bleKeys & kStylusFlagBarrel)    flags |= kStylusFlagBarrel;
    *outFlags = flags;
    *outX = sx;
    *outY = sy;
    *outP = static_cast<uint16_t>(blePress ? blePress : 2048u);
    *outTx = 0;
    *outTy = 0;
    ++gBleFusedPenHits;
    return true;
}

/* Boot 126: Emit a stylus tip contact via Report ID 3 (Touch Screen Contact ID 1).
 * Verified live on macOS 27.3 that WindowServer SkyLight drops Report ID 4 (Pen Digitizer)
 * with "hid_event_callback: Invalid event type: 11" (0 mouse clicks/drags), whereas Report ID 3
 * natively drives macOS pointer clicks, taps, drags, and drawing strokes with palm rejection! */
static void publishStylusAsTouch(uint32_t flags, uint16_t sx, uint16_t sy)
{
    const bool tipDown = ((flags & (kStylusFlagTip | kStylusFlagEraser)) != 0u);
    uint32_t seq = native_touch_seq;
    native_touch_seq = seq + 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    if (tipDown) {
        native_touch_count = 1u;
        native_touch_xs[0] = static_cast<int>(sx);
        native_touch_ys[0] = static_cast<int>(sy);
        native_touch_ids[0] = 1;
    } else {
        native_touch_count = 0u;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = seq + 2u;

    if (tipDown) {
        __atomic_fetch_add(&jinghu_touch_contacts, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&jinghu_stylus_frames, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&jinghu_stylus_in_range, 1u, __ATOMIC_RELEASE);
        if (&jinghu_dvfs_touch_kick != nullptr) {
            jinghu_dvfs_touch_kick();
        }
    } else {
        __atomic_store_n(&jinghu_stylus_in_range, 0u, __ATOMIC_RELEASE);
    }
    auto cb = __atomic_load_n(&gSinkFn, __ATOMIC_ACQUIRE);
    auto ctx = __atomic_load_n(&gSinkCtx, __ATOMIC_ACQUIRE);
    if (cb) cb(ctx);
}

static void publishContacts(const TouchHw *hw, const GTP_FRAME *frame)
{
    int xs[GTP_SLOTS] = {};
    int ys[GTP_SLOTS] = {};
    int ids[GTP_SLOTS] = {};
    uint32_t count = 0;

    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
        if (frame->contact[s].down) {
            transformCoord(hw, frame->contact[s].x, frame->contact[s].y, &xs[count], &ys[count]);
            ids[count] = static_cast<int>(s + 1u);
            ++count;
        }
    }

    uint32_t seq = native_touch_seq;
    native_touch_seq = seq + 1u; /* odd = writer active */
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
        native_touch_ids[i] = ids[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = seq + 2u; /* even = coherent snapshot */

    if (count > 0u) {
        __atomic_fetch_add(&jinghu_touch_contacts, 1u, __ATOMIC_RELAXED);
        if (&jinghu_dvfs_touch_kick != nullptr) {
            jinghu_dvfs_touch_kick();
        }
    }

    auto cb = __atomic_load_n(&gSinkFn, __ATOMIC_ACQUIRE);
    auto ctx = __atomic_load_n(&gSinkCtx, __ATOMIC_ACQUIRE);
    if (cb) {
        cb(ctx);
    }
}

static void jinghuTouchWorker(void *, wait_result_t)
{
    IOSleep(3000);
    jinghu_touch_stage = 1u;

    PE_parse_boot_argn("touch-rot", &gHw.rotation, sizeof(gHw.rotation));
    PE_parse_boot_argn("touch-swap", &gHw.swapXy, sizeof(gHw.swapXy));
    PE_parse_boot_argn("touch-invx", &gHw.invX, sizeof(gHw.invX));
    PE_parse_boot_argn("touch-invy", &gHw.invY, sizeof(gHw.invY));

    vm_offset_t gpio2Base = ml_io_map(static_cast<vm_offset_t>(kDwGpio2Page), 0x1000u);
    vm_offset_t spiBase   = ml_io_map(static_cast<vm_offset_t>(kSpi9Phys), 0x1000u);
    vm_offset_t lockBase  = ml_io_map(static_cast<vm_offset_t>(kLpisLockPhys), 0x1000u);
    vm_offset_t spmiBase  = ml_io_map(static_cast<vm_offset_t>(kSpmiPhys), 0x1000u);
    if (!gpio2Base || !spiBase) {
        jinghu_touch_error = -1;
        printf("[JINGHU_TOUCH] ERR: ml_io_map failed\n");
        thread_terminate(current_thread());
        return;
    }
    gHw.gpio2  = reinterpret_cast<volatile uint32_t *>(gpio2Base + kDwGpio2Off);
    gHw.spi    = reinterpret_cast<volatile uint32_t *>(spiBase);
    gHw.hwlock = lockBase ? reinterpret_cast<volatile uint32_t *>(lockBase) : nullptr;
    gHw.spmi   = spmiBase ? reinterpret_cast<volatile uint32_t *>(spmiBase) : nullptr;
    jinghu_touch_stage = 2u;

    /* 1. SPMI power rails: mldo1 1.80V, hldo5 3.30V */
    uint8_t m1 = 0, h5 = 0;
    int rc1 = spmiXfer(&gHw, kPmicMldo1En, &m1, false);
    int rc2 = spmiXfer(&gHw, kPmicHldo5En, &h5, false);
    bool turnedOn = false;
    if (rc1 == 0 && (m1 & 0x80u) == 0u) {
        uint8_t v = kPmicMldo1_1v80;
        (void)spmiXfer(&gHw, kPmicMldo1Vsel, &v, true);
        v = 0x01u;
        (void)spmiXfer(&gHw, kPmicMldo1En, &v, true);
        IODelay(300);
        turnedOn = true;
    }
    if (rc2 == 0 && (h5 & 0x80u) == 0u) {
        uint8_t v = kPmicHldo5_3v30;
        (void)spmiXfer(&gHw, kPmicHldo5VselCfg, &v, true);
        (void)spmiXfer(&gHw, kPmicHldo5Vsel, &v, true);
        v = 0x01u;
        (void)spmiXfer(&gHw, kPmicHldo5En, &v, true);
        IODelay(300);
        turnedOn = true;
    }
    if (turnedOn) IOSleep(50);

    /* 2. GPIO2 CS (bit 16 DR1), RESET (bit 10 DR0), IRQ (bit 12 input) */
    uint32_t preDdr = gHw.gpio2[kDwGpioDdr / 4u];
    gpio2Set(&gHw, kGpio2CsBit, true);
    gpio2Set(&gHw, kGpio2ResetBit, true);
    gHw.gpio2[kDwGpioIntMask / 4u] |= (1u << kGpio2IrqBit);
    gHw.gpio2[kDwGpioIntEn / 4u]   &= ~(1u << kGpio2IrqBit);
    gHw.gpio2[kDwGpioDdr / 4u] = (preDdr | (1u << kGpio2CsBit) | (1u << kGpio2ResetBit)) & ~(1u << kGpio2IrqBit);
    __asm__ volatile("dsb sy" ::: "memory");

    /* 3. CPU0-pinned FF-A xsp1 SPI9 pinmux, clocks, reset */
    int ffaRc = ffaInit(&gHw);
    uint64_t clkDiv = 15ULL;
    if (ffaRc == 0) {
        uint64_t out[8] = {};
        smcCpu0(kSmcFidSpiPin, 0ULL, 0, 0, 0, 0, 0, 0, out);
        smcCpu0(kSmcFidSpiPin, 0ULL, 9ULL, 0, 0, 0, 0, 0, out);
        static const struct { uint32_t grp, func, ds, pull; } kPins[6] = {
            {77u, 4u, 3u, 0u}, {78u, 4u, 3u, 0u}, {79u, 4u, 4u, 0u},
            {80u, 0u, 4u, 0u}, {74u, 0u, 1u, 0u}, {76u, 0u, 1u, 0u},
        };
        for (unsigned i = 0; i < 6u; ++i) {
            uint64_t r = 0, val = 0;
            if (ffaReq(&gHw, kFfaFidIocFnGet, kPins[i].grp, 0, 0, 0, &r, &val) == 0 && r == 0) {
                uint32_t nv = (static_cast<uint32_t>(val) & ~7u) | (kPins[i].func & 7u);
                (void)ffaReq(&gHw, kFfaFidIocFnSet, kPins[i].grp, nv, 0, 0, &r, nullptr);
            }
            if (ffaReq(&gHw, kFfaFidIocCfgGet, kPins[i].grp, 0, 0, 0, &r, &val) == 0 && r == 0) {
                uint32_t nv = (static_cast<uint32_t>(val) & ~0xFCu) | ((kPins[i].ds & 0xFu) << 4) | ((kPins[i].pull & 3u) << 2);
                (void)ffaReq(&gHw, kFfaFidIocCfgSet, kPins[i].grp, nv, 0, 0, &r, nullptr);
            }
        }
        uint64_t r = 0;
        (void)ffaReq(&gHw, kFfaFidClkSecGt, 6ULL, 1ULL, 1ULL, 0, &r, nullptr);
        (void)ffaReq(&gHw, kFfaFidClkSecGt, 8ULL, 1ULL, 1ULL, 0, &r, nullptr);
        if (ffaReq(&gHw, kFfaFidClkSecDiv, 0ULL, 0ULL, 0, 0, &r, nullptr) == 0) {
            clkDiv = r;
        }
        if (clkDiv > 15ULL) {
            (void)ffaReq(&gHw, kFfaFidClkSecDiv, 0ULL, 1ULL, 15ULL, 0, &r, nullptr);
            if (ffaReq(&gHw, kFfaFidClkSecDiv, 0ULL, 0ULL, 0, 0, &r, nullptr) == 0 && r <= 63ULL) {
                clkDiv = r;
            }
        }
        uint32_t prst = (1u << 24) | (0x0820u << 8) | 8u;
        uint32_t srst = (1u << 24) | (0x0820u << 8) | 19u;
        (void)ffaReq(&gHw, kFfaFidResetSet, 1ULL, 0ULL, prst, 0, &r, nullptr);
        (void)ffaReq(&gHw, kFfaFidResetSet, 1ULL, 0ULL, srst, 0, &r, nullptr);
    }
    jinghu_touch_stage = 3u;

    pulseReset(&gHw);

    /* 4. Allocate Goodix 7997F state on heap (never on 32 KiB kernel thread stack) */
    GTP_STATE *gtp = static_cast<GTP_STATE *>(IOMallocData(sizeof(GTP_STATE)));
    if (!gtp) {
        jinghu_touch_error = -2;
        printf("[JINGHU_TOUCH] ERR: IOMallocData(GTP_STATE) failed\n");
        thread_terminate(current_thread());
        return;
    }
    memset(gtp, 0, sizeof(GTP_STATE));
    gtp->bus.xfer      = gtpBusXfer;
    gtp->bus.irq_level = gtpBusIrq;
    gtp->bus.wait_us   = gtpBusWaitUs;
    gtp->bus.wait_ms   = gtpBusWaitMs;
    gtp->bus.ctx       = &gHw;

    uint64_t divNum = (clkDiv <= 63ULL) ? (clkDiv + 1ULL) : 16ULL;
    uint64_t inHz = 491520000ULL / divNum;
    uint32_t b16 = static_cast<uint32_t>(((inHz + 15999999ULL) / 16000000ULL + 1ULL) & ~1ULL);
    if (b16 < 2u) b16 = 2u;
    uint32_t b8  = static_cast<uint32_t>(((inHz + 7999999ULL) / 8000000ULL + 1ULL) & ~1ULL);
    if (b8 < 2u) b8 = 2u;
    uint32_t b4  = static_cast<uint32_t>(((inHz + 3999999ULL) / 4000000ULL + 1ULL) & ~1ULL);
    if (b4 < 4u) b4 = 4u;
    uint32_t tryBaudrs[3] = { b16, b8, b4 };

    uint32_t usedBaudr = b4;
    int setupRc = -1;
    int usedEndian = -1;
    for (unsigned pass = 0; pass < 3u && setupRc != 0; ++pass) {
        if (pass > 0u) pulseReset(&gHw);
        for (unsigned bi = 0; bi < 3u && setupRc != 0; ++bi) {
            uint32_t b = tryBaudrs[bi];
            if (bi > 0u && b == tryBaudrs[bi - 1u]) continue;
            for (int endian = 1; endian >= 0; --endian) {
                spi9Init(&gHw, b, endian);
                int rc = gtp_setup(gtp);
                if (rc == 0 && (bi == 2u || gtp->confirm_rc == 0)) {
                    setupRc = 0;
                    usedBaudr = b;
                    usedEndian = endian;
                    break;
                }
            }
        }
    }
    uint64_t sclkHz = (usedBaudr > 0u) ? (inHz / static_cast<uint64_t>(usedBaudr)) : 0ULL;
    printf("[JINGHU_TOUCH] Goodix 7997F ffa=%d spmi=(%d,%d) m1=0x%02x h5=0x%02x clk_div=%llu baudr=%u sclk=%llukHz endian=%d setup_rc=%d rows=%u cols=%u frame=0x%x\n",
           ffaRc, rc1, rc2, m1, h5, static_cast<unsigned long long>(clkDiv),
           usedBaudr, static_cast<unsigned long long>(sclkHz / 1000ULL),
           usedEndian, setupRc, gtp->info.drv_num, gtp->info.sen_num, gtp->info.frame_data_addr);
    if (setupRc != 0) {
        jinghu_touch_error = setupRc;
        IOFreeData(gtp, sizeof(GTP_STATE));
        thread_terminate(current_thread());
        return;
    }
    jinghu_touch_stage = 4u;

    /* 5. Initialize THP host touch engine */
    gtp_thp_init(&gtp->thp, gtp->info.drv_num, gtp->info.sen_num);
    gtp->thp.use_full_frame = (sclkHz >= 10000000ULL) ? 1u : 0u;
    jinghu_touch_sclk_khz = static_cast<uint32_t>(sclkHz / 1000ULL);
    jinghu_touch_full_frame = gtp->thp.use_full_frame;

    /* jinghu Goodix 7997F boots directly into Xiaomi THP raw-frame mode (fl=9026, nsub=6).
     * Sending 0x90 0x01 unconditionally switches it to a 9002B nsub=0 rawdata format;
     * only send 0x9D (120Hz) + 0xA4 0x01 (stylus) + 0x6D 0x01 (pen freq) on top of boot THP,
     * and fall back to soft-reset 0xBF 0x01 only if no valid THP header appears. */
    {
        uint8_t rate = (sclkHz >= 14000000ULL) ? 0x01u : GTP_SCAN_RATE_60HZ;
        uint8_t rack = 0xFFu;
        (void)gtp_send_cmd(gtp, GTP_CMD_HTC_SCAN_RATE, &rate, 1u, &rack);
    }

    uint32_t stylusEn = 1u;
    (void)PE_parse_boot_argn("jinghu-stylus", &stylusEn, sizeof(stylusEn));
    if (stylusEn != 0u) {
        /* Boot 129: Match stock goodix_core.ko::update_pen_status — ONLY send 0xA4 0x01 at boot!
         * Stock goodix_core.ko does NOT send 0x6D 0x01 at boot (0x6D is frequency-hopping only,
         * which can hop Goodix's pen receiver away from Focus Pen M80P's default channel!). */
        uint8_t penOn = 0x01u, ackA4 = 0xFFu;
        int rcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &penOn, 1u, &ackA4);
        gPenRcA4 = rcA4; gPenAckA4 = ackA4;
        jinghu_stylus_stage = (rcA4 == 0) ? 2u : 1u;
        printf("[JINGHU_STYLUS] Goodix 7997F init: 0xA4=(%d/%02x) stage=%u\n",
               rcA4, ackA4, jinghu_stylus_stage);
    }

    uint8_t zero = 0u;
    (void)gtp_spi_write(gtp, gtp->info.frame_data_addr, &zero, 1u);
    bool gotHdr = false;
    for (unsigned w = 0; w < 20u; ++w) {
        IOSleep(10);
        if (gtp_spi_read(gtp, gtp->info.frame_data_addr, gtp->thp_hdr, GTP_THP_HDR_LEN) == 0 &&
            gtp_parse_thp_hdr(gtp->thp_hdr, nullptr, nullptr, nullptr) == 1) {
            gotHdr = true;
            break;
        }
    }
    if (!gotHdr) {
        uint8_t rst = 0x01u, ackBf = 0xFFu;
        (void)gtp_send_cmd(gtp, 0xBFu, &rst, 1u, &ackBf);
        IOSleep(120);
        if (stylusEn != 0u) {
            uint8_t penOn = 0x01u, ackA4 = 0xFFu;
            gPenRcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &penOn, 1u, &ackA4);
            gPenAckA4 = ackA4;
        }
        (void)gtp_spi_read(gtp, gtp->info.frame_data_addr, gtp->thp_hdr, GTP_THP_HDR_LEN);
    }
    (void)gtp_thp_discover_tlv(gtp);
    updateStylusDiag(gtp);
    printf("[JINGHU_STYLUS] %s\n", jinghu_stylus_diag_str);

    printf("[JINGHU_TOUCH] THP online ready=%u full=%u flen=%u nsub=%u mutual=0x%x rot=%u\n",
           gtp->thp.tlv_ready, gtp->thp.use_full_frame, gtp->thp.frame_len,
           gtp->thp.nsub, gtp->thp.mutual_addr, gHw.rotation);
    jinghu_touch_stage = 5u;

    /* 6. Main THP touch + Active Stylus tracking loop */
    bool prevActive = false;
    bool prevStylusInRange = false;
    uint16_t lastPenX = 0u, lastPenY = 0u;
    uint32_t palmRejectTicks = 0u;
    bool loggedCal = false;
    uint32_t loggedTouches = 0;
    uint32_t lastStuckCnt = 0u;
    uint32_t idleLoops = 0u;
    bool prevDockTx = false;
    bool prevDockPresent = false;
    uint32_t dockQuietTicks = 0u;
    int8_t prevChargerCmd = -1;
    int8_t prevStylusCmd = (stylusEn != 0u) ? 1 : 0;
    for (;;) {
        const bool lidClosed = (&jinghu_hall_lid_closed != nullptr) &&
                               (__atomic_load_n(&jinghu_hall_lid_closed, __ATOMIC_ACQUIRE) != 0u);
        if (lidClosed) {
            if (prevActive) {
                GTP_FRAME empty{};
                publishContacts(&gHw, &empty);
                prevActive = false;
            }
            if (prevStylusInRange) {
                publishStylus(kStylusFlagConfidence, lastPenX, lastPenY, 0u, 0, 0);
                prevStylusInRange = false;
            }
            IOSleep(40);
            continue;
        }

        /* Sync Goodix 7997F charger EMI mode (0xAF) & stylus status (0xA4) with SC9625 pen dock TX / USB charger!
         * Stock goodix_core.ko disables stylus scan (0xA4=0) & enables charger filter (0xAF=1) while the 125 kHz
         * magnetic pen charging coil is active so coil EMI never causes phantom touch jumps. */
        const bool dockTx = (&jinghu_dock_tx_state != nullptr) &&
                            (__atomic_load_n(&jinghu_dock_tx_state, __ATOMIC_ACQUIRE) != 0u);
        const bool dockPresent = (&jinghu_dock_present != nullptr) &&
                                 (__atomic_load_n(&jinghu_dock_present, __ATOMIC_ACQUIRE) != 0u);
        const bool usbChg = (&xring_batt_ext != nullptr) &&
                            (__atomic_load_n(&xring_batt_ext, __ATOMIC_ACQUIRE) != 0u);
        gtp->thp.dock_tx_active = dockTx ? 1u : 0u;

        const int8_t wantChg = (dockTx || usbChg) ? 1 : 0;
        if (wantChg != prevChargerCmd) {
            uint8_t d = static_cast<uint8_t>(wantChg);
            uint8_t ack = 0xFFu;
            gPenRcAF = gtp_send_cmd(gtp, kGtpCmdChargerOn, &d, 1u, &ack);
            gPenAckAF = ack;
            gChargerModeSent = d;
            prevChargerCmd = wantChg;
            printf("[JINGHU_TOUCH] charger_mode(0xAF=%u) dockTx=%u usb=%u -> rc=%d ack=0x%02x\n",
                   static_cast<unsigned>(d), dockTx ? 1u : 0u, usbChg ? 1u : 0u, gPenRcAF, ack);
        }
        const int8_t wantSty = (stylusEn != 0u && !dockTx && !dockPresent) ? 1 : 0;
        if (wantSty != prevStylusCmd) {
            uint8_t d = static_cast<uint8_t>(wantSty);
            uint8_t ack = 0xFFu;
            gPenRcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &d, 1u, &ack);
            gPenAckA4 = ack;
            gStylusModeSent = d;
            prevStylusCmd = wantSty;
            printf("[JINGHU_STYLUS] dock_sync(0xA4=%u) dockPres=%u dockTx=%u -> rc=%d ack=0x%02x\n",
                   static_cast<unsigned>(d), dockPresent ? 1u : 0u, dockTx ? 1u : 0u, gPenRcA4, ack);
        }
        if (dockTx != prevDockTx || dockPresent != prevDockPresent) {
            prevDockTx = dockTx;
            prevDockPresent = dockPresent;
            /* Boot 127: Absorb magnetic snap & 125 kHz Qi coil capacitance step with a 360ms quiet
             * blanking window while Goodix 0xAF=1 / 0xA4=0 settle, then re-baseline cleanly! */
            dockQuietTicks = 45u;
            if (prevActive) {
                GTP_FRAME empty{};
                publishContacts(&gHw, &empty);
                prevActive = false;
            }
            if (prevStylusInRange) {
                publishStylus(kStylusFlagConfidence, lastPenX, lastPenY, 0u, 0, 0);
                prevStylusInRange = false;
            }
            gtp->thp.calibrated = 0u;
            gtp->thp.cal_frames = 0u;
            gtp->thp.cal_noise_max = 0;
            gSelfBaseReady = false;
            gSelfBaseFrames = 0u;
            memset(gSelfBaseQ4, 0, sizeof(gSelfBaseQ4));
            memset(gtp->thp.base_q4, 0, sizeof(gtp->thp.base_q4));
            memset(gtp->thp.slot_active, 0, sizeof(gtp->thp.slot_active));
            memset(gtp->thp.slot_still_frames, 0, sizeof(gtp->thp.slot_still_frames));
            printf("[JINGHU_TOUCH] dock_sync transition pres=%u tx=%u -> 250ms blank + re-baseline\n",
                   dockPresent ? 1u : 0u, dockTx ? 1u : 0u);
        }
        if (dockQuietTicks > 0u) {
            --dockQuietTicks;
            IOSleep(8);
            continue;
        }

        /* Process any pending live sysctl command (kern.jinghu_touch_cmd) safely on SPI9 worker thread */
        const uint32_t reqCmd = __atomic_exchange_n(&gTouchPendingCmd, 0u, __ATOMIC_ACQ_REL);
        if (reqCmd != 0u) {
            gLastCmdVal = reqCmd;
            uint8_t ack = 0xFFu;
            if ((reqCmd & 0xF0000000u) == 0x10000000u) {
                uint8_t c = static_cast<uint8_t>((reqCmd >> 8) & 0xFFu);
                uint8_t d = static_cast<uint8_t>(reqCmd & 0xFFu);
                gLastCmdRc = gtp_send_cmd(gtp, c, &d, 1u, &ack);
                gLastCmdAck = ack;
                printf("[JINGHU_STYLUS] raw cmd 0x%02x(0x%02x) -> rc=%d ack=0x%02x\n", c, d, gLastCmdRc, ack);
            } else if (reqCmd == 1u || reqCmd == 2u) {
                uint8_t rawVal = (reqCmd == 2u) ? 0x07u : 0x01u;
                uint8_t coordOff = 0x00u, penOn = 0x01u;
                gPenRc90 = gtp_send_cmd(gtp, GTP_CMD_HTC_RAW, &rawVal, 1u, &gPenAck90);
                gPenRc91 = gtp_send_cmd(gtp, GTP_CMD_HTC_COORD, &coordOff, 1u, &gPenAck91);
                gPenRcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &penOn, 1u, &gPenAckA4);
                gPenRc6D = gtp_send_cmd(gtp, kGtpCmdSetPenFreq, &penOn, 1u, &gPenAck6D);
                gLastCmdRc = gPenRc90; gLastCmdAck = gPenAck90;
                __atomic_store_n(&gTouchOpMode, (reqCmd == 2u) ? 1u : 0u, __ATOMIC_RELEASE);
                gtp->thp.tlv_ready = 0u;
                IOSleep(30);
                uint8_t z0 = 0u;
                (void)gtp_spi_write(gtp, gtp->info.frame_data_addr, &z0, 1u);
                IOSleep(25);
                (void)gtp_spi_read(gtp, gtp->info.frame_data_addr, gtp->thp_hdr, GTP_THP_HDR_LEN);
                (void)gtp_thp_discover_tlv(gtp);
                updateStylusDiag(gtp);
                printf("[JINGHU_STYLUS] mode=%u (%s) 90=(%d/%02x) 91=(%d/%02x) fl=%u n=%u\n",
                       gTouchOpMode, reqCmd == 2u ? "THP-B" : "THP",
                       gPenRc90, gPenAck90, gPenRc91, gPenAck91, gtp->thp.frame_len, gtp->thp.nsub);
            } else if (reqCmd == 3u) {
                uint8_t rawOff = 0x00u, coordOn = GTP_COORD_SUPER_RES_EN, penOn = 0x01u;
                gPenRc90 = gtp_send_cmd(gtp, GTP_CMD_HTC_RAW, &rawOff, 1u, &gPenAck90);
                gPenRc91 = gtp_send_cmd(gtp, GTP_CMD_HTC_COORD, &coordOn, 1u, &gPenAck91);
                gPenRcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &penOn, 1u, &gPenAckA4);
                gPenRc6D = gtp_send_cmd(gtp, kGtpCmdSetPenFreq, &penOn, 1u, &gPenAck6D);
                gLastCmdRc = gPenRc91; gLastCmdAck = gPenAck91;
                __atomic_store_n(&gTouchOpMode, 2u, __ATOMIC_RELEASE);
                uint8_t z0 = 0u;
                (void)gtp_spi_write(gtp, gtp->info.touch_data_addr, &z0, 1u);
                printf("[JINGHU_STYLUS] mode=2 (Mode-A Coord+Stylus) 90=(%d/%02x) 91=(%d/%02x) a4=(%d/%02x)\n",
                       gPenRc90, gPenAck90, gPenRc91, gPenAck91, gPenRcA4, gPenAckA4);
            } else if (reqCmd == 4u) {
                uint8_t penOn = 0x01u;
                gPenRcA4 = gtp_send_cmd(gtp, kGtpCmdStylusStatus, &penOn, 1u, &gPenAckA4);
                gLastCmdRc = gPenRcA4; gLastCmdAck = gPenAckA4;
                printf("[JINGHU_STYLUS] re-sent a4=(%d/%02x)\n", gPenRcA4, gPenAckA4);
            } else if (reqCmd == 5u) {
                uint8_t fh[16] = {}, tb[26] = {};
                (void)gtp_spi_read(gtp, gtp->info.frame_data_addr, fh, sizeof(fh));
                (void)gtp_spi_read(gtp, gtp->info.touch_data_addr, tb, sizeof(tb));
                snprintf(gRawDumpStr, sizeof(gRawDumpStr),
                         "fh=%02x%02x%02x%02x%02x%02x%02x%02x|%02x%02x%02x%02x ta=%02x%02x%02x%02x%02x%02x%02x%02x|%02x%02x%02x%02x%02x%02x%02x%02x",
                         fh[0],fh[1],fh[2],fh[3],fh[4],fh[5],fh[6],fh[7],fh[8],fh[9],fh[10],fh[11],
                         tb[0],tb[1],tb[2],tb[3],tb[4],tb[5],tb[6],tb[7],tb[8],tb[9],tb[10],tb[11],tb[12],tb[13],tb[14],tb[15]);
                gLastCmdRc = 0; gLastCmdAck = 0x80u;
            } else if (reqCmd == 6u) {
                /* Force fresh baseline recalibration safely on SPI9 worker thread */
                gtp->thp.calibrated = 0u;
                gtp->thp.cal_frames = 0u;
                gtp->thp.cal_noise_max = 0;
                memset(gtp->thp.base_q4, 0, sizeof(gtp->thp.base_q4));
                memset(gtp->thp.slot_active, 0, sizeof(gtp->thp.slot_active));
                memset(gtp->thp.slot_still_frames, 0, sizeof(gtp->thp.slot_still_frames));
                if (prevActive) {
                    GTP_FRAME empty{};
                    publishContacts(&gHw, &empty);
                    prevActive = false;
                }
                loggedCal = false;
                gLastCmdRc = 0; gLastCmdAck = 0x80u;
                printf("[JINGHU_TOUCH] manual baseline recalibration triggered\n");
            } else if (reqCmd == 7u) {
                /* Boot 128: Live HID verification via native macOS Absolute Pointer Mouse (Report ID 4):
                 * emits Left-Down -> Drag -> Left-Up so CGEventTap sees genuine LeftMouseDown/Dragged/Up! */
                const uint32_t flTip = kStylusFlagInRange | kStylusFlagConfidence | kStylusFlagTip;
                publishStylus(flTip, 16000u, 16000u, 2048u, 0, 0);
                IOSleep(24);
                publishStylus(flTip, 17200u, 16800u, 2048u, 0, 0);
                IOSleep(24);
                publishStylus(kStylusFlagConfidence, 17200u, 16800u, 0u, 0, 0);
                gLastCmdRc = 0; gLastCmdAck = 0x80u;
                printf("[JINGHU_STYLUS] synthetic pen click+drag emitted via abs-mouse HID (hid=%u)\n", native_stylus_hid_reports);
            }
        }

        const uint32_t opMode = __atomic_load_n(&gTouchOpMode, __ATOMIC_ACQUIRE);
        if (opMode == 2u) {
            /* Mode-A: On-chip firmware 10-finger super-res + 26B Active Pen packet @ touch_data_addr */
            uint32_t pFlags = 0u;
            uint16_t pX = 0u, pY = 0u, pP = 0u;
            int8_t pTx = 0, pTy = 0;
            if (stylusEn != 0u && tryPollGoodixPenModeA(gtp, &gHw, &pFlags, &pX, &pY, &pP, &pTx, &pTy)) {
                const uint64_t bleAgeNs = touchNowNs() - __atomic_load_n(&gBlePressNs, __ATOMIC_ACQUIRE);
                if (bleAgeNs < 150000000ULL) {
                    uint32_t bp = __atomic_load_n(&gBlePressRaw, __ATOMIC_ACQUIRE);
                    if (bp > kGtpPenMaxPressure) bp = kGtpPenMaxPressure;
                    if (bp > 0u && pP == 0u) pP = static_cast<uint16_t>(bp);
                }
                const uint32_t bleKeys = __atomic_load_n(&gBleKeyFlags, __ATOMIC_ACQUIRE);
                if (bleKeys & kStylusFlagBarrel) pFlags |= kStylusFlagBarrel;
                if (bleKeys & kStylusFlagSecBarrel) pFlags |= kStylusFlagSecBarrel;
                lastPenX = pX; lastPenY = pY;
                prevStylusInRange = true;
                palmRejectTicks = 60u;
                publishStylus(pFlags, pX, pY, pP, pTx, pTy);
                if (prevActive) {
                    GTP_FRAME empty{};
                    publishContacts(&gHw, &empty);
                    prevActive = false;
                }
                IOSleep(4);
                continue;
            }
            GTP_FRAME cframe{};
            int cev = gtp_read_and_clear_event(gtp, &cframe);
            if (cev == 1) {
                __atomic_fetch_add(&jinghu_touch_frames, 1u, __ATOMIC_RELAXED);
                if (prevStylusInRange) {
                    prevStylusInRange = false;
                    publishStylus(kStylusFlagConfidence, lastPenX, lastPenY, 0u, 0, 0);
                }
                bool curActive = (cframe.touch_num > 0u);
                if (curActive || prevActive) {
                    publishContacts(&gHw, &cframe);
                }
                prevActive = curActive;
                IOSleep(curActive ? 4 : 8);
            } else {
                IOSleep(prevActive || prevStylusInRange ? 4 : 8);
            }
            continue;
        }

        GTP_FRAME frame;
        memset(&frame, 0, sizeof(frame));
        const uint64_t blePns = __atomic_load_n(&gBlePressNs, __ATOMIC_ACQUIRE);
        const uint64_t bleAge = (blePns != 0ULL) ? (touchNowNs() - blePns) : ~0ULL;
        const uint32_t blePressNow = __atomic_load_n(&gBlePressRaw, __ATOMIC_ACQUIRE);
        /* Boot 129: Only treat BLE pen as active when REAL non-zero tip pressure (>= 16) is fresh (<150ms)!
         * Focus Pen M80P streams raw=0 keepalives for 29s after lift — never freeze baseline or touch on raw=0! */
        const bool blePenActive = (__atomic_load_n(&gBleConnected, __ATOMIC_ACQUIRE) != 0u) &&
                                  (blePressNow >= 16u) && (bleAge < 150000000ULL);
        gtp->thp.ble_pen_active = (blePenActive || prevStylusInRange || palmRejectTicks > 0u) ? 1u : 0u;
        const bool fastPath = prevActive || prevStylusInRange || blePenActive ||
                              (gtp->thp.cand_active != 0u) || !gtp->thp.calibrated;
        const int wmode = fastPath ? (gtp->thp.use_full_frame ? 1 : 2) : 0;
        int ev = gtp_thp_read_and_process(gtp, &frame, wmode);
        if (ev == 1) {
            const bool anyActivity = (frame.touch_num > 0u) || prevStylusInRange || blePenActive || (palmRejectTicks > 0u);
            updateSelfCapFromFrame(gtp, anyActivity);
        }
        if (!loggedCal && gtp->thp.calibrated) {
            loggedCal = true;
            jinghu_touch_stage = 6u;
            printf("[JINGHU_TOUCH] calibrated avg=%d min=%d max=%d noise=%d\n",
                   gtp->thp.base_avg, gtp->thp.base_min, gtp->thp.base_max, gtp->thp.cal_noise_max);
        }

        /* Active Stylus check (muted while pen is seated/charging on magnetic dock):
         *   1. Mode-B THP TLV 0x5A (checked on BOTH ev==1 mutual+stylus AND ev==2 stylus-only frames!)
         *   2. Mode-A 26B on-chip pen packet
         *   3. Hybrid BLE-Pressure + Goodix Capacitive Pen Tip fallback (strictly above noise floor!) */
        bool penFound = false;
        if (stylusEn != 0u && gtp->thp.calibrated && !dockPresent && !dockTx) {
            uint32_t pFlags = 0u;
            uint16_t pX = 0u, pY = 0u, pP = 0u;
            int8_t pTx = 0, pTy = 0;
            if ((ev == 1 || ev == 2) && tryDecodeGoodixPenModeB(gtp, &gHw, &pFlags, &pX, &pY, &pP, &pTx, &pTy)) {
                penFound = true;
            } else if ((ev == 1 || ev == 2 || prevStylusInRange) &&
                       tryPollGoodixPenModeA(gtp, &gHw, &pFlags, &pX, &pY, &pP, &pTx, &pTy)) {
                penFound = true;
            } else if (ev == 1 && gSeen5a == 0u &&
                       tryDecodeBleFusedPenTip(gtp, &gHw, lastPenX, lastPenY, prevStylusInRange,
                                               &pFlags, &pX, &pY, &pP, &pTx, &pTy)) {
                penFound = true;
            }
            if (penFound) {
                lastPenX = pX; lastPenY = pY;
                prevStylusInRange = true;
                gPen5aMissCnt = 0u;
                palmRejectTicks = 20u; /* ~80ms palm rejection while pen active; releases fast on lift */
                /* Boot 128/129/130/131: Route stylus through native macOS Absolute Pointer Mouse (Report ID 4) */
                publishStylus(pFlags, pX, pY, pP, pTx, pTy);
                if (prevActive) {
                    GTP_FRAME empty{};
                    publishContacts(&gHw, &empty);
                    prevActive = false;
                }
            } else if (prevStylusInRange) {
                /* Hold active stroke across up to 2 dropped/SNR-rejected frames (~8-12ms)
                 * so a single RF glitch never breaks a drawn line into dashes! */
                if ((ev < 1 && blePenActive) || (gSeen5a > 0u && gPen5aMissCnt < 2u)) {
                    if (gPen5aMissCnt < 255u) ++gPen5aMissCnt;
                    palmRejectTicks = 20u;
                } else {
                    prevStylusInRange = false;
                    gPen5aHavePos = false;
                    gPen5aEntValid = false;
                    gPen5aJumpPend = false;
                    gPen5aMissCnt = 0u;
                    palmRejectTicks = 8u; /* ~32ms clean post-lift guard so finger touch works immediately! */
                    publishStylus(kStylusFlagConfidence, lastPenX, lastPenY, 0u, 0, 0);
                }
            } else if (ev == 1) {
                /* Clear stale 1-frame entry candidate once a normal finger-only frame arrives */
                gPen5aEntValid = false;
            }
        } else if (prevStylusInRange) {
            prevStylusInRange = false;
            gBlePenHavePos = false;
            gPen5aHavePos = false;
            gPen5aEntValid = false;
            gPen5aJumpPend = false;
            gPen5aMissCnt = 0u;
            publishStylus(kStylusFlagConfidence, lastPenX, lastPenY, 0u, 0, 0);
        }
        if (palmRejectTicks > 0u) --palmRejectTicks;

        if (ev == 1) {
            __atomic_store_n(&jinghu_touch_frames, gtp->thp.good_frames, __ATOMIC_RELAXED);
            if (gtp->thp.stuck_release_cnt != lastStuckCnt) {
                lastStuckCnt = gtp->thp.stuck_release_cnt;
                printf("[JINGHU_TOUCH] stuck-ghost auto-rebaselined cnt=%u edge_rej=%u\n",
                       lastStuckCnt, gtp->thp.edge_reject_cnt);
            }
            if ((gtp->thp.good_frames & 63u) == 1u) {
                updateStylusDiag(gtp);
                snprintf(gTouchHealthStr, sizeof(gTouchHealthStr),
                         "frm=%u cnt=%u act=%u edge_rej=%u stuck=%u base=%d noise=%d bad=(%u,%u,%u,%u) fl=%u..%u(nm=%u) af=%u(%d/%02x) dtx=%u blepen=%u/%u(d%d,s%d)",
                         gtp->thp.good_frames, jinghu_touch_contacts,
                         static_cast<unsigned>(frame.touch_num),
                         gtp->thp.edge_reject_cnt, gtp->thp.stuck_release_cnt,
                         gtp->thp.base_avg, gtp->thp.cal_noise_max,
                         gtp->thp.bad_raw_cnt, gtp->thp.tear_cnt, gtp->thp.bad_csum_cnt, gtp->thp.line_burst_cnt,
                         static_cast<unsigned>(gtp->thp.min_hdr_flen),
                         static_cast<unsigned>(gtp->thp.max_hdr_flen),
                         gtp->thp.non_mutual_frames,
                         static_cast<unsigned>(gChargerModeSent), gPenRcAF, gPenAckAF,
                         static_cast<unsigned>(gtp->thp.dock_tx_active),
                         gBleFusedPenHits, gBleSelfCapHits, gBlePenMaxDiff, gBlePenMaxSelf);
            }
            bool curActive = (frame.touch_num > 0u) && (palmRejectTicks == 0u);
            if (curActive || prevActive) {
                idleLoops = 0u;
                publishContacts(&gHw, &frame);
                if (curActive && loggedTouches < 16u) {
                    ++loggedTouches;
                    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
                        if (frame.contact[s].down) {
                            printf("[JINGHU_TOUCH] #%u n=%u id=%u pk=%d sum=%d rc=(%u,%u) norm=(%u,%u) hid=%u\n",
                                   loggedTouches, frame.touch_num, s + 1u,
                                   gtp->thp.slot_peak[s], gtp->thp.slot_sum[s],
                                   gtp->thp.slot_pr[s], gtp->thp.slot_pc[s],
                                   frame.contact[s].x, frame.contact[s].y,
                                   native_touch_hid_reports);
                            break;
                        }
                    }
                }
            }
            prevActive = curActive;
            if (curActive || prevStylusInRange || blePenActive || gtp->thp.cand_active != 0u || !gtp->thp.calibrated) {
                idleLoops = 0u;
                IOSleep(2);
            } else {
                const bool dispBlank = (&jinghu_backlight_is_display_blank != nullptr) &&
                                       (jinghu_backlight_is_display_blank() != 0u);
                if (idleLoops < 1000u) idleLoops++;
                const uint32_t slp = dispBlank ? 80u
                                               : ((idleLoops < 180u) ? 4u : ((idleLoops < 400u) ? 12u : 24u));
                IOSleep(slp);
            }
        } else {
            if (ev == 2 && (gtp->thp.non_mutual_frames & 31u) == 1u) {
                updateStylusDiag(gtp);
                snprintf(gTouchHealthStr, sizeof(gTouchHealthStr),
                         "frm=%u cnt=%u act=%u edge_rej=%u stuck=%u base=%d noise=%d bad=(%u,%u,%u,%u) fl=%u..%u(nm=%u) af=%u(%d/%02x) dtx=%u blepen=%u/%u(d%d,s%d)",
                         gtp->thp.good_frames, jinghu_touch_contacts,
                         static_cast<unsigned>(frame.touch_num),
                         gtp->thp.edge_reject_cnt, gtp->thp.stuck_release_cnt,
                         gtp->thp.base_avg, gtp->thp.cal_noise_max,
                         gtp->thp.bad_raw_cnt, gtp->thp.tear_cnt, gtp->thp.bad_csum_cnt, gtp->thp.line_burst_cnt,
                         static_cast<unsigned>(gtp->thp.min_hdr_flen),
                         static_cast<unsigned>(gtp->thp.max_hdr_flen),
                         gtp->thp.non_mutual_frames,
                         static_cast<unsigned>(gChargerModeSent), gPenRcAF, gPenAckAF,
                         static_cast<unsigned>(gtp->thp.dock_tx_active),
                         gBleFusedPenHits, gBleSelfCapHits, gBlePenMaxDiff, gBlePenMaxSelf);
            }
            if (ev == 2 || fastPath || prevStylusInRange) {
                idleLoops = 0u;
                IOSleep(1);
            } else {
                const bool dispBlank = (&jinghu_backlight_is_display_blank != nullptr) &&
                                       (jinghu_backlight_is_display_blank() != 0u);
                if (idleLoops < 1000u) idleLoops++;
                const uint32_t slp = dispBlank ? 80u
                                               : ((idleLoops < 180u) ? 4u : ((idleLoops < 400u) ? 12u : 24u));
                IOSleep(slp);
            }
        }
    }
}

} // namespace

extern "C" void jinghu_stylus_ble_set_connected(uint32_t model, uint32_t connected)
{
    __atomic_store_n(&gBleModel, model, __ATOMIC_RELEASE);
    __atomic_store_n(&gBleConnected, connected, __ATOMIC_RELEASE);
    if (connected != 0u) {
        /* Re-sync Goodix 7997F stylus enable (0xA4 0x01 + 0x6D 0x01) on BLE pen connect */
        uint32_t zero = 0u;
        __atomic_compare_exchange_n(&gTouchPendingCmd, &zero, 4u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&gBlePressRaw, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gBleKeyFlags, 0u, __ATOMIC_RELEASE);
    }
}

extern "C" void jinghu_stylus_ble_ingest_pressure(const uint8_t *report, size_t len)
{
    if (!report || len < 3u || report[0] != 0x05u) return;
    /* Record raw wire bytes for telemetry so we verify M80P Report 0x05 layout on live silicon */
    const uint32_t copyLen = (len > 8u) ? 8u : static_cast<uint32_t>(len);
    for (uint32_t i = 0u; i < copyLen; ++i) gBleLastPressBytes[i] = report[i];
    gBleLastPressLen = static_cast<uint32_t>(len);

    uint16_t raw = static_cast<uint16_t>(report[1] | (static_cast<uint16_t>(report[2]) << 8));
    /* If bytes [1..2] are 0 on a longer >=5B report, also inspect bytes [3..4] */
    if (raw == 0u && len >= 5u) {
        uint16_t alt = static_cast<uint16_t>(report[3] | (static_cast<uint16_t>(report[4]) << 8));
        if (alt > 0u && alt <= kGtpPenMaxPressure) raw = alt;
    }
    if (raw > kGtpPenMaxPressure) raw = kGtpPenMaxPressure;
    if (raw > 0u) {
        __atomic_fetch_add(&gBlePressNzRx, 1u, __ATOMIC_RELAXED);
        if (raw > gBlePressMax) gBlePressMax = raw;
    }
    __atomic_store_n(&gBlePressRaw, raw, __ATOMIC_RELEASE);
    __atomic_store_n(&gBlePressNs, touchNowNs(), __ATOMIC_RELEASE);
    __atomic_fetch_add(&gBlePressRx, 1u, __ATOMIC_RELAXED);
}

extern "C" void jinghu_stylus_ble_ingest_keys(const uint8_t *report, size_t len)
{
    if (!report || len < 2u || report[0] != 0x02u) return;
    const uint8_t *usages = report + 1u;
    size_t count = len - 1u;
    if (len >= 4u && report[2] == 0x00u && report[1] < 0x4Bu) {
        usages = report + 3u;
        count = len - 3u;
    }
    uint32_t next = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const uint8_t code = usages[i];
        if (code == 0x4Eu)      next |= kStylusFlagBarrel;
        else if (code == 0x4Bu) next |= kStylusFlagSecBarrel;
    }
    __atomic_store_n(&gBleKeyFlags, next, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gBleKeyRx, 1u, __ATOMIC_RELAXED);
}

extern "C" void jinghu_stylus_ble_set_battery(uint32_t pct)
{
    __atomic_store_n(&gBleBattery, pct, __ATOMIC_RELEASE);
}

extern "C" int jinghu_touch_cmd_control(int set, int value)
{
    if (!set) {
        return static_cast<int>(__atomic_load_n(&gTouchOpMode, __ATOMIC_ACQUIRE));
    }
    __atomic_store_n(&gTouchPendingCmd, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

extern "C" size_t jinghu_stylus_format_status(char *out, size_t cap)
{
    if (!out || cap < 128u) return 0u;
    char btBuf[384] = {};
    if (&jinghu_bt_stylus_format_status != nullptr) {
        (void)jinghu_bt_stylus_format_status(btBuf, sizeof(btBuf));
    }
    int n = snprintf(out, cap,
        "touch : %s\n"
        "goodix: mode=%u stg=%u frm=%u rng=%u hid=%u 90=(%d/%02x) 91=(%d/%02x) a4=(%d/%02x) 6d=(%d/%02x) last_cmd=0x%x(%d/%02x)\n"
        "  diag: %s\n"
        "  raw : %s\n"
        "  dump: %s\n"
        "  ble : conn=%u model=%u bat=%u%% prx=%u(raw=%u,nz=%u,max=%u,len=%u:%02x%02x%02x%02x) krx=%u(fl=0x%x) st=%u\n"
        "  %s",
        gTouchHealthStr,
        __atomic_load_n(&gTouchOpMode, __ATOMIC_ACQUIRE),
        jinghu_stylus_stage, jinghu_stylus_frames, jinghu_stylus_in_range, native_stylus_hid_reports,
        gPenRc90, gPenAck90, gPenRc91, gPenAck91, gPenRcA4, gPenAckA4, gPenRc6D, gPenAck6D,
        gLastCmdVal, gLastCmdRc, gLastCmdAck,
        jinghu_stylus_diag_str,
        jinghu_stylus_raw_str,
        gRawDumpStr,
        __atomic_load_n(&gBleConnected, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBleModel, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBleBattery, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBlePressRx, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBlePressRaw, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBlePressNzRx, __ATOMIC_ACQUIRE),
        gBlePressMax, gBleLastPressLen,
        gBleLastPressBytes[0], gBleLastPressBytes[1], gBleLastPressBytes[2], gBleLastPressBytes[3],
        __atomic_load_n(&gBleKeyRx, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gBleKeyFlags, __ATOMIC_ACQUIRE),
        gBleStreamTipHits,
        btBuf);
    return (n > 0) ? static_cast<size_t>(n) : 0u;
}

extern "C" void native_touch_set_sink(void (*cb)(void *), void *ctx)
{
    __atomic_store_n(&gSinkCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gSinkFn, cb, __ATOMIC_RELEASE);
}

extern "C" void native_stylus_set_sink(void (*cb)(void *), void *ctx)
{
    __atomic_store_n(&gStylusSinkCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gStylusSinkFn, cb, __ATOMIC_RELEASE);
}

extern "C" void native_touch_probe(void)
{
    unsigned enabled = 0u;
    if (!PE_parse_boot_argn("touch", &enabled, sizeof(enabled)) || enabled == 0u || gStarted) {
        return;
    }
    gStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(jinghuTouchWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}
