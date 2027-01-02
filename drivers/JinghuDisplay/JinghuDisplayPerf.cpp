// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuDisplayPerf.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * macOS 27.3 (26C5035r) Unified Display Refresh (120 Hz), Native OLED Backlight
 * (AppleARMBacklight impersonation), XRING O1 CPU/GPU/LPDDR5T-8533 DVFS Boost,
 * and 4-Worker Parallel Write-Combining Fast Framebuffer Copy.
 *
 * Hardware verified directly on Xiaomi Pad 7 Ultra (jinghu) & XRING O1 silicon:
 *   - Dual-DSI2 CRI MMIO: DSI0=0xE8081000, DSI1=0xE8181000 (CORE_STATUS +0x20 bit16,
 *     CRI_TX_HDR +0x2C0, CRI_TX_PLD +0x2C4; verified in o1disp.c / xring_drm.ko)
 *   - o80_42_02_0a OLED 120 Hz: LP DCS 0x39 [0x2F, 0x03] + LP DCS 0x05 [0x6C]
 *   - o80_42_02_0a OLED Brightness (14-bit DBV 0x000F..0x1FFF, 2..800 nits):
 *     HS DCS 0x39 [0x51, hi, lo] + HS DCS 0x05 [0x6C] on both DSI0 & DSI1
 *   - XRING O1 CPU/GPU Vote Manager: vote_mng_xctrlcpu @ 0xEB010000 Ch0 DMD
 *     (arb stride 0xC0, DMD +0x12C, valid bit 1<<16) + BL31 SMC 0xC3002400
 *   - XRING O1 LPDDR5T Vote Manager: vote_mng_xctrlddr @ 0xC0003000 m2_arbiter1 Ch1 KERNEL
 *     (MAX +0x2B0, MIN +0x2B4, DMD +0x2B8) + LPIS_ACTRL 0xE1508794 & 0x7FFF readback
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void kprintf(const char *fmt, ...);
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
                                           void *parameter,
                                           integer_t priority,
                                           thread_t *new_thread);
extern void *cpu_to_processor(int cpu);
extern void recount_processor_usage(void *pr_recount, void *usage_out, uint64_t *idle_time_mach);
extern volatile uint32_t xring_mali_ready;
extern volatile uint32_t xring_mali_submits __attribute__((weak_import));
extern volatile uint64_t xring_mali_busy_us_total __attribute__((weak_import));
extern uint64_t xring_mali_inflight_elapsed_us(void) __attribute__((weak_import));
extern void xring_mali_set_pwroff_active(bool active) __attribute__((weak_import));
extern volatile uint64_t xring_mali_pwroff_updates __attribute__((weak_import));
extern volatile uint64_t xring_mali_job_irq_count __attribute__((weak_import));
extern volatile uint64_t xring_mali_irq_wakes __attribute__((weak_import));
extern volatile uint64_t xring_mali_dirty_sync_calls __attribute__((weak_import));
extern volatile uint64_t xring_mali_seed_skips __attribute__((weak_import));
extern volatile uint64_t xring_mali_fallback_sync_bos __attribute__((weak_import));
extern volatile uint32_t xring_mali_irq_storm_trips __attribute__((weak_import));
extern volatile uint32_t xring_mali_tpc_applied __attribute__((weak_import));
extern volatile uint32_t jinghu_touch_contacts __attribute__((weak_import));
extern volatile uint32_t jinghu_touch_sclk_khz __attribute__((weak_import));
extern volatile uint32_t jinghu_touch_full_frame __attribute__((weak_import));
extern char jinghu_stylus_diag_str[192] __attribute__((weak_import));
extern char jinghu_stylus_raw_str[256] __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_tbu_flips __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_tbu_hits __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_tbu_misses __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_tbu_skips __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_tbu_coalesced __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_vsync_guards __attribute__((weak_import));
extern volatile uint64_t jinghu_sched_v3_df_upmig_cnt __attribute__((weak_import));
extern volatile uint64_t jinghu_sched_v3_e_block_cnt __attribute__((weak_import));
extern volatile uint64_t jinghu_sched_v3_a725l_hints __attribute__((weak_import));
extern volatile uint64_t jinghu_sched_v3_p_rot_cnt __attribute__((weak_import));
extern volatile uint64_t jinghu_vm_unnest_prot_skips __attribute__((weak_import));
extern volatile uint64_t jinghu_vm_unnest_beh_skips __attribute__((weak_import));
extern volatile uint64_t jinghu_vm_unnest_inh_skips __attribute__((weak_import));
extern volatile uint64_t jinghu_dl_v3_ok __attribute__((weak_import));
extern volatile uint64_t jinghu_dl_v3_late __attribute__((weak_import));
extern volatile uint64_t jinghu_dl_v3_miss __attribute__((weak_import));
extern volatile uint64_t jinghu_dl_v3_hw_used __attribute__((weak_import));
extern volatile uint32_t jinghu_dl_v3_min_margin_us __attribute__((weak_import));
extern volatile uint32_t jinghu_dl_v3_period_us __attribute__((weak_import));
extern volatile uint32_t jinghu_dl_v3_urgency __attribute__((weak_import));
extern volatile uint32_t jinghu_dpu_tbu_faults __attribute__((weak_import));
extern volatile uint32_t jinghu_dpu_tbu_fault_dbg __attribute__((weak_import));
extern volatile uint32_t jinghu_dpu_tbu_fault_st __attribute__((weak_import));
extern volatile uint64_t jinghu_dpu_irq_count __attribute__((weak_import));
extern void jinghu_dpu_invalidate_latch(void) __attribute__((weak_import));
extern volatile int32_t  xring_batt_temp_c10 __attribute__((weak_import));
extern volatile uint32_t xring_batt_ext __attribute__((weak_import));

volatile uint32_t jinghu_oled_hz = 60u;
volatile uint32_t jinghu_bl_stage = 0u;
volatile uint32_t jinghu_bl_dbv = 0u;
volatile uint32_t jinghu_bl_reqs = 0u;
volatile uint32_t jinghu_bl_errs = 0u;
volatile uint32_t jinghu_dvfs_mode = 0u;
volatile uint32_t jinghu_dvfs_ddr_mbps = 0u;
volatile uint32_t jinghu_dvfs_cpu_mhz[5] = { 0u, 0u, 0u, 0u, 0u };
volatile uint32_t jinghu_dvfs_gpu_post_voted = 0u;
volatile uint64_t jinghu_fastfb_frames = 0u;
volatile uint64_t jinghu_fastfb_last_us = 0u;
volatile uint32_t jinghu_fastfb_workers = 0u;

void sheng_cpufreq_probe(void);
void sheng_backlight_probe(void);
void sheng_backlight_display(bool on);
void jinghu_oled_set_refresh(uint32_t hz);
void jinghu_dvfs_poll_mali(void);
void jinghu_dvfs_touch_kick(void);
void jinghu_dvfs_activity_kick(void);
int jinghu_fastfb_copy(volatile void *dst, uint64_t dstBytes, uint64_t dstStride,
                       const void *src, uint64_t srcBytes, uint64_t srcStride,
                       uint32_t width, uint32_t height, int flushSrc);
}

namespace {

/* =========================================================================
 * 1. Shared Dual-DSI2 CRI Hardware Engine (0xE8081000 + 0xE8181000)
 * ========================================================================= */
constexpr uint64_t kDsi0Phys        = 0xE8081000ULL;
constexpr uint64_t kDsi1Phys        = 0xE8181000ULL;
constexpr uint64_t kDsiMapSize      = 0x1000ULL;
constexpr uint32_t kDsiCoreStatus   = 0x020u;
constexpr uint32_t kDsiCriTxHdr     = 0x2C0u;
constexpr uint32_t kDsiCriTxPld     = 0x2C4u;
constexpr uint32_t kDsiCriBusyMask  = 0x00010000u;
constexpr uint32_t kDsiHdrLpBit     = 0x01000000u;
constexpr uint32_t kDcsCommit6cHs   = 0x00006C05u;
constexpr uint32_t kDcsCommit6cLp   = 0x01006C05u;

constexpr uint16_t kDbvMin          = 0x000Fu; /* 2 nits dim-readable floor */
constexpr uint16_t kDbvMax          = 0x1FFFu; /* 800 nits OLED peak */
constexpr uint16_t kDbvDefault      = 0x11FFu; /* ~450 nits comfortable boot default */
constexpr uint32_t kNitsMin         = 2u;
constexpr uint32_t kNitsMid         = 200u;
constexpr uint32_t kNitsMax         = 800u;
constexpr uint32_t kMilliNitsMin    = 2000u;
constexpr uint32_t kMilliNitsMax    = 800000u;

static IOLock *gDsiLock = nullptr;
static volatile uint8_t *gDsi0Va = nullptr;
static volatile uint8_t *gDsi1Va = nullptr;
static volatile uint64_t gLastRefreshSwitchAbs = 0ULL;
static volatile uint32_t gLidBlanked = 0u;

static bool oledApplyDbv(uint16_t dbv, int *r0Out = nullptr, int *r1Out = nullptr);

static bool dsiEnsureMapped()
{
    if (!gDsiLock) {
        gDsiLock = IOLockAlloc();
        if (!gDsiLock) return false;
    }
    if (!gDsi0Va) {
        vm_offset_t va0 = ml_io_map(static_cast<vm_offset_t>(kDsi0Phys), static_cast<vm_size_t>(kDsiMapSize));
        if (va0) gDsi0Va = reinterpret_cast<volatile uint8_t *>(va0);
    }
    if (!gDsi1Va) {
        vm_offset_t va1 = ml_io_map(static_cast<vm_offset_t>(kDsi1Phys), static_cast<vm_size_t>(kDsiMapSize));
        if (va1) gDsi1Va = reinterpret_cast<volatile uint8_t *>(va1);
    }
    return (gDsi0Va != nullptr) && (gDsi1Va != nullptr);
}

static int dsiWaitIdle(volatile uint8_t *dsi)
{
    if (!dsi) return -1;
    for (unsigned i = 0; i < 1000u; ++i) {
        uint32_t st = *reinterpret_cast<volatile uint32_t *>(dsi + kDsiCoreStatus);
        if (st == 0xFFFFFFFFu) return -2;
        if ((st & kDsiCriBusyMask) == 0u) return 0;
        IODelay(10);
    }
    return -3;
}

static int dsiSendLong(volatile uint8_t *dsi, uint32_t hdr, uint32_t pld)
{
    int rc = dsiWaitIdle(dsi);
    if (rc != 0) return rc;
    *reinterpret_cast<volatile uint32_t *>(dsi + kDsiCriTxPld) = pld;
    __asm__ volatile("dsb sy" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(dsi + kDsiCriTxHdr) = hdr;
    __asm__ volatile("dsb sy" ::: "memory");
    return dsiWaitIdle(dsi);
}

static int dsiSendShort(volatile uint8_t *dsi, uint32_t hdr)
{
    int rc = dsiWaitIdle(dsi);
    if (rc != 0) return rc;
    *reinterpret_cast<volatile uint32_t *>(dsi + kDsiCriTxHdr) = hdr;
    __asm__ volatile("dsb sy" ::: "memory");
    return dsiWaitIdle(dsi);
}

static int dsiApplyRefreshOne(volatile uint8_t *dsi, uint32_t hz)
{
    uint8_t dcs2f = 0x03u; /* 120 Hz default */
    bool need5a00 = false;
    if (hz == 90u) {
        dcs2f = 0x02u;
    } else if (hz == 60u) {
        dcs2f = 0x33u;
        need5a00 = true;
    }
    if (need5a00) {
        uint32_t pld5a = 0x0000005Au;
        uint32_t hdr5a = 0x39u | (2u << 8) | kDsiHdrLpBit;
        int rc = dsiSendLong(dsi, hdr5a, pld5a);
        if (rc != 0) return rc;
    }
    uint32_t pld2f = 0x2Fu | (static_cast<uint32_t>(dcs2f) << 8);
    uint32_t hdr2f = 0x39u | (2u << 8) | kDsiHdrLpBit;
    int rc = dsiSendLong(dsi, hdr2f, pld2f);
    if (rc != 0) return rc;
    return dsiSendShort(dsi, kDcsCommit6cLp);
}

static void oledApplyRefresh(uint32_t hz)
{
    if (hz != 60u && hz != 90u && hz != 120u) hz = 120u;
    if (!dsiEnsureMapped()) {
        printf("[JINGHU_OLED] FAIL: Dual-DSI2 map failed\n");
        return;
    }
    const uint16_t savedDbv = static_cast<uint16_t>(jinghu_bl_dbv);
    IOLockLock(gDsiLock);
    int r0 = dsiApplyRefreshOne(gDsi0Va, hz);
    int r1 = dsiApplyRefreshOne(gDsi1Va, hz);
    IOLockUnlock(gDsiLock);
    if (r0 == 0 && r1 == 0) {
        jinghu_oled_hz = hz;
        __atomic_store_n(&gLastRefreshSwitchAbs, mach_absolute_time(), __ATOMIC_RELEASE);
        if (savedDbv >= kDbvMin && savedDbv <= kDbvMax) {
            /* Re-latch current DBV after o80 DDIC refresh switch so panel luminance never jumps. */
            IODelay(2000);
            (void)oledApplyDbv(savedDbv);
        }
    }
    printf("[JINGHU_OLED] refresh=%uHz rc=(%d,%d) active=%uHz keep_dbv=0x%04x\n",
           hz, r0, r1, jinghu_oled_hz, savedDbv);
}

    static bool oledApplyDbv(uint16_t dbv, int *r0Out, int *r1Out)
{
    if (!dsiEnsureMapped()) return false;
    if (dbv > kDbvMax) dbv = kDbvMax;
    const uint8_t hi = static_cast<uint8_t>((dbv >> 8) & 0x3Fu);
    const uint8_t lo = static_cast<uint8_t>(dbv & 0xFFu);
    const uint32_t pld = 0x51u | (static_cast<uint32_t>(hi) << 8) | (static_cast<uint32_t>(lo) << 16);
    const uint32_t hdr = 0x39u | (3u << 8); /* HS DCS Long Write 3B */

    IOLockLock(gDsiLock);
    int r0 = dsiSendLong(gDsi0Va, hdr, pld);
    if (r0 == 0) r0 = dsiSendShort(gDsi0Va, kDcsCommit6cHs);
    int r1 = dsiSendLong(gDsi1Va, hdr, pld);
    if (r1 == 0) r1 = dsiSendShort(gDsi1Va, kDcsCommit6cHs);
    IOLockUnlock(gDsiLock);

    if (r0Out) *r0Out = r0;
    if (r1Out) *r1Out = r1;
    if (r0 == 0 && r1 == 0) {
        jinghu_bl_dbv = dbv;
        return true;
    }
    __atomic_add_fetch(&jinghu_bl_errs, 1u, __ATOMIC_RELAXED);
    return false;
}

static uint16_t milliNitsToDbv(uint32_t milliNits)
{
    if (milliNits == 0u) return 0u;
    if (milliNits <= kMilliNitsMin) return kDbvMin;
    if (milliNits >= kMilliNitsMax) return kDbvMax;
    uint64_t num = static_cast<uint64_t>(milliNits - kMilliNitsMin) *
                   static_cast<uint64_t>(kDbvMax - kDbvMin);
    uint64_t den = static_cast<uint64_t>(kMilliNitsMax - kMilliNitsMin);
    uint32_t dbv = kDbvMin + static_cast<uint32_t>((num + den / 2ULL) / den);
    if (dbv < kDbvMin) dbv = kDbvMin;
    if (dbv > kDbvMax) dbv = kDbvMax;
    return static_cast<uint16_t>(dbv);
}

static uint32_t dbvToMilliNits(uint16_t dbv)
{
    if (dbv == 0u) return 0u;
    if (dbv <= kDbvMin) return kMilliNitsMin;
    if (dbv >= kDbvMax) return kMilliNitsMax;
    uint64_t num = static_cast<uint64_t>(dbv - kDbvMin) *
                   static_cast<uint64_t>(kMilliNitsMax - kMilliNitsMin);
    uint64_t den = static_cast<uint64_t>(kDbvMax - kDbvMin);
    return kMilliNitsMin + static_cast<uint32_t>((num + den / 2ULL) / den);
}

/* 17-entry perceptual marketing table (signed 16.16 nits, 2.0 .. 800.0 nits) */
static const int32_t kOledMarketingTable[17] __attribute__((section("__DATA_CONST,__const"))) = {
    (2 << 16),                  /*  0/16:   2.0 nits */
    (5 << 16),                  /*  1/16:   5.0 nits */
    (10 << 16),                 /*  2/16:  10.0 nits */
    (18 << 16),                 /*  3/16:  18.0 nits */
    (30 << 16),                 /*  4/16:  30.0 nits */
    (48 << 16),                 /*  5/16:  48.0 nits */
    (72 << 16),                 /*  6/16:  72.0 nits */
    (105 << 16),                /*  7/16: 105.0 nits */
    (150 << 16),                /*  8/16: 150.0 nits */
    (205 << 16),                /*  9/16: 205.0 nits */
    (270 << 16),                /* 10/16: 270.0 nits */
    (345 << 16),                /* 11/16: 345.0 nits */
    (430 << 16),                /* 12/16: 430.0 nits */
    (520 << 16),                /* 13/16: 520.0 nits */
    (615 << 16),                /* 14/16: 615.0 nits */
    (710 << 16),                /* 15/16: 710.0 nits */
    (800 << 16),                /* 16/16: 800.0 nits */
};

/* =========================================================================
 * 2. XRING O1 PM V10 Per-Cluster CPU + Mali G925 GPU + LPDDR5T DVFS & 22-Ch TSENS
 * ========================================================================= */
constexpr uint64_t kFidBl31CpuProfileGet = 0xC3002400ULL;
constexpr uint64_t kVoteXctrlCpuPhys     = 0xEB010000ULL;
constexpr uint64_t kVoteXctrlDdrPhys     = 0xC0003000ULL;
constexpr uint64_t kLpisActrlPhys        = 0xE1508000ULL;
constexpr uint64_t kTsensRoPhys          = 0xEB00A000ULL; /* NS-EL1 RO window ONLY (0xEB00A000..0xEB00A2FF) */
constexpr uint32_t kVoteMmioSize         = 0x1000u;
constexpr uint32_t kVoteM2ValidBit       = 0x00010000u;
constexpr uint32_t kVoteM2ArbStride      = 0xC0u;
constexpr uint32_t kVoteXctrlCpuCh0Dmd   = 0x12Cu; /* arb*0xC0 + 0x12C (Ch0 DMD ONLY) */
constexpr uint32_t kVoteDdrCh1Max        = 0x2B0u; /* m2_arbiter1 Ch1 KERNEL ONLY */
constexpr uint32_t kVoteDdrCh1Min        = 0x2B4u;
constexpr uint32_t kVoteDdrCh1Dmd        = 0x2B8u;
constexpr uint32_t kLpisDdrFreqOff       = 0x794u;
constexpr uint32_t kProcPrRecountOff     = 0x5B8u; /* Verified from _processor_cpu_load_info in XNU 26C5035r */

/* Verified exact XRING O1 OPP tables (MHz / Mbps) */
static const uint32_t kOppCpu0[10] = { 334u, 418u, 557u, 643u, 835u, 1037u, 1229u, 1411u, 1603u, 1795u };
static const uint32_t kOppCpu1[10] = { 418u, 557u, 691u, 845u, 1018u, 1200u, 1363u, 1536u, 1718u, 1891u };
static const uint32_t kOppCpu2[16] = { 691u, 816u, 941u, 1142u, 1344u, 1555u, 1728u, 1901u,
                                       2083u, 2237u, 2381u, 2544u, 2678u, 2813u, 2928u, 3043u };
static const uint32_t kOppCpu3[11] = { 1891u, 2045u, 2198u, 2400u, 2592u, 2794u, 2976u, 3149u, 3264u, 3398u, 3590u };
static const uint32_t kOppL3[10]   = { 239u, 334u, 418u, 595u, 768u, 941u, 1133u, 1286u, 1440u, 1594u };
static const uint32_t kOppGpu[10]  = { 209u, 279u, 334u, 442u, 557u, 672u, 806u, 960u, 1075u, 1200u };
static const uint32_t kOppDdr[10]  = { 836u, 1672u, 2133u, 2750u, 3608u, 4200u, 5472u, 6400u, 8533u, 9600u };

enum JinghuPmRegime : uint32_t {
    kPmRegScreenOff    = 0u,
    kPmRegStaticIdle   = 1u,
    kPmRegUiActive     = 2u,
    kPmRegPureCpu1T    = 3u,
    kPmRegPureCpuMc    = 4u,
    kPmRegGpuCompute   = 5u,
};

static char gDpuRoStr[256] = "unprobed";
static void publishPerfPropsToBacklight();
static bool gDvfsStarted = false;
static uint32_t gDvfsTargetMode = 0u;
static bool gGpuPostVoted = false;
static volatile uint8_t *gCpuVoteVa = nullptr;
static volatile uint8_t *gDdrVoteVa = nullptr;
static volatile uint8_t *gLpisVoteVa = nullptr;
static volatile uint8_t *gTsensRoVa = nullptr;
static bool gDvfsGovStarted = false;
static uint32_t gActiveDvfsTier = 2u;
static uint32_t gPmRegime = kPmRegUiActive;
static int32_t  gPmSocMaxC = 0;
static uint32_t gPmLastCpuBusyMax = 0u;
static uint32_t gPmLastGpuBusyPm = 0u;
static uint32_t gVotedCpu[5] = { 0u, 0u, 0u, 0u, 0u };
static uint32_t gVotedGpu = 0u;
static uint32_t gVotedDdr = 0u;
static uint32_t gVotedDdrMax = 9600u;
static IOLock *gDvfsWakeLock = nullptr;
static volatile uint32_t gDvfsTouchKick = 0u;
static volatile uint32_t gDvfsActivityWake = 0u;
static volatile uint32_t gDisplayBlanked = 0u;

static inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t pickOppGe(const uint32_t *tbl, uint32_t cnt, uint32_t target)
{
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (tbl[i] >= target) return tbl[i];
    }
    return tbl[cnt - 1u];
}

static inline uint32_t pickOppForBusy(const uint32_t *tbl, uint32_t cnt, uint32_t curFreq,
                                      uint32_t busyPm, uint32_t headroomNum, uint32_t floorFreq)
{
    uint32_t want = floorFreq;
    if (busyPm >= 880u) {
        want = tbl[cnt - 1u];
    } else if (busyPm > 20u) {
        uint64_t scaled = (static_cast<uint64_t>(curFreq) * static_cast<uint64_t>(busyPm) *
                           static_cast<uint64_t>(headroomNum)) / 100000ULL;
        if (scaled > want) want = static_cast<uint32_t>(scaled);
    }
    return pickOppGe(tbl, cnt, want);
}

static uint64_t sampleCpuIdleMach(int cpu)
{
    void *proc = cpu_to_processor(cpu);
    if (!proc) return 0ULL;
    uint64_t usageBuf[8] = {};
    uint64_t idleMach = 0ULL;
    recount_processor_usage(static_cast<uint8_t *>(proc) + kProcPrRecountOff, usageBuf, &idleMach);
    return idleMach;
}

static int32_t readSocMaxTempC()
{
    if (!gTsensRoVa) return 0;
    int32_t maxC = -100;
    bool any = false;
    for (uint32_t ch = 0u; ch < 22u; ++ch) {
        uint32_t msg = mmioRd32(gTsensRoVa, ch * 4u);
        if ((msg & (1u << 31)) == 0u) continue;
        int32_t raw = static_cast<int32_t>((msg >> 14) & 0x1FFu);
        if (raw & 0x100) raw |= ~0x1FF;
        if (raw >= 5 && raw <= 125) {
            if (!any || raw > maxC) maxC = raw;
            any = true;
        }
    }
    return any ? maxC : 0;
}

static bool sampleCpuClusterMhz(uint32_t cluster, uint32_t *mhzOut, uint32_t *mvOut)
{
    register uint64_t x0 __asm__("x0") = kFidBl31CpuProfileGet;
    register uint64_t x1 __asm__("x1") = cluster;
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    register uint64_t x4 __asm__("x4") = 0ULL;
    register uint64_t x5 __asm__("x5") = 0ULL;
    register uint64_t x6 __asm__("x6") = 0ULL;
    register uint64_t x7 __asm__("x7") = 0ULL;
    __asm__ volatile(
        "smc #0\n"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        :
        : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    );
    if (x0 != 0ULL || x1 < 100000ULL || x1 > 5000000ULL) return false;
    if (mhzOut) *mhzOut = static_cast<uint32_t>((x1 + 500ULL) / 1000ULL);
    if (mvOut) *mvOut = static_cast<uint32_t>(x2);
    return true;
}

static void sampleAllCpuMhz(uint32_t mhz[5])
{
    for (uint32_t c = 0; c < 5u; ++c) {
        uint32_t f = 0u, mv = 0u;
        if (sampleCpuClusterMhz(c, &f, &mv)) {
            mhz[c] = f;
            jinghu_dvfs_cpu_mhz[c] = f;
        } else {
            mhz[c] = 0u;
        }
    }
}

static uint32_t readLiveDdrMbps(volatile uint8_t *lpisVa)
{
    if (!lpisVa) return 0u;
    uint32_t mbps = mmioRd32(lpisVa, kLpisDdrFreqOff) & 0x7FFFu;
    jinghu_dvfs_ddr_mbps = mbps;
    return mbps;
}

static uint32_t targetGpuMhzForMode(uint32_t mode)
{
    if (mode >= 2u) return 1200u;
    return 806u;
}

static uint32_t targetDdrMbpsForMode(uint32_t mode)
{
    if (mode >= 2u) return 9600u;
    return 6400u;
}

static uint32_t writeCpuArbDmd(volatile uint8_t *cpuVoteVa, uint32_t arb, uint32_t mhz)
{
    const uint32_t off = arb * kVoteM2ArbStride + kVoteXctrlCpuCh0Dmd;
    mmioWr32(cpuVoteVa, off, kVoteM2ValidBit | (mhz & 0xFFFFu));
    return mmioRd32(cpuVoteVa, off) & 0xFFFFu;
}

static void dvfsEnsureMapped()
{
    if (!gCpuVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kVoteXctrlCpuPhys), kVoteMmioSize);
        if (va) gCpuVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    if (!gDdrVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kVoteXctrlDdrPhys), kVoteMmioSize);
        if (va) gDdrVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    if (!gLpisVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kLpisActrlPhys), kVoteMmioSize);
        if (va) gLpisVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    if (!gTsensRoVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kTsensRoPhys), kVoteMmioSize);
        if (va) gTsensRoVa = reinterpret_cast<volatile uint8_t *>(va);
    }
}

static void commitDvfsDomains(const uint32_t cpu[5], uint32_t gpu, uint32_t ddr, uint32_t ddrMax,
                              uint32_t regime, bool forceAll, bool verboseLog)
{
    dvfsEnsureMapped();
    if (!gCpuVoteVa && !gDdrVoteVa) return;

    if (gCpuVoteVa) {
        for (uint32_t i = 0u; i < 5u; ++i) {
            if (forceAll || gVotedCpu[i] != cpu[i]) {
                (void)writeCpuArbDmd(gCpuVoteVa, i, cpu[i]);
                gVotedCpu[i] = cpu[i];
            }
            jinghu_dvfs_cpu_mhz[i] = cpu[i];
        }
        if (forceAll || gVotedGpu != gpu) {
            uint32_t rbg = writeCpuArbDmd(gCpuVoteVa, 6u, gpu);
            gVotedGpu = gpu;
            jinghu_dvfs_gpu_post_voted = rbg;
        }
    }
    if (gDdrVoteVa && (forceAll || gVotedDdr != ddr || gVotedDdrMax != ddrMax)) {
        const uint32_t maxWord = kVoteM2ValidBit | (ddrMax & 0xFFFFu);
        const uint32_t dmdWord = kVoteM2ValidBit | (ddr & 0xFFFFu);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Max, maxWord);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Min, dmdWord);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Dmd, dmdWord);
        gVotedDdr = ddr;
        gVotedDdrMax = ddrMax;
    }

    gPmRegime = regime;
    uint32_t effTier = 0u;
    if (regime == kPmRegScreenOff || regime == kPmRegStaticIdle) {
        effTier = 0u;
    } else if (cpu[3] >= 2976u || gpu >= 806u || ddr >= 8533u) {
        effTier = 2u;
    } else {
        effTier = 1u;
    }
    gActiveDvfsTier = effTier;
    jinghu_dvfs_mode = effTier;
    if (verboseLog) {
        printf("[JINGHU_PMV10] reg=%u cpu=(%u,%u,%u,%u,L3=%u) gpu=%u ddr=%u/%u soc=%dC\n",
               regime, cpu[0], cpu[1], cpu[2], cpu[3], cpu[4], gpu, ddr, ddrMax, gPmSocMaxC);
    }
}

static void applyDvfsTier(uint32_t tier, bool verboseLog)
{
    uint32_t cpu[5] = { 1795u, 1891u, 3043u, 3398u, 1594u };
    uint32_t gpu = targetGpuMhzForMode(gDvfsTargetMode);
    uint32_t ddr = targetDdrMbpsForMode(gDvfsTargetMode);
    uint32_t reg = kPmRegUiActive;
    if (tier == 0u) {
        cpu[0] = 334u; cpu[1] = 418u; cpu[2] = 691u; cpu[3] = 1891u; cpu[4] = 239u;
        gpu = 209u; ddr = 836u; reg = kPmRegStaticIdle;
    } else if (tier == 1u) {
        cpu[0] = 1037u; cpu[1] = 1200u; cpu[2] = 1728u; cpu[3] = 2400u; cpu[4] = 768u;
        gpu = 442u; ddr = 4200u; reg = kPmRegUiActive;
    }
    commitDvfsDomains(cpu, gpu, ddr, 9600u, reg, true, verboseLog);
    (void)readLiveDdrMbps(gLpisVoteVa);
}

static void jinghuDvfsGovWorker(void *, wait_result_t)
{
    /* Keep full boot performance for the first 35s so macOS desktop boot & login stay fast */
    IOSleep(35000);

    uint64_t prevMach = mach_absolute_time();
    uint64_t prevIdle[10] = {};
    for (int c = 0; c < 10; ++c) prevIdle[c] = sampleCpuIdleMach(c);
    uint64_t prevGpuBusyUs = (&xring_mali_busy_us_total != nullptr) ? __atomic_load_n(&xring_mali_busy_us_total, __ATOMIC_ACQUIRE) : 0ULL;
    uint64_t prevFrames = __atomic_load_n(&jinghu_fastfb_frames, __ATOMIC_RELAXED);
    uint64_t prevTbuFlips = (&jinghu_dpu_tbu_flips != nullptr) ? jinghu_dpu_tbu_flips : 0ULL;
    uint32_t prevContacts = (&jinghu_touch_contacts != nullptr) ? jinghu_touch_contacts : 0u;

    uint32_t emaCluster[4] = { 0u, 0u, 0u, 0u };
    uint32_t emaGpuPm = 0u;
    uint64_t touchBoostUntilNs = 0ULL;
    uint64_t dlBoostUntilNs = 0ULL;
    uint32_t dlBoostLevel = 0u;
    uint64_t lastTsensNs = 0ULL;
    uint64_t lastTelemetryNs = 0ULL;
    uint32_t lastRegime = kPmRegUiActive;
    uint32_t transitionLogs = 0u;
    uint32_t ticks = 0u;

    for (;;) {
        const bool preScreenOff = (__atomic_load_n(&gDisplayBlanked, __ATOMIC_ACQUIRE) != 0u);
        const uint32_t sleepMs = preScreenOff ? 250u : ((lastRegime == kPmRegStaticIdle) ? 64u : 32u);
        if (gDvfsWakeLock) {
            IOLockLock(gDvfsWakeLock);
            if (__atomic_load_n(&gDvfsTouchKick, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&gDvfsActivityWake, __ATOMIC_ACQUIRE) == 0u) {
                uint64_t dl = 0ULL;
                clock_interval_to_deadline(sleepMs, kMillisecondScale, &dl);
                (void)IOLockSleepDeadline(gDvfsWakeLock, const_cast<uint32_t *>(&gDvfsTouchKick), dl, THREAD_UNINT);
            }
            IOLockUnlock(gDvfsWakeLock);
        } else {
            IOSleep(sleepMs);
        }
        ticks++;

        const uint64_t nowMach = mach_absolute_time();
        uint64_t dtMach = (nowMach > prevMach) ? (nowMach - prevMach) : 1ULL;
        uint64_t dtNs = 0ULL, nowNs = 0ULL;
        absolutetime_to_nanoseconds(dtMach, &dtNs);
        absolutetime_to_nanoseconds(nowMach, &nowNs);
        if (dtNs < 4000000ULL) dtNs = 4000000ULL;
        prevMach = nowMach;

        const uint32_t touchKicked = __atomic_exchange_n(&gDvfsTouchKick, 0u, __ATOMIC_ACQ_REL);
        (void)__atomic_exchange_n(&gDvfsActivityWake, 0u, __ATOMIC_ACQ_REL);
        const uint32_t curContacts = (&jinghu_touch_contacts != nullptr) ? jinghu_touch_contacts : 0u;
        const bool realTouch = (touchKicked != 0u) || (curContacts != prevContacts);
        prevContacts = curContacts;
        if (realTouch) {
            /* Crisp 450 ms UI interactive boost (instead of old 2.5s full-turbo + 2.0s Tier 1!) */
            touchBoostUntilNs = nowNs + 450000000ULL;
        }
        const uint32_t dlUrg = (&jinghu_dl_v3_urgency != nullptr)
            ? __atomic_exchange_n(&jinghu_dl_v3_urgency, 0u, __ATOMIC_ACQ_REL) : 0u;
        if (dlUrg >= 2u) {
            dlBoostUntilNs = nowNs + 250000000ULL;
            dlBoostLevel = 2u;
        } else if (dlUrg == 1u) {
            if (nowNs >= dlBoostUntilNs || dlBoostLevel < 2u) {
                dlBoostUntilNs = nowNs + 160000000ULL;
                dlBoostLevel = 1u;
            }
        }
        if (nowNs >= dlBoostUntilNs) {
            dlBoostLevel = 0u;
        }

        /* 1. Sample exact 10-core per-cluster real CPU busy (0..1000 pm) via XNU recount */
        uint32_t rawCluster[4] = { 0u, 0u, 0u, 0u };
        uint32_t activeClusters = 0u;
        for (int c = 0; c < 10; ++c) {
            uint64_t curIdle = sampleCpuIdleMach(c);
            uint64_t dIdle = (curIdle >= prevIdle[c]) ? (curIdle - prevIdle[c]) : dtMach;
            prevIdle[c] = curIdle;
            uint32_t busy = (dIdle >= dtMach) ? 0u : static_cast<uint32_t>(((dtMach - dIdle) * 1000ULL) / dtMach);
            if (busy > 1000u) busy = 1000u;
            uint32_t cl = (c < 2) ? 0u : ((c < 4) ? 1u : ((c < 8) ? 2u : 3u));
            if (busy > rawCluster[cl]) rawCluster[cl] = busy;
        }
        uint32_t maxCpuBusy = 0u;
        for (uint32_t cl = 0u; cl < 4u; ++cl) {
            if (rawCluster[cl] >= emaCluster[cl]) {
                emaCluster[cl] = rawCluster[cl]; /* Instant scale-up */
            } else {
                emaCluster[cl] = (emaCluster[cl] * 3u + rawCluster[cl]) / 4u; /* Smooth decay */
            }
            if (emaCluster[cl] > maxCpuBusy) maxCpuBusy = emaCluster[cl];
            if (emaCluster[cl] >= 220u) activeClusters++;
        }
        gPmLastCpuBusyMax = maxCpuBusy;

        /* 2. Sample real Mali GPU busy % (NOT raw submit count!) */
        const uint64_t curGpuBusyUs = (&xring_mali_busy_us_total != nullptr)
            ? __atomic_load_n(&xring_mali_busy_us_total, __ATOMIC_ACQUIRE) : 0ULL;
        const uint64_t inflightUs = (&xring_mali_inflight_elapsed_us != nullptr)
            ? xring_mali_inflight_elapsed_us() : 0ULL;
        const uint64_t dtUs = dtNs / 1000ULL;
        uint64_t dGpuUs = (curGpuBusyUs >= prevGpuBusyUs) ? (curGpuBusyUs - prevGpuBusyUs) : 0ULL;
        prevGpuBusyUs = curGpuBusyUs;
        if (inflightUs > 0ULL) {
            uint64_t addInf = (inflightUs > dtUs) ? dtUs : inflightUs;
            dGpuUs += addInf;
        }
        uint32_t rawGpuPm = (dtUs > 0ULL) ? static_cast<uint32_t>((dGpuUs * 1000ULL) / dtUs) : 0u;
        if (rawGpuPm > 1000u) rawGpuPm = 1000u;
        if (rawGpuPm >= emaGpuPm) {
            emaGpuPm = rawGpuPm;
        } else {
            emaGpuPm = (emaGpuPm * 3u + rawGpuPm) / 4u;
        }
        gPmLastGpuBusyPm = emaGpuPm;

        const uint64_t curFrames = __atomic_load_n(&jinghu_fastfb_frames, __ATOMIC_RELAXED);
        const uint64_t curTbuFlips = (&jinghu_dpu_tbu_flips != nullptr) ? jinghu_dpu_tbu_flips : 0ULL;
        const uint64_t dFrames = ((curFrames >= prevFrames) ? (curFrames - prevFrames) : 0ULL) +
                                 ((curTbuFlips >= prevTbuFlips) ? (curTbuFlips - prevTbuFlips) : 0ULL);
        prevFrames = curFrames;
        prevTbuFlips = curTbuFlips;

        /* 3. Sample 22-ch SoC TSENS every 500 ms + live 2S battery temp */
        if (lastTsensNs == 0ULL || (nowNs - lastTsensNs) >= 500000000ULL) {
            int32_t sc = readSocMaxTempC();
            if (sc > 0) gPmSocMaxC = sc;
            lastTsensNs = nowNs;
        }
        const int32_t socC = gPmSocMaxC;
        const int32_t battC10 = (&xring_batt_temp_c10 != nullptr) ? xring_batt_temp_c10 : 280;

        /* 4. Classify PM V10 Regime (with Schmitt-trigger hysteresis to prevent 30Hz reg=5 ping-pong) */
        const bool screenOff = (__atomic_load_n(&gDisplayBlanked, __ATOMIC_ACQUIRE) != 0u);
        const bool touchBoost = (!screenOff) && (nowNs < touchBoostUntilNs);
        const bool dlBoost = (!screenOff) && (nowNs < dlBoostUntilNs);
        uint32_t regime = kPmRegStaticIdle;
        const bool stayGpuCompute = (lastRegime == kPmRegGpuCompute) && (emaGpuPm >= 200u);
        const bool enterGpuCompute = (emaGpuPm >= 320u) || (rawGpuPm >= 280u && emaGpuPm >= 260u);
        if (screenOff) {
            regime = kPmRegScreenOff;
        } else if (enterGpuCompute || stayGpuCompute) {
            regime = kPmRegGpuCompute;
        } else if (touchBoost || dlBoost || (emaGpuPm >= 140u && dFrames > 0ULL)) {
            regime = kPmRegUiActive;
        } else if (maxCpuBusy >= 260u) {
            regime = (activeClusters >= 2u) ? kPmRegPureCpuMc : kPmRegPureCpu1T;
        } else {
            regime = kPmRegStaticIdle;
        }

        /* 5. Independent Per-Cluster CPU + L3 + GPU + DDR OPP selection */
        uint32_t wantCpu[5] = { 334u, 418u, 691u, 1891u, 239u };
        uint32_t wantGpu = 209u;
        uint32_t wantDdr = 836u;
        uint32_t ddrMax = 9600u;
        bool wantMaliPwroffActive = false; /* false = 800us aggressive shader power-off! */

        if (regime == kPmRegScreenOff) {
            /* All domains at true hardware minimum OPP */
        } else {
            const uint32_t cFloor0 = (regime == kPmRegUiActive) ? 835u  : 334u;
            const uint32_t cFloor1 = (regime == kPmRegUiActive) ? 1018u : 418u;
            const uint32_t cFloor2 = (regime == kPmRegUiActive) ? 1555u : 691u;
            const uint32_t cFloor3 = (regime == kPmRegUiActive) ? 2400u : 1891u;

            const uint32_t cur0 = gVotedCpu[0] ? gVotedCpu[0] : 835u;
            const uint32_t cur1 = gVotedCpu[1] ? gVotedCpu[1] : 1018u;
            const uint32_t cur2 = gVotedCpu[2] ? gVotedCpu[2] : 1555u;
            const uint32_t cur3 = gVotedCpu[3] ? gVotedCpu[3] : 2400u;

            wantCpu[0] = pickOppForBusy(kOppCpu0, 10u, cur0, emaCluster[0], 125u, cFloor0);
            wantCpu[1] = pickOppForBusy(kOppCpu1, 10u, cur1, emaCluster[1], 125u, cFloor1);
            wantCpu[2] = pickOppForBusy(kOppCpu2, 16u, cur2, emaCluster[2], 125u, cFloor2);
            const bool allowX925Turbo = (regime == kPmRegPureCpu1T) && (emaCluster[3] >= 900u) &&
                                        (socC > 0 && socC < 80) && (battC10 < 395);
            wantCpu[3] = pickOppForBusy(kOppCpu3, allowX925Turbo ? 11u : 10u, cur3, emaCluster[3], 125u, cFloor3);

            /* L3 tracks highest active CPU cluster */
            uint32_t l3Floor = (regime == kPmRegUiActive) ? 768u : 239u;
            if (maxCpuBusy >= 700u) l3Floor = 1440u;
            else if (maxCpuBusy >= 400u) l3Floor = 1133u;
            else if (maxCpuBusy >= 180u) l3Floor = 595u;
            wantCpu[4] = pickOppGe(kOppL3, 10u, l3Floor);

            /* GPU strictly tracks real Mali busy % (light Edge repaints stay at 209-334 MHz!) */
            uint32_t gFloor = 209u;
            if (regime == kPmRegGpuCompute) {
                gFloor = 672u;
                wantMaliPwroffActive = true;
            } else if (regime == kPmRegUiActive) {
                gFloor = (dlBoost && dlBoostLevel >= 2u) ? 672u : 442u;
                wantMaliPwroffActive = true;
            }
            const uint32_t curG = gVotedGpu ? gVotedGpu : 334u;
            wantGpu = pickOppForBusy(kOppGpu, 10u, curG, emaGpuPm, 135u, gFloor);
            if (gDvfsTargetMode == 1u && wantGpu > 806u) wantGpu = 806u;

            /* DDR tracks actual memory pressure (GPU compute / multi-core CPU / scanout) */
            if (regime == kPmRegGpuCompute) {
                wantDdr = (emaGpuPm >= 600u) ? 9600u : 6400u;
            } else if (regime == kPmRegPureCpuMc) {
                wantDdr = (maxCpuBusy >= 650u) ? 8533u : 5472u;
            } else if (regime == kPmRegPureCpu1T) {
                wantDdr = (maxCpuBusy >= 750u) ? 6400u : 4200u;
            } else if (regime == kPmRegUiActive) {
                wantDdr = (emaGpuPm >= 200u || maxCpuBusy >= 500u || (dlBoost && dlBoostLevel >= 2u)) ? 6400u : 4200u;
            } else {
                /* STATIC_IDLE: drop to true low-power LPDDR5T (1672 if scanning out, 836 if quiet!) */
                wantDdr = (dFrames > 0ULL) ? 1672u : 836u;
            }
            if (gDvfsTargetMode == 1u && wantDdr > 6400u) wantDdr = 6400u;
        }

        /* 6. Monotonic SoC TSENS + Battery thermal derating (strictly preserves hardware redlines) */
        if (socC >= 95 || battC10 >= 435) {
            if (wantCpu[2] > 1344u) wantCpu[2] = 1344u;
            if (wantCpu[3] > 1891u) wantCpu[3] = 1891u;
            if (wantGpu > 334u) wantGpu = 334u;
            ddrMax = 4200u;
            if (wantDdr > 4200u) wantDdr = 4200u;
        } else if (socC >= 90 || battC10 >= 420) {
            if (wantCpu[2] > 1901u) wantCpu[2] = 1901u;
            if (wantCpu[3] > 2198u) wantCpu[3] = 2198u;
            if (wantGpu > 557u) wantGpu = 557u;
            ddrMax = 6400u;
            if (wantDdr > 6400u) wantDdr = 6400u;
        } else if (socC >= 85 || battC10 >= 400) {
            if (wantCpu[2] > 2544u) wantCpu[2] = 2544u;
            if (wantCpu[3] > 2794u) wantCpu[3] = 2794u;
            if (wantGpu > 806u) wantGpu = 806u;
            ddrMax = 8533u;
            if (wantDdr > 8533u) wantDdr = 8533u;
        }

        /* 7. Toggle Mali MCU shader power-off timer (800 us idle vs 10 ms active) */
        if (&xring_mali_set_pwroff_active != nullptr && xring_mali_ready != 0u) {
            xring_mali_set_pwroff_active(wantMaliPwroffActive);
        }

        const bool regChanged = (regime != lastRegime);
        bool doTransitionLog = false;
        if (regChanged) {
            lastRegime = regime;
            if (transitionLogs < 24u) {
                transitionLogs++;
                doTransitionLog = true;
            }
        }
        commitDvfsDomains(wantCpu, wantGpu, wantDdr, ddrMax, regime, false, doTransitionLog);

        if (!screenOff && (lastTelemetryNs == 0ULL || (nowNs - lastTelemetryNs) >= 5000000000ULL)) {
            lastTelemetryNs = nowNs;
            (void)readLiveDdrMbps(gLpisVoteVa);
            publishPerfPropsToBacklight();
        }
    }
}

static void applyXringDvfs(uint32_t mode)
{
    dvfsEnsureMapped();
    if (!gDvfsWakeLock) gDvfsWakeLock = IOLockAlloc();
    uint32_t preCpu[5] = {};
    sampleAllCpuMhz(preCpu);
    uint32_t preDdr = readLiveDdrMbps(gLpisVoteVa);

    applyDvfsTier((mode >= 2u) ? 2u : 1u, true);

    printf("[JINGHU_DVFS] PRE  cpu=(%u,%u,%u,%u,L3=%u)MHz ddr=%uMbps\n",
           preCpu[0], preCpu[1], preCpu[2], preCpu[3], preCpu[4], preDdr);
    printf("[JINGHU_DVFS] POST cpu=(%u,%u,%u,%u,L3=%u)MHz ddr=%uMbps\n",
           jinghu_dvfs_cpu_mhz[0], jinghu_dvfs_cpu_mhz[1], jinghu_dvfs_cpu_mhz[2],
           jinghu_dvfs_cpu_mhz[3], jinghu_dvfs_cpu_mhz[4], jinghu_dvfs_ddr_mbps);

    uint32_t govEn = 1u;
    (void)PE_parse_boot_argn("jinghu-dvfs-gov", &govEn, sizeof(govEn));
    if (govEn != 0u && !gDvfsGovStarted) {
        gDvfsGovStarted = true;
        thread_t th = nullptr;
        if (kernel_thread_start_priority(jinghuDvfsGovWorker, nullptr, 64, &th) == KERN_SUCCESS && th != nullptr) {
            thread_deallocate(th);
        }
    }
}

/* =========================================================================
 * 3. 6-Worker RT Work-Stealing Write-Combining Fast Framebuffer Copy (Integer-only)
 * ========================================================================= */
constexpr uint32_t kFastFbTotalWorkers = 6u;
constexpr uint32_t kFastFbHelperCount  = kFastFbTotalWorkers - 1u;
constexpr uint32_t kFastFbStrips       = 24u; /* 24 strips (~89 rows / 1.14 MB each) eliminates straggler spikes */

struct FastFbJob {
    uint8_t *dst;
    uint64_t dstStride;
    const uint8_t *src;
    uint64_t srcStride;
    uint32_t width;
    uint32_t height;
    int flushSrc;
};

static IOLock *gFastFbLock = nullptr;
static bool gFastFbInited = false;
static bool gFastFbEnabled = true;
static bool gFastFbJobOpen = false;
static uint32_t gFastFbGen = 0u;
static volatile uint32_t gFastFbNextStrip = 0u;
static volatile uint32_t gFastFbInFlight = 0u;
static FastFbJob gFastFbJob = {};

static inline void fastFbFlushBandPoc(const uint8_t *va, uint64_t len)
{
    if (!va || len == 0ULL) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ULL << ((ctr >> 16) & 0xFU);
    if (line < 16ULL || line > 256ULL) line = 64ULL;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(line - 1ULL);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + static_cast<uintptr_t>(len);
    __asm__ volatile("dsb ish" ::: "memory");
    for (; p < end; p += static_cast<uintptr_t>(line)) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
}

static inline void fastFbCopyRowWc(uint8_t *dst, const uint8_t *src, uint64_t bytes)
{
    uint64_t off = 0ULL;
    if ((((reinterpret_cast<uintptr_t>(dst) | reinterpret_cast<uintptr_t>(src)) & 15ULL) == 0ULL)) {
        for (; off + 64ULL <= bytes; off += 64ULL) {
            uint64_t a, b, c, d, e, f, g, h;
            const uint8_t *sp = src + off;
            uint8_t *dp = dst + off;
            if (off + 576ULL <= bytes) {
                __asm__ volatile("prfm pldl1strm, [%0, #512]" :: "r"(sp));
            }
            __asm__ volatile(
                "ldp %0, %1, [%8, #0]\n\t"
                "ldp %2, %3, [%8, #16]\n\t"
                "ldp %4, %5, [%8, #32]\n\t"
                "ldp %6, %7, [%8, #48]\n\t"
                "stnp %0, %1, [%9, #0]\n\t"
                "stnp %2, %3, [%9, #16]\n\t"
                "stnp %4, %5, [%9, #32]\n\t"
                "stnp %6, %7, [%9, #48]\n\t"
                : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d),
                  "=&r"(e), "=&r"(f), "=&r"(g), "=&r"(h)
                : "r"(sp), "r"(dp)
                : "memory");
        }
    }
    for (; off + 8ULL <= bytes; off += 8ULL) {
        uint64_t v;
        __builtin_memcpy(&v, src + off, 8u);
        __builtin_memcpy(dst + off, &v, 8u);
    }
    for (; off + 4ULL <= bytes; off += 4ULL) {
        uint32_t v;
        __builtin_memcpy(&v, src + off, 4u);
        __builtin_memcpy(dst + off, &v, 4u);
    }
}

static void fastFbRunBand(const FastFbJob &job, uint32_t bandIdx, uint32_t nBands)
{
    const uint32_t base = job.height / nBands;
    const uint32_t rem = job.height % nBands;
    const uint32_t yStart = bandIdx * base + (bandIdx < rem ? bandIdx : rem);
    const uint32_t yCount = base + (bandIdx < rem ? 1u : 0u);
    if (yCount == 0u) return;

    const uint64_t rowBytes = static_cast<uint64_t>(job.width) * 4ULL;
    if (job.flushSrc != 0) {
        const uint64_t bandOff = static_cast<uint64_t>(yStart) * job.srcStride;
        const uint64_t bandLen = static_cast<uint64_t>(yCount - 1u) * job.srcStride + rowBytes;
        fastFbFlushBandPoc(job.src + bandOff, bandLen);
    }
    for (uint32_t r = 0u; r < yCount; ++r) {
        const uint64_t y = static_cast<uint64_t>(yStart + r);
        fastFbCopyRowWc(job.dst + y * job.dstStride,
                        job.src + y * job.srcStride,
                        rowBytes);
    }
    __asm__ volatile("dsb oshst" ::: "memory");
}

static void fastFbHelperThread(void *, wait_result_t)
{
    uint32_t myGen = 0u;
    for (;;) {
        IOLockLock(gFastFbLock);
        while (gFastFbGen == myGen) {
            IOLockSleep(gFastFbLock, &gFastFbGen, THREAD_UNINT);
        }
        myGen = gFastFbGen;
        if (!gFastFbJobOpen) {
            IOLockUnlock(gFastFbLock);
            continue;
        }
        FastFbJob job = gFastFbJob;
        __atomic_add_fetch(&gFastFbInFlight, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(gFastFbLock);

        for (;;) {
            uint32_t s = __atomic_fetch_add(&gFastFbNextStrip, 1u, __ATOMIC_ACQ_REL);
            if (s >= kFastFbStrips) break;
            fastFbRunBand(job, s, kFastFbStrips);
        }
        __asm__ volatile("dsb oshst" ::: "memory");

        if (__atomic_sub_fetch(&gFastFbInFlight, 1u, __ATOMIC_ACQ_REL) == 0u) {
            IOLockLock(gFastFbLock);
            IOLockWakeup(gFastFbLock, const_cast<uint32_t *>(&gFastFbInFlight), false);
            IOLockUnlock(gFastFbLock);
        }
    }
}

static void fastFbLazyInit()
{
    if (gFastFbInited) return;
    gFastFbInited = true;

    unsigned en = 1u;
    PE_parse_boot_argn("jinghu-fast-fb", &en, sizeof(en));
    if (en == 0u) {
        gFastFbEnabled = false;
        printf("[JINGHU_FASTFB] disabled by jinghu-fast-fb=0\n");
        return;
    }

    gFastFbLock = IOLockAlloc();
    if (!gFastFbLock) {
        gFastFbEnabled = false;
        return;
    }

    uint32_t helpers = 0u;
    for (uint32_t i = 0u; i < kFastFbHelperCount; ++i) {
        thread_t th = nullptr;
        if (kernel_thread_start_priority(fastFbHelperThread,
                                         reinterpret_cast<void *>(static_cast<uintptr_t>(i + 1u)),
                                         80,
                                         &th) == KERN_SUCCESS && th != nullptr) {
            thread_deallocate(th);
            ++helpers;
        } else {
            break;
        }
    }
    jinghu_fastfb_workers = 1u + helpers;
    printf("[JINGHU_FASTFB] online: workers=%u (1 caller + %u RT pri=80 helpers, 24 strips, inline dc civac + 64B ldp/stnp WC)\n",
           jinghu_fastfb_workers, helpers);
}

} // namespace

/* =========================================================================
 * 4. Native macOS 27.3 OLED Brightness Service (AppleARMBacklight impersonation)
 * ========================================================================= */
class JinghuOledBacklight : public IOService {
    OSDeclareDefaultStructors(JinghuOledBacklight)

    IOWorkLoop *loop_ = nullptr;
    IOTimerEventSource *reqTimer_ = nullptr;
    IOTimerEventSource *attachTimer_ = nullptr;
    uint16_t level_ = kDbvDefault;
    uint16_t lastBrightLevel_ = kDbvDefault;
    uint32_t retryCount_ = 0u;
    bool published_ = false;
    bool displayOff_ = false;
    volatile uint32_t displayOffFlag_ = 0u;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static inline volatile uint32_t gPendingReq = 0u; /* bit31=pending, bit30=forceBlank, bits[15:0]=dbv */

    static bool impersonate()
    {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
    }

    void publishCalibration()
    {
        const uint32_t lmax1616 = kNitsMax << 16;
        setProperty("LminProduct", kNitsMin, 32u);
        setProperty("LmidProduct", kNitsMid, 32u);
        if (OSData *d = OSData::withBytes(&lmax1616, sizeof(lmax1616))) {
            setProperty("LmaxProduct", d);
            d->release();
        }
        if (OSData *tbl = OSData::withBytes(kOledMarketingTable, sizeof(kOledMarketingTable))) {
            setProperty("backlight-marketing-table", tbl);
            tbl->release();
        }
        if (OSDictionary *cal = OSDictionary::withCapacity(6u)) {
            struct Field { const char *k; uint32_t v; };
            const Field fields[6] = {
                { "lMinProduct", static_cast<uint32_t>(kOledMarketingTable[0]) },
                { "lMidProduct", static_cast<uint32_t>(kOledMarketingTable[9]) },
                { "lMaxProduct", static_cast<uint32_t>(kOledMarketingTable[16]) },
                { "lMinPanel",   static_cast<uint32_t>(kOledMarketingTable[0]) },
                { "lMidPanel",   static_cast<uint32_t>(kOledMarketingTable[9]) },
                { "lMaxPanel",   static_cast<uint32_t>(kOledMarketingTable[16]) },
            };
            for (const auto &f : fields) {
                if (OSNumber *n = OSNumber::withNumber(f.v, 32u)) {
                    cal->setObject(f.k, n);
                    n->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
    }

    void publishLevel(uint16_t dbv)
    {
        auto makeRange = [](uint32_t minV, uint32_t maxV, uint32_t curV) -> OSDictionary * {
            OSDictionary *d = OSDictionary::withCapacity(3u);
            if (!d) return nullptr;
            if (OSNumber *n = OSNumber::withNumber(minV, 32u)) { d->setObject("min", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(maxV, 32u)) { d->setObject("max", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(curV, 32u)) { d->setObject("value", n); n->release(); }
            return d;
        };
        if (OSDictionary *params = OSDictionary::withCapacity(2u)) {
            if (OSDictionary *br = makeRange(0u, kDbvMax, dbv)) {
                params->setObject("brightness", br);
                br->release();
            }
            if (OSDictionary *mn = makeRange(kMilliNitsMin, kMilliNitsMax, dbvToMilliNits(dbv))) {
                params->setObject("BrightnessMilliNits", mn);
                mn->release();
            }
            setProperty("IODisplayParameters", params);
            params->release();
        }
    }

    void tryPublish()
    {
        if (published_) return;

        uint32_t control = 1u;
        PE_parse_boot_argn("backlight-control", &control, sizeof(control));
        if (control == 1u) {
            if (!impersonate()) {
                if (++retryCount_ < 40u && attachTimer_) {
                    attachTimer_->setTimeoutMS(250);
                    return;
                }
                printf("[JINGHU_BL] WARN: AppleARMBacklight metaclass unavailable after %u tries; omitting backlight-control\n",
                       retryCount_);
                jinghu_bl_stage = 2u;
            } else {
                setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
                setProperty("backlight-control", kOSBooleanTrue);
                const uint8_t force = 1u;
                if (OSData *fd = OSData::withBytes(&force, sizeof(force))) {
                    setProperty("force-brightness-control", fd);
                    fd->release();
                }
                jinghu_bl_stage = 4u;
            }
        } else {
            jinghu_bl_stage = 3u;
        }

        published_ = true;
        setName("backlight");
        publishCalibration();
        publishLevel(level_);
        registerService();

        int r0 = -99, r1 = -99;
        bool ok = oledApplyDbv(level_, &r0, &r1);
        printf("[JINGHU_BL] published stage=%u impersonated=%u init_dbv=0x%04x (%u mNits) dsi_rc=(%d,%d) ok=%u\n",
               jinghu_bl_stage, gImpersonating ? 1u : 0u, level_, dbvToMilliNits(level_), r0, r1, ok ? 1u : 0u);
    }

    static void attachTimerFired(OSObject *owner, IOTimerEventSource *)
    {
        JinghuOledBacklight *self = static_cast<JinghuOledBacklight *>(owner);
        if (self) self->tryPublish();
    }

    static void reqTimerFired(OSObject *owner, IOTimerEventSource *)
    {
        JinghuOledBacklight *self = static_cast<JinghuOledBacklight *>(owner);
        if (!self) return;
        uint32_t pending = __atomic_exchange_n(&gPendingReq, 0u, __ATOMIC_ACQUIRE);
        if ((pending & 0x80000000u) == 0u) return;
        const bool forceBlank = (pending & 0x40000000u) != 0u;
        uint16_t target = static_cast<uint16_t>(pending & 0xFFFFu);
        if (!forceBlank && target < kDbvMin) {
            target = kDbvMin;
        }
        if (forceBlank) {
            self->displayOff_ = (target == 0u);
        } else {
            self->level_ = target;
            if (target >= 0x0040u) {
                self->lastBrightLevel_ = target;
            }
            if (self->displayOff_ || __atomic_load_n(&gLidBlanked, __ATOMIC_ACQUIRE) != 0u) return;
        }
        int r0 = -99, r1 = -99;
        bool ok = oledApplyDbv(target, &r0, &r1);
        uint32_t cnt = jinghu_bl_reqs;
        if (cnt <= 16u || (cnt % 32u) == 0u || !ok || forceBlank) {
            printf("[JINGHU_BL] set #%u dbv=0x%04x (%u mNits) blank=%u rc=(%d,%d)\n",
                   cnt, target, dbvToMilliNits(target), forceBlank ? 1u : 0u, r0, r1);
        }
    }

public:
    void setDisplayPower(bool on)
    {
        const bool wantOff = !on;
        /* NativeLegacyDisplay notifies on every frame: only actuate on real power-state transitions! */
        if (wantOff == __atomic_load_n(&displayOffFlag_, __ATOMIC_ACQUIRE)) {
            return;
        }
        __atomic_store_n(&displayOffFlag_, wantOff ? 1u : 0u, __ATOMIC_RELEASE);
        uint16_t restore = level_;
        if (on && restore < 0x0040u && lastBrightLevel_ >= 0x0040u) {
            restore = lastBrightLevel_;
            level_ = restore;
        }
        uint16_t hw = on ? (restore < kDbvMin ? kDbvMin : restore) : 0u;
        __atomic_store_n(&gPendingReq, 0xC0000000u | static_cast<uint32_t>(hw), __ATOMIC_RELEASE);
        if (reqTimer_) {
            reqTimer_->setTimeoutUS(1);
        }
    }
    bool startBacklight()
    {
        loop_ = IOWorkLoop::workLoop();
        reqTimer_ = IOTimerEventSource::timerEventSource(this, &JinghuOledBacklight::reqTimerFired);
        attachTimer_ = IOTimerEventSource::timerEventSource(this, &JinghuOledBacklight::attachTimerFired);
        if (!loop_ || !reqTimer_ || !attachTimer_) return false;
        if (loop_->addEventSource(reqTimer_) != kIOReturnSuccess ||
            loop_->addEventSource(attachTimer_) != kIOReturnSuccess) {
            return false;
        }
        jinghu_bl_stage = 1u;
        attachTimer_->setTimeoutMS(50);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;

        uint16_t target = level_;
        bool hasReq = false;

        /* Strictly ignore CoreBrightness async DisplayBrightness float telemetry dict
         * (prevents Wave 2.2 stuck-dim bug; real AppleARMBacklight never actuates on it). */
        if (OSNumber *nitsObj = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            const uint32_t bits = nitsObj->numberOfBits();
            uint32_t milliNits = 0u;
            if (bits == 31u || bits == 63u) {
                /* Float32/Float64 OSNumber: unsigned32BitValue returns truncated integer nits */
                uint32_t wholeNits = nitsObj->unsigned32BitValue();
                if (wholeNits > kNitsMax) wholeNits = kNitsMax;
                milliNits = wholeNits * 1000u;
            } else {
                int32_t fixed1616 = static_cast<int32_t>(nitsObj->unsigned32BitValue());
                if (fixed1616 <= 0) {
                    milliNits = 0u;
                } else {
                    milliNits = static_cast<uint32_t>((static_cast<uint64_t>(fixed1616) * 1000ULL) >> 16);
                }
            }
            /* Never turn off OLED emission from the macOS brightness slider:
             * 0% slider stays at kDbvMin (0x000F, 2 nits dim-readable), matching AppleARMBacklight. */
            target = milliNitsToDbv(milliNits);
            if (target < kDbvMin) target = kDbvMin;
            hasReq = true;
        } else if (OSNumber *brObj = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            int32_t raw = static_cast<int32_t>(brObj->unsigned32BitValue());
            if (raw <= kDbvMin) target = kDbvMin;
            else if (raw > kDbvMax) target = kDbvMax;
            else target = static_cast<uint16_t>(raw);
            hasReq = true;
        }

        if (!hasReq) {
            return kIOReturnSuccess;
        }

        /* When macOS switches refresh rate (120/90/60 Hz), CoreBrightness momentarily sends a
         * default 50% (400 nits / dbv ~0x0ffd) reset upon IOMFB refresh-property reconfiguration.
         * Ignore that spurious reset within 1000 ms of a refresh switch so user brightness stays intact. */
        uint64_t swAbs = __atomic_load_n(&gLastRefreshSwitchAbs, __ATOMIC_ACQUIRE);
        if (swAbs != 0ULL) {
            uint64_t nowAbs = mach_absolute_time();
            uint64_t dtNs = 0ULL;
            if (nowAbs >= swAbs) {
                absolutetime_to_nanoseconds(nowAbs - swAbs, &dtNs);
            }
            if (dtNs < 1000000000ULL) {
                const uint32_t reqMn = dbvToMilliNits(target);
                const uint32_t curMn = dbvToMilliNits(level_);
                if (reqMn >= 395000u && reqMn <= 405000u &&
                    (curMn < 380000u || curMn > 420000u)) {
                    publishLevel(level_);
                    printf("[JINGHU_BL] ignored mode-switch default reset (req=0x%04x, kept=0x%04x, dt=%llums)\n",
                           target, level_, static_cast<unsigned long long>(dtNs / 1000000ULL));
                    return kIOReturnSuccess;
                }
            }
        }

        __atomic_add_fetch(&jinghu_bl_reqs, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gPendingReq, 0x80000000u | static_cast<uint32_t>(target), __ATOMIC_RELEASE);
        if (reqTimer_) {
            reqTimer_->setTimeoutUS(1);
        }
        publishLevel(target);
        return kIOReturnSuccess;
    }
};

#if __has_feature(ptrauth_calls)
JinghuOledBacklight::MetaClass JinghuOledBacklight::gMetaClass;
const OSMetaClass * const JinghuOledBacklight::metaClass = &JinghuOledBacklight::gMetaClass;
const OSMetaClass * const JinghuOledBacklight::superClass = &IOService::gMetaClass;
JinghuOledBacklight::JinghuOledBacklight(const OSMetaClass *meta) : IOService(meta) {}
JinghuOledBacklight::~JinghuOledBacklight() {}
const OSMetaClass *JinghuOledBacklight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(JinghuOledBacklight, IOService, )
OSDefineDefaultStructors(JinghuOledBacklight, IOService)
#else
OSDefineMetaClassAndStructors(JinghuOledBacklight, IOService)
#endif

static JinghuOledBacklight *gOledBacklight = nullptr;

namespace {
static void publishPerfPropsToBacklight()
{
    if (!gOledBacklight) return;
    char buf[320] = {};
    const uint64_t mirq = (&xring_mali_job_irq_count != nullptr) ? xring_mali_job_irq_count : 0ULL;
    const uint64_t mwake = (&xring_mali_irq_wakes != nullptr) ? xring_mali_irq_wakes : 0ULL;
    const uint32_t mstorm = (&xring_mali_irq_storm_trips != nullptr) ? xring_mali_irq_storm_trips : 0u;
    const uint32_t mtpc = (&xring_mali_tpc_applied != nullptr) ? xring_mali_tpc_applied : 0u;
    const uint64_t tbuF = (&jinghu_dpu_tbu_flips != nullptr) ? jinghu_dpu_tbu_flips : 0ULL;
    const uint64_t tbuH = (&jinghu_dpu_tbu_hits != nullptr) ? jinghu_dpu_tbu_hits : 0ULL;
    const uint64_t tbuM = (&jinghu_dpu_tbu_misses != nullptr) ? jinghu_dpu_tbu_misses : 0ULL;
    const uint64_t tbuSk = (&jinghu_dpu_tbu_skips != nullptr) ? jinghu_dpu_tbu_skips : 0ULL;
    const uint64_t tbuCo = (&jinghu_dpu_tbu_coalesced != nullptr) ? jinghu_dpu_tbu_coalesced : 0ULL;
    const uint64_t dVg = (&jinghu_dpu_vsync_guards != nullptr) ? jinghu_dpu_vsync_guards : 0ULL;
    const uint32_t tbuE = (&jinghu_dpu_tbu_faults != nullptr) ? jinghu_dpu_tbu_faults : 0u;
    const uint32_t tbuDbg = (&jinghu_dpu_tbu_fault_dbg != nullptr) ? jinghu_dpu_tbu_fault_dbg : 0u;
    const uint32_t tbuSt = (&jinghu_dpu_tbu_fault_st != nullptr) ? jinghu_dpu_tbu_fault_st : 0u;
    const uint64_t dIrq = (&jinghu_dpu_irq_count != nullptr) ? jinghu_dpu_irq_count : 0ULL;
    const uint64_t mDirty = (&xring_mali_dirty_sync_calls != nullptr) ? xring_mali_dirty_sync_calls : 0ULL;
    const uint64_t mSeed = (&xring_mali_seed_skips != nullptr) ? xring_mali_seed_skips : 0ULL;
    const uint64_t mFb = (&xring_mali_fallback_sync_bos != nullptr) ? xring_mali_fallback_sync_bos : 0ULL;
    const uint64_t mPwroff = (&xring_mali_pwroff_updates != nullptr) ? xring_mali_pwroff_updates : 0ULL;
    snprintf(buf, sizeof(buf), "j=%llu w=%llu s=%u tpc=%u ms=%llu/%llu/%llu tbu=%llu(%llu/%llu,sk%llu,co%llu,vg%llu,e%u/%x/%x,di=%llu) pm=R%u/c%u,%u,%u,%u/g%u/d%u/u%u,%u/s%dC/po%llu t=%u",
             static_cast<unsigned long long>(mirq), static_cast<unsigned long long>(mwake),
             mstorm, mtpc,
             static_cast<unsigned long long>(mDirty), static_cast<unsigned long long>(mSeed),
             static_cast<unsigned long long>(mFb),
             static_cast<unsigned long long>(tbuF), static_cast<unsigned long long>(tbuH),
             static_cast<unsigned long long>(tbuM),
             static_cast<unsigned long long>(tbuSk), static_cast<unsigned long long>(tbuCo),
             static_cast<unsigned long long>(dVg),
             tbuE, tbuDbg, tbuSt, static_cast<unsigned long long>(dIrq),
             gPmRegime, gVotedCpu[0], gVotedCpu[1], gVotedCpu[2], gVotedCpu[3],
             gVotedGpu, jinghu_dvfs_ddr_mbps, gPmLastCpuBusyMax, gPmLastGpuBusyPm, gPmSocMaxC,
             static_cast<unsigned long long>(mPwroff), gActiveDvfsTier);
    gOledBacklight->setProperty("jinghu-dpu-ro", gDpuRoStr);
    gOledBacklight->setProperty("jinghu-perf-diag", buf);
    {
        static uint32_t lastDlMinMarginUs = 0u;
        char xbuf[256] = {};
        const uint64_t upm = (&jinghu_sched_v3_df_upmig_cnt != nullptr) ? jinghu_sched_v3_df_upmig_cnt : 0ULL;
        const uint64_t ebk = (&jinghu_sched_v3_e_block_cnt != nullptr) ? jinghu_sched_v3_e_block_cnt : 0ULL;
        const uint64_t a7l = (&jinghu_sched_v3_a725l_hints != nullptr) ? jinghu_sched_v3_a725l_hints : 0ULL;
        const uint64_t rot = (&jinghu_sched_v3_p_rot_cnt != nullptr) ? jinghu_sched_v3_p_rot_cnt : 0ULL;
        const uint64_t up  = (&jinghu_vm_unnest_prot_skips != nullptr) ? jinghu_vm_unnest_prot_skips : 0ULL;
        const uint64_t ub  = (&jinghu_vm_unnest_beh_skips != nullptr) ? jinghu_vm_unnest_beh_skips : 0ULL;
        const uint64_t ui  = (&jinghu_vm_unnest_inh_skips != nullptr) ? jinghu_vm_unnest_inh_skips : 0ULL;
        const uint64_t dok = (&jinghu_dl_v3_ok != nullptr) ? jinghu_dl_v3_ok : 0ULL;
        const uint64_t dlt = (&jinghu_dl_v3_late != nullptr) ? jinghu_dl_v3_late : 0ULL;
        const uint64_t dms = (&jinghu_dl_v3_miss != nullptr) ? jinghu_dl_v3_miss : 0ULL;
        const uint64_t dhw = (&jinghu_dl_v3_hw_used != nullptr) ? jinghu_dl_v3_hw_used : 0ULL;
        const uint32_t dmin = (&jinghu_dl_v3_min_margin_us != nullptr)
            ? __atomic_exchange_n(&jinghu_dl_v3_min_margin_us, 0u, __ATOMIC_ACQ_REL) : 0u;
        if (dmin > 0u) lastDlMinMarginUs = dmin;
        const uint32_t dper = (&jinghu_dl_v3_period_us != nullptr) ? jinghu_dl_v3_period_us : 0u;
        snprintf(xbuf, sizeof(xbuf), "v3(up=%llu,eb=%llu,a7l=%llu,rot=%llu) unnest(p=%llu,b=%llu,i=%llu) dl=v3(%llu/%llu/%llu,hw=%llu,m=%u,p=%u)",
                 static_cast<unsigned long long>(upm), static_cast<unsigned long long>(ebk),
                 static_cast<unsigned long long>(a7l), static_cast<unsigned long long>(rot),
                 static_cast<unsigned long long>(up), static_cast<unsigned long long>(ub),
                 static_cast<unsigned long long>(ui),
                 static_cast<unsigned long long>(dok), static_cast<unsigned long long>(dlt),
                 static_cast<unsigned long long>(dms), static_cast<unsigned long long>(dhw),
                 lastDlMinMarginUs, dper);
        gOledBacklight->setProperty("jinghu-xnu-v3", xbuf);
    }
    if (&jinghu_stylus_diag_str != nullptr && jinghu_stylus_diag_str[0] != '\0') {
        gOledBacklight->setProperty("jinghu-stylus-diag", jinghu_stylus_diag_str);
    }
    if (&jinghu_stylus_raw_str != nullptr && jinghu_stylus_raw_str[0] != '\0') {
        gOledBacklight->setProperty("jinghu-stylus-raw", jinghu_stylus_raw_str);
    }
}
} // namespace

/* =========================================================================
 * 5. Public C Entry Points (called from LegacyDisplayProbe / NativeLegacyDisplay / JinghuSourceStorage)
 * ========================================================================= */
extern "C" void sheng_cpufreq_probe(void)
{
    if (gDvfsStarted) return;
    gDvfsStarted = true;

    /* Default to xdvfs=2 (sustainable high perf: CPU 1.6/1.89/3.04/3.40 GHz, GPU 960 MHz, LPDDR5T-8533).
     * Boot-arg xdvfs=0 disables DVFS cleanly; xdvfs=1 safe; xdvfs=3 turbo (GPU 1075 / DDR 9600). */
    uint32_t mode = 2u;
    (void)PE_parse_boot_argn("xdvfs", &mode, sizeof(mode));
    gDvfsTargetMode = mode;
    if (mode == 0u) {
        printf("[JINGHU_DVFS] disabled by xdvfs=0\n");
        return;
    }
    applyXringDvfs(mode);
}

extern "C" void jinghu_dvfs_poll_mali(void)
{
    if (gDvfsTargetMode == 0u || gGpuPostVoted || xring_mali_ready == 0u) {
        return;
    }
    gGpuPostVoted = true;
    dvfsEnsureMapped();
    if (!gCpuVoteVa) return;
    const uint32_t tgtGpu = gVotedGpu ? gVotedGpu : 442u;
    uint32_t rbg = writeCpuArbDmd(gCpuVoteVa, 6u, tgtGpu);
    jinghu_dvfs_gpu_post_voted = rbg;
    printf("[JINGHU_DVFS] GPU_POST_PWR reg=%u tgt=%uMHz rb=%uMHz\n", gPmRegime, tgtGpu, rbg);
}

extern "C" void jinghu_dvfs_touch_kick(void)
{
    if (!gDvfsWakeLock) return;
    if (__atomic_load_n(&gDisplayBlanked, __ATOMIC_ACQUIRE) != 0u) return;
    if (__atomic_exchange_n(&gDvfsTouchKick, 1u, __ATOMIC_ACQ_REL) == 0u) {
        IOLockLock(gDvfsWakeLock);
        IOLockWakeup(gDvfsWakeLock, const_cast<uint32_t *>(&gDvfsTouchKick), true);
        IOLockUnlock(gDvfsWakeLock);
    }
}

extern "C" void jinghu_dvfs_activity_kick(void)
{
    /* PM V10: NEVER wake or forge a turbo boost from passive Mali/DPU submits!
     * Real 32ms/64ms recount+Mali busy% sampling + instant touch_kick handles all bursts cleanly
     * without letting background 100 FPS browser animations wake the governor or pin Turbo. */
}

extern "C" void jinghu_oled_set_refresh(uint32_t hz)
{
    if (hz != 60u && hz != 90u && hz != 120u) return;
    if (jinghu_oled_hz == hz) return;
    oledApplyRefresh(hz);
}

extern "C" void sheng_backlight_display(bool on)
{
    /* Never let WindowServer per-frame swap callbacks unblank a Hall lid-closed OLED! */
    if (on && __atomic_load_n(&gLidBlanked, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    const bool wasBlank = (__atomic_load_n(&gDisplayBlanked, __ATOMIC_ACQUIRE) != 0u);
    __atomic_store_n(&gDisplayBlanked, on ? 0u : 1u, __ATOMIC_RELEASE);
    if (wasBlank != !on && &jinghu_dpu_invalidate_latch != nullptr) {
        jinghu_dpu_invalidate_latch();
    }
    if (gOledBacklight) {
        gOledBacklight->setDisplayPower(on);
    }
    if (on && wasBlank) {
        /* Immediately boost out of Tier 0 (384MHz GPU / 3200 DDR) so unlock/wake has zero stutter! */
        jinghu_dvfs_touch_kick();
    }
}

extern "C" void jinghu_backlight_set_lid_blank(uint32_t blank)
{
    const bool isBlank = (blank != 0u);
    __atomic_store_n(&gLidBlanked, isBlank ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayBlanked, isBlank ? 1u : 0u, __ATOMIC_RELEASE);
    if (&jinghu_dpu_invalidate_latch != nullptr) {
        jinghu_dpu_invalidate_latch();
    }
    if (gOledBacklight) {
        gOledBacklight->setDisplayPower(!isBlank);
    }
    if (!isBlank) {
        jinghu_dvfs_touch_kick();
    }
}

extern "C" uint32_t jinghu_backlight_is_lid_blank(void)
{
    return __atomic_load_n(&gLidBlanked, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t jinghu_backlight_is_display_blank(void)
{
    return __atomic_load_n(&gDisplayBlanked, __ATOMIC_ACQUIRE);
}

extern "C" void sheng_backlight_probe(void)
{
    /* 0. Read-only DPU 0xE7000000 telemetry probe (ZERO writes!) for Boot 61 RCH9 TBU zero-copy plan */
    {
        vm_offset_t dpuVa = ml_io_map(static_cast<vm_offset_t>(0xE7000000ULL), 0x14000u);
        if (dpuVa) {
            volatile uint8_t *dpu = reinterpret_cast<volatile uint8_t *>(dpuVa);
            const uint32_t sc0Ctl   = mmioRd32(dpu, 0x0300u);
            const uint32_t sc0CfgEn = mmioRd32(dpu, 0x0304u);
            const uint32_t sc0Updt  = mmioRd32(dpu, 0x0308u);
            const uint32_t onlMsk   = mmioRd32(dpu, 0x0700u);
            const uint32_t onlIntS  = mmioRd32(dpu, 0x0724u);
            const uint32_t onlRaw0  = mmioRd32(dpu, 0x0748u);
            const uint32_t r9BaseLo = mmioRd32(dpu, 0x13034u);
            const uint32_t r9BaseHi = mmioRd32(dpu, 0x13038u);
            const uint32_t r9TbuEn  = mmioRd32(dpu, 0x13100u);
            const uint32_t r9TbuUpd = mmioRd32(dpu, 0x13134u);
            IOSleep(20);
            const uint32_t onlRaw1  = mmioRd32(dpu, 0x0748u);
            snprintf(gDpuRoStr, sizeof(gDpuRoStr),
                     "sc0=%08x/%08x/%08x onl=%08x/%08x/%08x->%08x r9=%x_%08x tbu=%x/%x",
                     sc0Ctl, sc0CfgEn, sc0Updt, onlMsk, onlIntS, onlRaw0, onlRaw1,
                     r9BaseHi, r9BaseLo, r9TbuEn, r9TbuUpd);
            printf("[JINGHU_DPU_RO] %s\n", gDpuRoStr);
        }
    }

    /* 1. Switch Xiaomi Pad 7 Ultra o80 Dual-DSI OLED to native 120 Hz (or vsync boot-arg). */
    uint32_t targetHz = 120u;
    (void)PE_parse_boot_argn("vsync", &targetHz, sizeof(targetHz));
    uint32_t oledOverride = 1u;
    (void)PE_parse_boot_argn("jinghu-oled-hz", &oledOverride, sizeof(oledOverride));
    if (oledOverride != 0u) {
        if (oledOverride == 60u || oledOverride == 90u || oledOverride == 120u) {
            targetHz = oledOverride;
        }
        if (targetHz != 60u && targetHz != 90u && targetHz != 120u) {
            targetHz = 120u;
        }
        oledApplyRefresh(targetHz);
    }

    /* 2. Bring up native macOS 27.3 AppleARMBacklight OLED brightness slider. */
    if (gOledBacklight != nullptr) return;
    uint32_t blEn = 1u;
    (void)PE_parse_boot_argn("jinghu-backlight", &blEn, sizeof(blEn));
    if (blEn == 0u) {
        printf("[JINGHU_BL] disabled by jinghu-backlight=0\n");
        return;
    }

    JinghuOledBacklight *bl = OSTypeAlloc(JinghuOledBacklight);
    if (!bl || !bl->init() || !bl->attach(IOService::getPlatform()) || !bl->startBacklight()) {
        if (bl) bl->release();
        printf("[JINGHU_BL] FAIL: service init/start failed\n");
        return;
    }
    gOledBacklight = bl;
    publishPerfPropsToBacklight();
}

extern "C" int jinghu_fastfb_copy(volatile void *dst, uint64_t dstBytes, uint64_t dstStride,
                                  const void *src, uint64_t srcBytes, uint64_t srcStride,
                                  uint32_t width, uint32_t height, int flushSrc)
{
    fastFbLazyInit();
    if (!gFastFbEnabled || !dst || !src || width == 0u || height == 0u) return 0;

    const uint64_t rowBytes = static_cast<uint64_t>(width) * 4ULL;
    if (dstStride < rowBytes || srcStride < rowBytes) return 0;
    const uint64_t dstNeed = dstStride * static_cast<uint64_t>(height - 1u) + rowBytes;
    const uint64_t srcNeed = srcStride * static_cast<uint64_t>(height - 1u) + rowBytes;
    if (dstBytes < dstNeed || srcBytes < srcNeed) return 0;

    uint64_t t0 = 0, t1 = 0, freq = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t0));

    FastFbJob job = {
        reinterpret_cast<uint8_t *>(const_cast<void *>(dst)),
        dstStride,
        reinterpret_cast<const uint8_t *>(src),
        srcStride,
        width,
        height,
        flushSrc
    };

    const uint32_t totalW = jinghu_fastfb_workers;
    if (totalW <= 1u || height < kFastFbStrips * 2u) {
        fastFbRunBand(job, 0u, 1u);
    } else {
        IOLockLock(gFastFbLock);
        gFastFbJob = job;
        __atomic_store_n(&gFastFbNextStrip, 0u, __ATOMIC_RELEASE);
        gFastFbJobOpen = true;
        ++gFastFbGen;
        IOLockWakeup(gFastFbLock, &gFastFbGen, false);
        IOLockUnlock(gFastFbLock);

        /* Work-stealing loop on caller thread alongside up to 3 helper threads. */
        for (;;) {
            uint32_t s = __atomic_fetch_add(&gFastFbNextStrip, 1u, __ATOMIC_ACQ_REL);
            if (s >= kFastFbStrips) break;
            fastFbRunBand(job, s, kFastFbStrips);
        }
        __asm__ volatile("dsb oshst" ::: "memory");

        /* Close job immediately so late-waking helpers skip without touching src/dst;
         * wait ONLY for helpers actively executing a strip (~0.25 ms max). */
        IOLockLock(gFastFbLock);
        gFastFbJobOpen = false;
        while (__atomic_load_n(&gFastFbInFlight, __ATOMIC_ACQUIRE) != 0u) {
            IOLockSleep(gFastFbLock, const_cast<uint32_t *>(&gFastFbInFlight), THREAD_UNINT);
        }
        IOLockUnlock(gFastFbLock);
    }

    __asm__ volatile("dsb sy\n\tisb\n\tmrs %0, cntpct_el0\n\tmrs %1, cntfrq_el0" : "=r"(t1), "=r"(freq));
    uint64_t us = freq ? ((t1 - t0) * 1000000ULL) / freq : 0ULL;
    jinghu_fastfb_last_us = us;
    __atomic_add_fetch(&jinghu_fastfb_frames, 1ULL, __ATOMIC_RELAXED);
    return 1;
}
