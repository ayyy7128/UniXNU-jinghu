// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuSleep.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * macOS 27.3 True Platform Sleep & Wake Engine (ArmCpu platform-sleep=1).
 *
 * Connects XNU's IOPMrootDomain sleep/wake lifecycle and ArmCpu's PSCI CPU_OFF +
 * GIC wake wait (armcpu_sleep_register) to XRING O1 hardware wake sources:
 *   - GPIO0 (0xE000C000, GIC SPI 0x97 = INTID 183): Hall Flip Cover (GPIO_010)
 *     and Side Fingerprint Power-Key Touch IRQ (GPIO_005).
 *   - SPMI Ch1 PMIC (0xE0001000, GIC SPI 0x204 = INTID 548): Power Button (0x0E04).
 *   - Periodic board tick (2 s) during sleep checks live Power Key / Hall Lid state
 *     and keeps sleep safe even if PMIC SPMI IRQ is not latched in GICD.
 *   - Cleanly quiesces/resumes OLED backlight, AWDL, and reports live stats via
 *     sysctl kern.jinghu_sleep_status.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "ArmCpuSleep.h"

extern "C" {
int printf(const char *fmt, ...);
void kprintf(const char *fmt, ...);
int snprintf(char *buf, size_t size, const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal) __attribute__((weak_import));
void jinghu_backlight_set_lid_blank(uint32_t blank) __attribute__((weak_import));
void sheng_wifi_awdl_sleep_quiesce(void) __attribute__((weak_import));
void sheng_wifi_awdl_radio_power(int on) __attribute__((weak_import));
int armcpu_sleep_register(const struct armcpu_sleep_board *board) __attribute__((weak_import));
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
extern volatile uint32_t jinghu_hall_lid_raw __attribute__((weak_import));
extern volatile uint32_t jinghu_hall_lid_closed __attribute__((weak_import));
extern volatile uint32_t sheng_system_sleeping;
void sheng_sleep_probe(void);
}

namespace {

constexpr uint64_t kGpio0Pa        = 0xE000C000ULL;
constexpr uint64_t kGicdPa         = 0xEBC00000ULL;
constexpr uint64_t kSpmiPa         = 0xE0001000ULL;
constexpr uint32_t kSpmiCh1Data0   = 0x01A0u;
constexpr uint32_t kSpmiCh1Cmd     = 0x01B0u;
constexpr uint32_t kSpiGpio0       = 32u + 0x97u;  /* 183: GPIO0 bank (Hall lid GPIO_010 + FP GPIO_005) */
constexpr uint32_t kSpiSpmi        = 32u + 0x204u; /* 548: SPMI PMIC (Power key 0x0E04) */

/* DW APB GPIO0 register offsets (verified against live_fdt.dts & JinghuButtons.cpp) */
constexpr uint32_t kGpioIntEn      = 0x30u;
constexpr uint32_t kGpioIntMask    = 0x34u;
constexpr uint32_t kGpioIntType    = 0x38u;
constexpr uint32_t kGpioIntPol     = 0x3Cu;
constexpr uint32_t kGpioIntStatus  = 0x40u;
constexpr uint32_t kGpioPortAEoi   = 0x4Cu;
constexpr uint32_t kGpioExtPortA   = 0x50u;
constexpr uint32_t kGpioBothEdge   = 0x68u;
constexpr uint32_t kLidBit         = (1u << 10); /* GPIO_010 active-low Hall lid */
constexpr uint32_t kFpBit          = (1u << 5);  /* GPIO_005 FP touch IRQ */
constexpr uint16_t kPmicPctrlSt3   = 0x0E04u;    /* bit 4 = 0 when power key pressed */

constexpr uint32_t kWakeSpis[2] = { kSpiGpio0, kSpiSpmi };

enum JinghuWakeSrc : uint32_t {
    WakeNone  = 0u,
    WakePower = 1u,
    WakeLid   = 2u,
    WakeFp    = 3u,
    WakeTimer = 4u,
};

static volatile uint8_t *gGpio0Va  = nullptr;
static volatile uint8_t *gGicdVa   = nullptr;
static volatile uint8_t *gSpmiVa   = nullptr;
static volatile uint8_t *gRamoopsVa = nullptr;
static uint32_t gSpiAttachRd       = 0u;
static uint32_t gGpio0IrqCnt       = 0u;
static bool gRegistered            = false;
static bool gStarted              = false;
static uint32_t gSavedIntEn       = 0u;
static uint32_t gSavedIntMask     = 0u;
static uint32_t gSavedIntType     = 0u;
static uint32_t gSavedBothEdge    = 0u;
static uint32_t gLidClosedAtSleep = 0u;
static volatile uint32_t gWakeSrc = WakeNone;
static volatile uint32_t gWillSleepCnt = 0u;
static volatile uint32_t gHasWokenCnt  = 0u;
static volatile uint32_t gPowerWakeCnt = 0u;
static volatile uint32_t gLidWakeCnt   = 0u;
static volatile uint32_t gFpWakeCnt    = 0u;
static volatile uint32_t gTimerWakeCnt = 0u;
static volatile uint32_t gArmedGicd    = 0u;
static volatile uint32_t gTestWakeAfterS = 0u;
static volatile uint32_t gSleepTickCount = 0u;

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off)
{
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t ticksToMs(uint64_t ticks)
{
    uint64_t hz = 24000000ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? (ticks / (hz / 1000ULL)) : 0ULL;
}

/* Strictly lock-free SPMI Ch1 read for sleep context (all other CPUs OFF, DAIF masked).
 * NEVER call IOLockLock / jinghu_spmi_ch1_read8 while interrupts are disabled! */
static bool isPowerKeyPressedLockFree()
{
    if (!gSpmiVa) return false;
    const uint32_t cmd = 0x80000000u | (15u << 24) | (static_cast<uint32_t>(kPmicPctrlSt3) << 8) | 0x38u;
    wr32(gSpmiVa, kSpmiCh1Cmd, cmd);
    for (unsigned i = 0u; i < 2000u; ++i) {
        uint32_t st = rd32(gSpmiVa, kSpmiCh1Cmd) & ((1u << 29) | (1u << 30));
        if (st == 0u) {
            for (volatile unsigned d = 0u; d < 64u; ++d) { __asm__ volatile("yield"); }
            continue;
        }
        if (st == (1u << 29)) {
            uint32_t st2 = rd32(gSpmiVa, kSpmiCh1Cmd) & ((1u << 29) | (1u << 30));
            if (st2 == (1u << 30)) return false;
            if (st2 != 0u) continue;
            uint8_t raw = static_cast<uint8_t>(rd32(gSpmiVa, kSpmiCh1Data0) & 0xFFu);
            /* Verified against O1PmicKeyDxe / JinghuButtons.cpp: bit 5 (0x20) = Power Key (active-low) */
            return (raw & 0x20u) == 0u;
        }
        if (st == (1u << 30)) (void)rd32(gSpmiVa, kSpmiCh1Cmd);
        return false;
    }
    return false;
}

static bool isLidOpenNow()
{
    if (!gGpio0Va) return false;
    return (rd32(gGpio0Va, kGpioExtPortA) & kLidBit) != 0u;
}

static void gpio0WakeIsr(void *)
{
    gGpio0IrqCnt = gGpio0IrqCnt + 1u;
    if (gGpio0Va) {
        const uint32_t st = rd32(gGpio0Va, kGpioIntStatus);
        if (st) {
            /* Mask any unexpected awake level-triggered bit to make an IRQ storm impossible */
            const uint32_t m = rd32(gGpio0Va, kGpioIntMask);
            wr32(gGpio0Va, kGpioIntMask, m | st);
            wr32(gGpio0Va, kGpioPortAEoi, st);
        }
    }
}

static void armGpio0WakeIrqs()
{
    if (!gGpio0Va) return;
    gSavedIntEn    = rd32(gGpio0Va, kGpioIntEn);
    gSavedIntMask  = rd32(gGpio0Va, kGpioIntMask);
    gSavedIntType  = rd32(gGpio0Va, kGpioIntType);
    gSavedBothEdge = rd32(gGpio0Va, kGpioBothEdge);

    /* Mask ALL other GPIO0 pins while asleep; enable edge-triggered Hall lid (GPIO_010, both edges)
     * and side Touch ID / Power-button finger IRQ (GPIO_005, rising edge, idle-low verified) */
    const uint32_t wakeBits = kLidBit | kFpBit;
    wr32(gGpio0Va, kGpioIntMask, ~wakeBits);
    wr32(gGpio0Va, kGpioIntType, wakeBits);
    wr32(gGpio0Va, kGpioIntPol, (rd32(gGpio0Va, kGpioIntPol) | kFpBit));
    wr32(gGpio0Va, kGpioBothEdge, kLidBit);
    wr32(gGpio0Va, kGpioPortAEoi, 0xFFFFFFFFu);
    wr32(gGpio0Va, kGpioIntEn, wakeBits);
}

static void restoreGpio0Irqs()
{
    if (!gGpio0Va) return;
    wr32(gGpio0Va, kGpioIntEn, gSavedIntEn);
    wr32(gGpio0Va, kGpioIntMask, gSavedIntMask);
    wr32(gGpio0Va, kGpioIntType, gSavedIntType);
    wr32(gGpio0Va, kGpioBothEdge, gSavedBothEdge);
    wr32(gGpio0Va, kGpioPortAEoi, kLidBit | kFpBit);
}

static void boardPrepare()
{
    gWakeSrc = WakeNone;
    gSleepTickCount = 0u;
    armGpio0WakeIrqs();
    kprintf("[JINGHU_SLEEP] boardPrepare lid_closed=%u wake_after=%u\n", gLidClosedAtSleep, gTestWakeAfterS);
}

static int boardShouldWake(uint32_t intid)
{
    if (gWakeSrc != WakeNone) {
        if (intid == kSpiGpio0 && gGpio0Va) {
            wr32(gGpio0Va, kGpioPortAEoi, kLidBit | kFpBit);
        }
        return 1;
    }
    if (intid == kSpiGpio0 && gGpio0Va) {
        const uint32_t st = rd32(gGpio0Va, kGpioIntStatus);
        wr32(gGpio0Va, kGpioPortAEoi, st ? st : (kLidBit | kFpBit));
        if ((st & kLidBit) != 0u) {
            if (!gLidClosedAtSleep || isLidOpenNow()) {
                gWakeSrc = WakeLid;
                gLidWakeCnt = gLidWakeCnt + 1u;
                return 1;
            }
            return 0;
        }
        if ((st & kFpBit) != 0u) {
            gWakeSrc = WakeFp;
            gFpWakeCnt = gFpWakeCnt + 1u;
            return 1;
        }
    }
    if (intid == kSpiSpmi) {
        if (isPowerKeyPressedLockFree()) {
            gWakeSrc = WakePower;
            gPowerWakeCnt = gPowerWakeCnt + 1u;
            return 1;
        }
        return 0;
    }
    return 0;
}

static void boardRestore()
{
    kprintf("[JINGHU_SLEEP] boardRestore wake_src=%u ticks=%u\n", gWakeSrc, gSleepTickCount);
    if (gGicdVa && (gWakeSrc == WakePower || gWakeSrc == WakeTimer)) {
        const uint32_t w = kSpiGpio0 / 32u;
        const uint32_t bit = 1u << (kSpiGpio0 % 32u);
        wr32(gGicdVa, 0x280u + 4u * w, bit); /* GICD_ICPENDR: clear software-pended wake SPI */
    }
    restoreGpio0Irqs();
}

static void boardTick()
{
    gSleepTickCount = gSleepTickCount + 1u;
    /* Poll power button every 1s during WFI sleep (strictly lock-free MMIO) */
    if (isPowerKeyPressedLockFree() && gGicdVa) {
        gWakeSrc = WakePower;
        gPowerWakeCnt = gPowerWakeCnt + 1u;
        const uint32_t w = kSpiGpio0 / 32u;
        const uint32_t bit = 1u << (kSpiGpio0 % 32u);
        wr32(gGicdVa, 0x200u + 4u * w, bit);
    } else if (gLidClosedAtSleep && isLidOpenNow() && gGicdVa) {
        gWakeSrc = WakeLid;
        gLidWakeCnt = gLidWakeCnt + 1u;
        const uint32_t w = kSpiGpio0 / 32u;
        const uint32_t bit = 1u << (kSpiGpio0 % 32u);
        wr32(gGicdVa, 0x200u + 4u * w, bit);
    } else if (gTestWakeAfterS > 0u && gSleepTickCount >= gTestWakeAfterS && gGicdVa) {
        gWakeSrc = WakeTimer;
        gTimerWakeCnt = gTimerWakeCnt + 1u;
        const uint32_t w = kSpiGpio0 / 32u;
        const uint32_t bit = 1u << (kSpiGpio0 % 32u);
        wr32(gGicdVa, 0x200u + 4u * w, bit);
    }
}

static const struct armcpu_sleep_board gBoard = {
    boardPrepare,
    boardShouldWake,
    boardRestore,
    kWakeSpis,
    2u,
    boardTick,
    1u,
};

static const char *wakeSrcName(uint32_t src, uint32_t armReason)
{
    if (src == WakePower) return "power";
    if (src == WakeLid)   return "lid";
    if (src == WakeFp)    return "fp";
    if (src == WakeTimer || armReason == ArmcpuWakeTimer) return "timer";
    if (armReason == ArmcpuWakeStorm) return "storm";
    return "none";
}

static IOReturn sleepWakeCb(void *, void *, natural_t message, IOService *, void *, vm_size_t)
{
    IOPMrootDomain *root = IOService::getPMRootDomain();
    switch (message) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&sheng_system_sleeping, 1u, __ATOMIC_RELEASE);
        gWillSleepCnt = gWillSleepCnt + 1u;
        gLidClosedAtSleep = (gGpio0Va && !isLidOpenNow()) ? 1u : 0u;
        if (&sheng_wifi_awdl_sleep_quiesce != nullptr) sheng_wifi_awdl_sleep_quiesce();
        if (&jinghu_backlight_set_lid_blank != nullptr) jinghu_backlight_set_lid_blank(1u);
        kprintf("[JINGHU_SLEEP] WillSleep #%u lid=%s gicd_armed=%u rd=0x%x\n",
                gWillSleepCnt, gLidClosedAtSleep ? "closed" : "open", gArmedGicd, gSpiAttachRd);
        printf("[JINGHU_SLEEP] WillSleep #%u lid=%s gicd_armed=%u\n",
               gWillSleepCnt, gLidClosedAtSleep ? "closed" : "open", gArmedGicd);
        break;

    case kIOMessageSystemWillNotSleep:
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        restoreGpio0Irqs();
        if (&jinghu_backlight_set_lid_blank != nullptr) jinghu_backlight_set_lid_blank(0u);
        if (&sheng_wifi_awdl_radio_power != nullptr) sheng_wifi_awdl_radio_power(1);
        printf("[JINGHU_SLEEP] WillNotSleep (aborted)\n");
        break;

    case kIOMessageSystemWillPowerOn:
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        restoreGpio0Irqs();
        if (&jinghu_backlight_set_lid_blank != nullptr) jinghu_backlight_set_lid_blank(0u);
        if (&sheng_wifi_awdl_radio_power != nullptr) sheng_wifi_awdl_radio_power(1);
        if (root && gWakeSrc != WakeNone) {
            const char *wn = wakeSrcName(gWakeSrc, 0u);
            root->claimSystemWakeEvent(root, 0x00000001u, wn);
            root->requestUserActive(root, wn);
        }
        break;

    case kIOMessageSystemHasPoweredOn: {
        __atomic_store_n(&sheng_system_sleeping, 0u, __ATOMIC_RELEASE);
        gHasWokenCnt = gHasWokenCnt + 1u;
        restoreGpio0Irqs();
        if (&jinghu_backlight_set_lid_blank != nullptr) jinghu_backlight_set_lid_blank(0u);
        if (&sheng_wifi_awdl_radio_power != nullptr) sheng_wifi_awdl_radio_power(1);
        uint32_t entries = 0u, phase = 0u, intid = 0u, reason = 0u, cpuFail = 0u, unarmed = 0u, spurious = 0u;
        uint64_t asleepMs = 0ULL;
        if (&armcpu_sleep_stats != nullptr) {
            entries  = armcpu_sleep_stats.entries;
            phase    = armcpu_sleep_stats.phase;
            intid    = armcpu_sleep_stats.last_intid;
            reason   = armcpu_sleep_stats.last_reason;
            cpuFail  = armcpu_sleep_stats.cpu_off_failures;
            unarmed  = armcpu_sleep_stats.unarmed;
            spurious = armcpu_sleep_stats.spurious;
            asleepMs = ticksToMs(armcpu_sleep_stats.asleep_ticks);
        }
        printf("[JINGHU_SLEEP] HasPoweredOn #%u by=%s intid=%u asleep=%llums entries=%u phase=%u cpu_off_fail=%u unarmed=%u spurious=%u\n",
               gHasWokenCnt, wakeSrcName(gWakeSrc, reason), intid,
               static_cast<unsigned long long>(asleepMs), entries, phase, cpuFail, unarmed, spurious);
        if (root) {
            root->requestUserActive(root, wakeSrcName(gWakeSrc, reason));
        }
        break;
    }

    default:
        break;
    }
    return kIOReturnSuccess;
}

static void ensureRamoopsHeader()
{
    if (!gRamoopsVa) {
        vm_offset_t rva = ml_io_map_wcomb(static_cast<vm_offset_t>(0xA0040000ULL), 0x00080000u);
        if (!rva) return;
        gRamoopsVa = reinterpret_cast<volatile uint8_t *>(rva);
    }
    constexpr uint32_t kDataCap = 0x00080000u - 12u;
    const uint32_t sig   = rd32(gRamoopsVa, 0u);
    const uint32_t start = rd32(gRamoopsVa, 4u);
    const uint32_t sz    = rd32(gRamoopsVa, 8u);
    if (sig != 0x43474244u || start >= kDataCap || sz > kDataCap) {
        wr32(gRamoopsVa, 4u, 0u);
        wr32(gRamoopsVa, 8u, 0u);
        wr32(gRamoopsVa, 0u, 0x43474244u);
        kprintf("[JINGHU_RAMOOPS] healed header (was sig=0x%08x start=%u sz=%u)\n", sig, start, sz);
    }
}

static void sleepInitThread(void *, wait_result_t)
{
    ensureRamoopsHeader();
    vm_offset_t gva = ml_io_map(static_cast<vm_offset_t>(kGpio0Pa), 0x1000u);
    if (gva) gGpio0Va = reinterpret_cast<volatile uint8_t *>(gva);
    vm_offset_t dva = ml_io_map(static_cast<vm_offset_t>(kGicdPa), 0x1000u);
    if (dva) gGicdVa = reinterpret_cast<volatile uint8_t *>(dva);
    vm_offset_t sva = ml_io_map(static_cast<vm_offset_t>(kSpmiPa), 0x1000u);
    if (sva) gSpmiVa = reinterpret_cast<volatile uint8_t *>(sva);

    /* Pre-mask any already-pending GPIO0 bits before attaching SPI 183 so boot is 100% storm-free,
     * then attach GPIO0 SPI (183) via ArmCpu (IGROUPR=1 NS, IPRIORITYR, IROUTER=boot, ISENABLER=1)
     * so ArmCpu::sleepBootWait() sees keep[] armed for instant Hall-lid wake & <=1s Power-key wake. */
    if (gGpio0Va) {
        const uint32_t pend = rd32(gGpio0Va, kGpioIntStatus);
        if (pend) {
            wr32(gGpio0Va, kGpioIntMask, rd32(gGpio0Va, kGpioIntMask) | pend);
            wr32(gGpio0Va, kGpioPortAEoi, pend);
        }
    }
    if (&armcpu_spi_attach != nullptr) {
        uint64_t rtr = 0ULL;
        for (uint32_t tries = 0u; tries < 120u; ++tries) {
            IOReturn src = armcpu_spi_attach(kSpiGpio0, false, gpio0WakeIsr, nullptr, &gSpiAttachRd, &rtr);
            if (src == kIOReturnSuccess || src == kIOReturnExclusiveAccess) {
                gArmedGicd = 1u;
                break;
            }
            IOSleep(100);
        }
    }

    int rc = -1;
    if (&armcpu_sleep_register != nullptr) {
        for (uint32_t tries = 0u; tries < 240u; ++tries) {
            rc = armcpu_sleep_register(&gBoard);
            if (rc == 0) {
                gRegistered = true;
                break;
            }
            IOSleep(250);
        }
    }

    IONotifier *notifier = nullptr;
    for (uint32_t tries = 0u; tries < 240u && !notifier; ++tries) {
        if (IOService::getPMRootDomain()) {
            notifier = registerSleepWakeInterest(sleepWakeCb, nullptr, nullptr);
        }
        if (!notifier) IOSleep(250);
    }

    printf("[JINGHU_SLEEP] ready reg=%u rc=%d notifier=%u gpio0=%u gicd=%u wake_spis=(%u,%u)\n",
           gRegistered ? 1u : 0u, rc, notifier ? 1u : 0u,
           gGpio0Va ? 1u : 0u, gGicdVa ? 1u : 0u, kSpiGpio0, kSpiSpmi);
    thread_terminate(current_thread());
}

} // namespace

extern "C" size_t jinghu_sleep_format_status(char *out, size_t cap)
{
    if (!out || cap == 0u) return 0u;
    uint32_t entries = 0u, phase = 0u, intid = 0u, reason = 0u, cpuFail = 0u, unarmed = 0u, ticks = 0u;
    uint64_t asleepMs = 0ULL;
    if (&armcpu_sleep_stats != nullptr) {
        entries  = armcpu_sleep_stats.entries;
        phase    = armcpu_sleep_stats.phase;
        intid    = armcpu_sleep_stats.last_intid;
        reason   = armcpu_sleep_stats.last_reason;
        cpuFail  = armcpu_sleep_stats.cpu_off_failures;
        unarmed  = armcpu_sleep_stats.unarmed;
        ticks    = armcpu_sleep_stats.ticks;
        asleepMs = ticksToMs(armcpu_sleep_stats.asleep_ticks);
    }
    int n = snprintf(out, cap,
             "reg=%u will=%u woke=%u entries=%u phase=%u asleep_ms=%llu by=%s intid=%u reason=%u "
             "cpu_off_fail=%u unarmed=%u ticks=%u wake_after=%u wakes(pwr=%u,lid=%u,fp=%u,tmr=%u)",
             gRegistered ? 1u : 0u, gWillSleepCnt, gHasWokenCnt,
             entries, phase, static_cast<unsigned long long>(asleepMs),
             wakeSrcName(gWakeSrc, reason), intid, reason,
             cpuFail, unarmed, ticks, gTestWakeAfterS, gPowerWakeCnt, gLidWakeCnt, gFpWakeCnt, gTimerWakeCnt);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

extern "C" int jinghu_sleep_wake_after_ctrl(int set, int val)
{
    if (!set) return static_cast<int>(gTestWakeAfterS);
    if (val < 0) val = 0;
    if (val > 3600) val = 3600;
    gTestWakeAfterS = static_cast<uint32_t>(val);
    return static_cast<int>(gTestWakeAfterS);
}

extern "C" size_t jinghu_ramoops_format_tail(char *out, size_t cap)
{
    if (!out || cap < 32u) return 0u;
    if (!gRamoopsVa) {
        vm_offset_t va = ml_io_map_wcomb(static_cast<vm_offset_t>(0xA0040000ULL), 0x00080000u);
        if (!va) return 0u;
        gRamoopsVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    const uint32_t sig   = rd32(gRamoopsVa, 0u);
    const uint32_t start = rd32(gRamoopsVa, 4u);
    const uint32_t sz    = rd32(gRamoopsVa, 8u);
    constexpr uint32_t kDataCap = 0x00080000u - 12u;
    if (sig != 0x43474244u || sz == 0u || sz > kDataCap || start >= kDataCap) {
        int n = snprintf(out, cap, "sig=0x%08x start=%u sz=%u", sig, start, sz);
        return (n > 0) ? static_cast<size_t>(n) : 0u;
    }
    uint32_t want = static_cast<uint32_t>(cap - 1u);
    if (want > sz) want = sz;
    uint32_t idx = (start + kDataCap - want) % kDataCap;
    for (uint32_t i = 0u; i < want; ++i) {
        uint8_t c = gRamoopsVa[12u + idx];
        out[i] = (c == '\n' || c == '\t' || (c >= 0x20u && c <= 0x7Eu)) ? static_cast<char>(c) : ' ';
        idx++;
        if (idx >= kDataCap) idx = 0u;
    }
    out[want] = '\0';
    return static_cast<size_t>(want);
}

extern "C" void sheng_sleep_probe(void)
{
    uint32_t en = 0u;
    if (!PE_parse_boot_argn("platform-sleep", &en, sizeof(en)) || en == 0u) return;
    if (gStarted) return;
    gStarted = true;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(sleepInitThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }
}
