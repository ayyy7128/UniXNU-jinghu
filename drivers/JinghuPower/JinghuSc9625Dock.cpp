// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuSc9625Dock.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * Safe Magnetic Dock Reverse Wireless TX Controller (Southchip SC9625 @ I2C4 0x60).
 *
 * Strictly Hall-interlocked:
 *   - NEVER energizes GPIO_230 (txon) / GPIO_213 (boost) unless hall-int3 (GPIO_058)
 *     or hall-int4 (GPIO_059) confirms a Focus Pen is physically seated on the dock.
 *   - Auto-triggers one bounded 8 s WAKE PULSE (auto-off 800 ms after MAC+EV15/EV14)
 *     when pen snaps onto the dock (disableable via boot-arg jinghu-dock-auto=0 or
 *     sysctl -w kern.jinghu_dock_tx=10).
 *   - Supports explicit bounded active charging (sysctl -w kern.jinghu_dock_tx=2)
 *     with 100 ms FOD / 55 C TDIE / 1500 mA / 10 V / detach / pen-full shutoff.
 */

#include "JinghuSc9625Core.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int printf(const char *fmt, ...);

extern volatile uint32_t jinghu_dock_mask;
extern volatile uint32_t jinghu_dock_present;
extern volatile uint32_t jinghu_sc9625_ok;
extern volatile uint32_t jinghu_sc9625_id;

volatile uint32_t jinghu_dock_tx_state  = 0u;
volatile uint32_t jinghu_dock_pen_soc   = 0xFFu;
volatile uint32_t jinghu_dock_auto_en   = 1u;

void   jinghu_dock_init(void);
void   jinghu_dock_on_hall_change(uint32_t aligned_attached, uint32_t ppe_err, uint32_t raw_mask);
int    jinghu_dock_control(int set, int value);
size_t jinghu_dock_format_status(char *out, size_t cap);
}

namespace {

constexpr uint32_t kI2cCon          = 0x00u;
constexpr uint32_t kI2cTar          = 0x04u;
constexpr uint32_t kI2cDataCmd      = 0x10u;
constexpr uint32_t kI2cSsHcnt       = 0x14u;
constexpr uint32_t kI2cSsLcnt       = 0x18u;
constexpr uint32_t kI2cIntrMask     = 0x30u;
constexpr uint32_t kI2cRawIntr      = 0x34u;
constexpr uint32_t kI2cClrIntr      = 0x40u;
constexpr uint32_t kI2cClrTxAbrt    = 0x54u;
constexpr uint32_t kI2cEnable       = 0x6Cu;
constexpr uint32_t kI2cStatus       = 0x70u;
constexpr uint32_t kI2cTxAbrtSrc    = 0x80u;
constexpr uint32_t kI2cEnableStat   = 0x9Cu;
constexpr uint32_t kI2cCompType     = 0xFCu;
constexpr uint32_t kI2cCompTypeVal  = 0x44570140u;

/* DW APB I2C4: Standard Mode (100 kHz, clock-frequency = 0x186a0 in live_fdt.dts) */
constexpr uint32_t kI2cConStdMst    = (1u << 0) | (1u << 1) | (1u << 5) | (1u << 6);
constexpr uint32_t kI2cSsHcnt100k   = 0x0190u;
constexpr uint32_t kI2cSsLcnt100k   = 0x0220u;
constexpr uint32_t kI2cCmdRead      = 0x100u;
constexpr uint32_t kI2cCmdStop      = 0x200u;
constexpr uint32_t kI2cCmdRestart   = 0x400u;
constexpr uint32_t kI2cStatTfnf     = 1u << 1;
constexpr uint32_t kI2cStatTfe      = 1u << 2;
constexpr uint32_t kI2cStatRfne     = 1u << 3;
constexpr uint32_t kI2cStatMstAct   = 1u << 5;
constexpr uint32_t kI2cIntrTxAbrt   = 1u << 6;
constexpr uint32_t kI2cTimeoutUs    = 25000u;

struct MmioWin {
    IOMemoryMap *map  = nullptr;
    uintptr_t    base = 0u;
};

struct JinghuDockRuntime {
    bool      inited        = false;
    bool      threadStarted = false;
    bool      gpio6Ok       = false;
    bool      gpio7Ok       = false;
    bool      i2c4Ready     = false;
    uint32_t  i2c4CompType  = 0u;
    uint32_t  lastTxAbrt    = 0u;
    uint32_t  reqMode       = SC9625_MODE_OFF;
    uint32_t  reqGen        = 0u;
    uint32_t  handledGen    = 0u;
    uint32_t  hallAligned   = 0u;
    uint32_t  hallPpeErr    = 0u;
    uint32_t  crgMaskSnap   = 0u;
    uint32_t  iom82Snap     = 0xFFFFFFFFu;
    uint32_t  iom83Snap     = 0xFFFFFFFFu;
    volatile uint32_t lock  = 0u;

    MmioWin   winCrg;
    MmioWin   winIom;
    MmioWin   winGpio;
    MmioWin   winI2c4;

    struct Sc9625Telemetry tel = {};
};

static JinghuDockRuntime gDock;

static inline void lockAcq()
{
    while (__atomic_exchange_n(&gDock.lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void lockRel()
{
    __atomic_store_n(&gDock.lock, 0u, __ATOMIC_RELEASE);
}

static inline uint32_t rd32(uintptr_t addr)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(addr);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(uintptr_t addr, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(addr) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t nowMs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static bool mapPage(MmioWin *win, uint64_t pa)
{
    if (win->base != 0u) return true;
    OSSharedPtr<IOMemoryDescriptor> desc(
        IOMemoryDescriptor::withPhysicalAddress(pa, 0x1000u, kIODirectionInOut), OSNoRetain);
    if (!desc) return false;
    IOMemoryMap *m = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (m == nullptr) return false;
    win->map = m;
    win->base = static_cast<uintptr_t>(m->getVirtualAddress());
    return true;
}

static uint32_t readCrgI2c4Bits()
{
    if (!mapPage(&gDock.winCrg, SC9625_PERI_CRG_PA)) return 0u;
    const uint32_t bit = 1u << SC9625_CRG_I2C4_BIT;
    uint32_t m = 0u;
    if ((rd32(gDock.winCrg.base + SC9625_CRG_CLKGT1_RO) & bit) != 0u) m |= 1u << 0;
    if ((rd32(gDock.winCrg.base + SC9625_CRG_CLKGT2_RO) & bit) != 0u) m |= 1u << 1;
    if ((rd32(gDock.winCrg.base + SC9625_CRG_RST1_RO)   & bit) != 0u) m |= 1u << 2;
    if ((rd32(gDock.winCrg.base + SC9625_CRG_RST2_RO)   & bit) != 0u) m |= 1u << 3;
    gDock.crgMaskSnap = m;
    return m;
}

static bool probeGpio67Ro()
{
    if (!mapPage(&gDock.winGpio, SC9625_PERI_GPIO_PA)) return false;
    uint32_t v6 = rd32(gDock.winGpio.base + SC9625_GPIO6_OFF + SC9625_GPIO_VER_ID_CODE);
    uint32_t v7 = rd32(gDock.winGpio.base + SC9625_GPIO7_OFF + SC9625_GPIO_VER_ID_CODE);
    gDock.gpio6Ok = (v6 == SC9625_GPIO_VER_215A || v6 == SC9625_GPIO_VER_214A);
    gDock.gpio7Ok = (v7 == SC9625_GPIO_VER_215A || v7 == SC9625_GPIO_VER_214A);
    return gDock.gpio6Ok && gDock.gpio7Ok;
}

static int gpioSetOutput(uint32_t bankOff, uint32_t bit, bool high)
{
    if (gDock.winGpio.base == 0u || bit >= 32u) return -19;
    uintptr_t b = gDock.winGpio.base + bankOff;
    uint32_t sub = bit & 15u;
    uint32_t drOff = (bit < 16u) ? SC9625_GPIO_SWPORTA_DR0 : SC9625_GPIO_SWPORTA_DR1;
    uint32_t drVal = (1u << (sub + 16u)) | (high ? (1u << sub) : 0u);
    wr32(b + drOff, drVal);
    uint32_t ddr = rd32(b + SC9625_GPIO_SWPORTA_DDR);
    ddr |= (1u << bit);
    wr32(b + SC9625_GPIO_SWPORTA_DDR, ddr);
    return 0;
}

static bool prepareI2c4Hw()
{
    if (!probeGpio67Ro()) {
        printf("[JINGHU_SC9625] FAIL: dw_gpio6/7 VER_ID mismatch (g6=%u g7=%u)\n",
               gDock.gpio6Ok ? 1u : 0u, gDock.gpio7Ok ? 1u : 0u);
        return false;
    }
    if (!mapPage(&gDock.winIom, SC9625_PERI_IOM_PA)) return false;
    uint32_t r82 = rd32(gDock.winIom.base + SC9625_IOM_GPIO082_OFF);
    uint32_t r83 = rd32(gDock.winIom.base + SC9625_IOM_GPIO083_OFF);
    wr32(gDock.winIom.base + SC9625_IOM_GPIO082_OFF, (r82 & ~SC9625_IOM_MUX_MASK) | SC9625_IOM_MUX_I2C4);
    wr32(gDock.winIom.base + SC9625_IOM_GPIO083_OFF, (r83 & ~SC9625_IOM_MUX_MASK) | SC9625_IOM_MUX_I2C4);
    gDock.iom82Snap = rd32(gDock.winIom.base + SC9625_IOM_GPIO082_OFF) & SC9625_IOM_MUX_MASK;
    gDock.iom83Snap = rd32(gDock.winIom.base + SC9625_IOM_GPIO083_OFF) & SC9625_IOM_MUX_MASK;

    if (!mapPage(&gDock.winCrg, SC9625_PERI_CRG_PA)) return false;
    const uint32_t bit = 1u << SC9625_CRG_I2C4_BIT;
    wr32(gDock.winCrg.base + SC9625_CRG_CLKGT1_W1S, bit);
    wr32(gDock.winCrg.base + SC9625_CRG_CLKGT2_W1S, bit);
    wr32(gDock.winCrg.base + SC9625_CRG_RST1_W1S,   bit);
    wr32(gDock.winCrg.base + SC9625_CRG_RST2_W1S,   bit);
    IODelay(15u);
    uint32_t m = readCrgI2c4Bits();
    if (m != 0xFu) {
        printf("[JINGHU_SC9625] FAIL: PERI_CRG I2C4 bits=0x%x (want 0xf)\n", m);
        return false;
    }

    if (!mapPage(&gDock.winI2c4, SC9625_DW_I2C4_PA)) return false;
    uint32_t ct = rd32(gDock.winI2c4.base + kI2cCompType);
    gDock.i2c4CompType = ct;
    if (ct != kI2cCompTypeVal) {
        printf("[JINGHU_SC9625] FAIL: dw_i2c4 COMP_TYPE=0x%08x\n", ct);
        return false;
    }
    gDock.i2c4Ready = true;
    return true;
}

static bool i2c4SetEnable(bool en)
{
    uintptr_t b = gDock.winI2c4.base;
    wr32(b + kI2cEnable, en ? 1u : 0u);
    for (uint32_t i = 0u; i < 200u; ++i) {
        if ((rd32(b + kI2cEnableStat) & 1u) == (en ? 1u : 0u)) return true;
        IODelay(10u);
    }
    return false;
}

static bool i2c4ConfigureTarget()
{
    if (!gDock.i2c4Ready || gDock.winI2c4.base == 0u) return false;
    uintptr_t b = gDock.winI2c4.base;
    if (!i2c4SetEnable(false)) return false;
    wr32(b + kI2cIntrMask, 0u);
    (void)rd32(b + kI2cClrIntr);
    wr32(b + kI2cCon, kI2cConStdMst);
    wr32(b + kI2cSsHcnt, kI2cSsHcnt100k);
    wr32(b + kI2cSsLcnt, kI2cSsLcnt100k);
    wr32(b + kI2cTar, SC9625_I2C_ADDR);
    return i2c4SetEnable(true);
}

static bool i2c4WaitTxSpace(uintptr_t b)
{
    for (uint32_t waited = 0u; waited < kI2cTimeoutUs; waited += 10u) {
        if ((rd32(b + kI2cRawIntr) & kI2cIntrTxAbrt) != 0u) {
            gDock.lastTxAbrt = rd32(b + kI2cTxAbrtSrc);
            (void)rd32(b + kI2cClrTxAbrt);
            return false;
        }
        if ((rd32(b + kI2cStatus) & kI2cStatTfnf) != 0u) return true;
        IODelay(10u);
    }
    return false;
}

static bool i2c4WaitIdle(uintptr_t b)
{
    for (uint32_t waited = 0u; waited < kI2cTimeoutUs; waited += 10u) {
        if ((rd32(b + kI2cRawIntr) & kI2cIntrTxAbrt) != 0u) {
            gDock.lastTxAbrt = rd32(b + kI2cTxAbrtSrc);
            (void)rd32(b + kI2cClrTxAbrt);
            return false;
        }
        uint32_t st = rd32(b + kI2cStatus);
        if ((st & kI2cStatTfe) != 0u && (st & kI2cStatMstAct) == 0u) return true;
        IODelay(10u);
    }
    return false;
}

static int hwI2cRead(void *ctx, uint16_t aligned_reg, uint8_t *buf, uint8_t len)
{
    (void)ctx;
    if (buf == nullptr || len == 0u || !i2c4ConfigureTarget()) return -5;
    uintptr_t b = gDock.winI2c4.base;
    if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
    wr32(b + kI2cDataCmd, static_cast<uint32_t>((aligned_reg >> 8) & 0xFFu));
    if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
    wr32(b + kI2cDataCmd, static_cast<uint32_t>(aligned_reg & 0xFFu));

    uint8_t rx = 0u;
    for (uint8_t i = 0u; i < len; ++i) {
        if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
        uint32_t cmd = kI2cCmdRead;
        if (i == 0u) cmd |= kI2cCmdRestart;
        if (i + 1u == len) cmd |= kI2cCmdStop;
        wr32(b + kI2cDataCmd, cmd);
        while (rx < len && (rd32(b + kI2cStatus) & kI2cStatRfne) != 0u) {
            buf[rx++] = static_cast<uint8_t>(rd32(b + kI2cDataCmd) & 0xFFu);
        }
    }
    for (uint32_t waited = 0u; rx < len && waited < kI2cTimeoutUs; waited += 10u) {
        if ((rd32(b + kI2cRawIntr) & kI2cIntrTxAbrt) != 0u) {
            gDock.lastTxAbrt = rd32(b + kI2cTxAbrtSrc);
            (void)rd32(b + kI2cClrTxAbrt);
            (void)i2c4SetEnable(false);
            return -5;
        }
        while (rx < len && (rd32(b + kI2cStatus) & kI2cStatRfne) != 0u) {
            buf[rx++] = static_cast<uint8_t>(rd32(b + kI2cDataCmd) & 0xFFu);
        }
        if (rx < len) IODelay(10u);
    }
    bool idle = i2c4WaitIdle(b);
    (void)i2c4SetEnable(false);
    return (rx == len && idle) ? 0 : -5;
}

static int hwI2cWrite(void *ctx, uint16_t aligned_reg, const uint8_t *buf, uint8_t len)
{
    (void)ctx;
    if (buf == nullptr || len == 0u || !i2c4ConfigureTarget()) return -5;
    uintptr_t b = gDock.winI2c4.base;
    if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
    wr32(b + kI2cDataCmd, static_cast<uint32_t>((aligned_reg >> 8) & 0xFFu));
    if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
    wr32(b + kI2cDataCmd, static_cast<uint32_t>(aligned_reg & 0xFFu));

    for (uint8_t i = 0u; i < len; ++i) {
        if (!i2c4WaitTxSpace(b)) { (void)i2c4SetEnable(false); return -5; }
        uint32_t cmd = static_cast<uint32_t>(buf[i]);
        if (i + 1u == len) cmd |= kI2cCmdStop;
        wr32(b + kI2cDataCmd, cmd);
    }
    bool idle = i2c4WaitIdle(b);
    (void)i2c4SetEnable(false);
    return idle ? 0 : -5;
}

static int hwSetTxon(void *ctx, uint8_t high)
{
    (void)ctx;
    if (!gDock.gpio7Ok) return -19;
    return gpioSetOutput(SC9625_GPIO7_OFF, SC9625_TXON_GPIO_BIT, high != 0u);
}

static int hwSetBoost(void *ctx, uint8_t high)
{
    (void)ctx;
    if (!gDock.gpio6Ok) return -19;
    return gpioSetOutput(SC9625_GPIO6_OFF, SC9625_BOOST_GPIO_BIT, high != 0u);
}

static void hwDelayMs(void *ctx, uint32_t ms)
{
    (void)ctx;
    IOSleep(ms);
}

static const struct Sc9625Ops kHwOps = {
    hwI2cRead, hwI2cWrite, hwSetTxon, hwSetBoost, hwDelayMs, nullptr
};

static void publishTelemetry(const struct Sc9625Telemetry &t)
{
    __atomic_store_n(&jinghu_dock_tx_state, t.state, __ATOMIC_RELEASE);
    if (t.i2c_ok != 0u) {
        __atomic_store_n(&jinghu_sc9625_ok, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&jinghu_sc9625_id, t.fw_ver & 0xFFu, __ATOMIC_RELEASE);
    }
    if (t.pen_soc <= 100u) {
        __atomic_store_n(&jinghu_dock_pen_soc, t.pen_soc, __ATOMIC_RELEASE);
    }
}

static void dockWorkerThread(void *arg, wait_result_t wr)
{
    (void)arg; (void)wr;
    struct Sc9625Telemetry localTel;
    lockAcq();
    localTel = gDock.tel;
    lockRel();

    for (;;) {
        uint32_t wantMode = SC9625_MODE_OFF;
        uint32_t wantGen = 0u;
        uint32_t aligned = 0u;
        bool newReq = false;

        lockAcq();
        wantMode = gDock.reqMode;
        wantGen = gDock.reqGen;
        aligned = gDock.hallAligned;
        if (wantGen != gDock.handledGen) {
            gDock.handledGen = wantGen;
            newReq = true;
        }
        lockRel();

        if (newReq) {
            if (wantMode == SC9625_MODE_OFF) {
                sc9625_power_down(&kHwOps, &localTel, SC9625_ST_IDLE,
                                  aligned ? SC9625_FLT_USER_OFF : SC9625_FLT_DETACHED);
                printf("[JINGHU_SC9625] TX OFF (aligned=%u)\n", aligned);
            } else if (aligned == 0u) {
                sc9625_power_down(&kHwOps, &localTel, SC9625_ST_IDLE, SC9625_FLT_NO_PEN_HALL);
                printf("[JINGHU_SC9625] REFUSED TX mode=%u: no aligned pen on Hall dock\n", wantMode);
            } else {
                if (!prepareI2c4Hw()) {
                    sc9625_power_down(&kHwOps, &localTel, SC9625_ST_FAULT, SC9625_FLT_BUS_UNREADY);
                } else {
                    int rc = sc9625_power_up_tx(&kHwOps, &localTel, wantMode, nowMs());
                    printf("[JINGHU_SC9625] TX UP mode=%u rc=%d fw=0x%08x st=%u flt=%u abrt=0x%x\n",
                           wantMode, rc, localTel.fw_ver, localTel.state, localTel.fault, gDock.lastTxAbrt);
                }
            }
            lockAcq();
            gDock.tel = localTel;
            lockRel();
            publishTelemetry(localTel);
            /* Let SC9625 M0 settle after TX_CMD_ENABLE before first poll */
            IOSleep(SC9625_POLL_INTERVAL_MS);
            continue;
        }

        if (localTel.state == SC9625_ST_TX_PULSE || localTel.state == SC9625_ST_TX_ACTIVE) {
            uint32_t prevState = localTel.state;
            lockAcq();
            aligned = gDock.hallAligned;
            lockRel();
            (void)sc9625_poll_step(&kHwOps, &localTel, nowMs(), aligned);
            lockAcq();
            gDock.tel = localTel;
            lockRel();
            publishTelemetry(localTel);
            if (localTel.state != prevState) {
                printf("[JINGHU_SC9625] TX END st=%u flt=%u vout=%umV iout=%umA tdie=%u.%uC soc=%u full=%u mac_ok=%u seen=0x%08x\n",
                       localTel.state, localTel.fault, localTel.vout_mv, localTel.iout_ma,
                       localTel.tdie_dc / 10u, localTel.tdie_dc % 10u,
                       localTel.pen_soc, localTel.pen_full, localTel.pen_mac_valid, localTel.irq_seen_mask);
            }
            IOSleep(SC9625_POLL_INTERVAL_MS);
        } else {
            IOSleep(100u);
        }
    }
}

static int submitModeLocked(uint32_t mode)
{
    gDock.reqMode = mode;
    gDock.reqGen++;
    bool needSpawn = false;
    if (mode != SC9625_MODE_OFF && !gDock.threadStarted) {
        gDock.threadStarted = true;
        needSpawn = true;
    }
    lockRel();

    if (needSpawn) {
        thread_t th = nullptr;
        kern_return_t kr = kernel_thread_start(dockWorkerThread, nullptr, &th);
        if (kr == KERN_SUCCESS && th != nullptr) {
            thread_deallocate(th);
        } else {
            lockAcq();
            gDock.threadStarted = false;
            gDock.tel.state = SC9625_ST_FAULT;
            gDock.tel.fault = SC9625_FLT_BUS_UNREADY;
            lockRel();
            return -12;
        }
    }
    return 0;
}

} // namespace

extern "C" void jinghu_dock_init(void)
{
    lockAcq();
    if (gDock.inited) {
        lockRel();
        return;
    }
    sc9625_state_init(&gDock.tel);
    gDock.inited = true;
    lockRel();

    uint32_t autoEn = 1u;
    (void)PE_parse_boot_argn("jinghu-dock-auto", &autoEn, sizeof(autoEn));
    __atomic_store_n(&jinghu_dock_auto_en, autoEn ? 1u : 0u, __ATOMIC_RELEASE);

    /* Ensure GPIO_213 (boost) and GPIO_230 (txon) are strictly OFF at boot */
    if (probeGpio67Ro()) {
        (void)gpioSetOutput(SC9625_GPIO6_OFF, SC9625_BOOST_GPIO_BIT, false);
        (void)gpioSetOutput(SC9625_GPIO7_OFF, SC9625_TXON_GPIO_BIT, false);
    }
    printf("[JINGHU_SC9625] init OK (addr=0x60 auto_pulse=%u g6=%u g7=%u, boost/txon forced OFF)\n",
           jinghu_dock_auto_en, gDock.gpio6Ok ? 1u : 0u, gDock.gpio7Ok ? 1u : 0u);
}

extern "C" void jinghu_dock_on_hall_change(uint32_t aligned_attached, uint32_t ppe_err, uint32_t raw_mask)
{
    if (!gDock.inited) jinghu_dock_init();

    lockAcq();
    uint32_t prevAligned = gDock.hallAligned;
    gDock.hallAligned = aligned_attached ? 1u : 0u;
    gDock.hallPpeErr  = ppe_err ? 1u : 0u;
    bool txActive = (gDock.tel.state == SC9625_ST_TX_PULSE || gDock.tel.state == SC9625_ST_TX_ACTIVE);

    if (aligned_attached == 0u) {
        if (txActive || gDock.reqMode != SC9625_MODE_OFF) {
            (void)submitModeLocked(SC9625_MODE_OFF);
            return;
        }
        lockRel();
        return;
    }

    /* Fresh aligned attach edge (0 -> 1): fire 1 bounded 8 s wake pulse if auto-enabled */
    if (prevAligned == 0u && aligned_attached != 0u &&
        __atomic_load_n(&jinghu_dock_auto_en, __ATOMIC_ACQUIRE) != 0u &&
        !txActive) {
        printf("[JINGHU_SC9625] Hall aligned attach (mask=0x%02x) -> auto 8s wake pulse\n", raw_mask);
        (void)submitModeLocked(SC9625_MODE_PULSE);
        return;
    }
    lockRel();
}

extern "C" int jinghu_dock_control(int set, int value)
{
    if (!gDock.inited) jinghu_dock_init();
    if (!set) {
        lockAcq();
        int cur = static_cast<int>(gDock.reqMode);
        lockRel();
        return cur;
    }

    if (value == 10) {
        __atomic_store_n(&jinghu_dock_auto_en, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    if (value == 11) {
        __atomic_store_n(&jinghu_dock_auto_en, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    if (value < 0 || value > static_cast<int>(SC9625_MODE_ACTIVE)) {
        return -22;
    }

    lockAcq();
    if (value != 0 && gDock.hallAligned == 0u) {
        gDock.tel.fault = SC9625_FLT_NO_PEN_HALL;
        lockRel();
        printf("[JINGHU_SC9625] sysctl mode=%d rejected: no aligned pen on Hall dock\n", value);
        return -13; /* EACCES: hardware Hall safety interlock */
    }
    return submitModeLocked(static_cast<uint32_t>(value));
}

extern "C" size_t jinghu_dock_format_status(char *out, size_t cap)
{
    if (out == nullptr || cap == 0u) return 0u;
    if (!gDock.inited) jinghu_dock_init();

    uint32_t g213_ext = 9u, g230_ext = 9u;
    if (probeGpio67Ro()) {
        g213_ext = (rd32(gDock.winGpio.base + SC9625_GPIO6_OFF + SC9625_GPIO_EXT_PORTA) >> SC9625_BOOST_GPIO_BIT) & 1u;
        g230_ext = (rd32(gDock.winGpio.base + SC9625_GPIO7_OFF + SC9625_GPIO_EXT_PORTA) >> SC9625_TXON_GPIO_BIT) & 1u;
    }

    struct Sc9625Telemetry t;
    uint32_t ct = 0u, abrt = 0u, aligned = 0u, ppe = 0u, reqm = 0u;
    lockAcq();
    t = gDock.tel;
    ct = gDock.i2c4CompType;
    abrt = gDock.lastTxAbrt;
    aligned = gDock.hallAligned;
    ppe = gDock.hallPpeErr;
    reqm = gDock.reqMode;
    lockRel();

    char macStr[24];
    if (t.pen_mac_valid != 0u) {
        snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 t.pen_mac[0], t.pen_mac[1], t.pen_mac[2],
                 t.pen_mac[3], t.pen_mac[4], t.pen_mac[5]);
    } else {
        snprintf(macStr, sizeof(macStr), "none");
    }

    uint32_t ev_det = (t.irq_seen_mask & SC9625_IRQ_EV12_DET_RX) ? 1u : 0u;
    uint32_t ev_cfg = (t.irq_seen_mask & SC9625_IRQ_EV13_TX_CONFIG) ? 1u : 0u;
    uint32_t ev_chs = (t.irq_seen_mask & SC9625_IRQ_EV14_CHS_UPDATE) ? 1u : 0u;
    uint32_t ev_ble = (t.irq_seen_mask & SC9625_IRQ_EV15_BLE_CONNECT) ? 1u : 0u;
    uint32_t ev_fod = (t.irq_seen_mask & SC9625_IRQ_EV9_FOD) ? 1u : 0u;

    int n = snprintf(out, cap,
        "sc9625.dock: st=%u flt=%u mode=%u auto=%u hall(aligned=%u,ppe=%u,mask=0x%02x)\n"
        "  pwr: txon230=(sw=%u,ext=%u) boost213=(sw=%u,ext=%u) tx_en=%u i2c_ok=%u fw=0x%08x ct=0x%08x abrt=0x%x\n"
        "  tel: vout=%umV iout=%umA tdie=%u.%uC irq=0x%08x seen=0x%08x hs(det=%u,cfg=%u,chs=%u,ble=%u,fod=%u) polls=%u pulses=%u/%u\n"
        "  pen: mac=%s soc=%u full=%u\n",
        t.state, t.fault, reqm, __atomic_load_n(&jinghu_dock_auto_en, __ATOMIC_ACQUIRE),
        aligned, ppe, jinghu_dock_mask,
        t.txon_level, g230_ext, t.boost_level, g213_ext, t.tx_cmd_enabled, t.i2c_ok, t.fw_ver, ct, abrt,
        t.vout_mv, t.iout_ma, t.tdie_dc / 10u, t.tdie_dc % 10u,
        t.irq_last, t.irq_seen_mask, ev_det, ev_cfg, ev_chs, ev_ble, ev_fod,
        t.poll_count, t.pulses_completed, t.pulses_started,
        macStr, t.pen_soc, t.pen_full);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}
