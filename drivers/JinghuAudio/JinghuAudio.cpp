// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuAudio.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * macOS 27.3 Full 8-Speaker CoreAudio Engine (HiFi5 ADSP + 4x CS35L43 + 4x CS35L45 + Cirrus Halo DSP).
 *
 * Bridges UniXNU's ShengAudioService (ShengAudio IOService + ShengAudio.driver HAL Plug-In)
 * directly to the verified XRING O1 8-speaker hardware pipeline (O1-WoA-Drivers/o1audio_smartpa.h
 * & o1audio_halodsp.h):
 *   - PMIC MLDO7 (1.8V VA) via serialized SPMI Ch1 (0x0A18..0x0A1B)
 *   - PERI_CRG I2C0/I2C1 (< 0x800 PRJ-060 safe) + PERI_IOM + LPIS_IOM (I2S7/I2S8)
 *   - All 8 Cirrus SmartPAs on I2C0 (0x40/0x41 CS35L43, 0x30/0x31 CS35L45) &
 *                              I2C1 (0x42/0x43 CS35L43, 0x32/0x33 CS35L45)
 *   - Stock Cirrus Halo Core DSP firmware + per-speaker tuning + delta-music + factory ReDC
 *     calibration embedded via AudioFwBlob.S (.incbin):
 *       * Strictly fail-closed per chip: CS35L45 tweeters ONLY unmute when HALO_STATE==2 &
 *         DACPCM1=DSP_TX1 (0x32) are verified from live silicon.
 *       * When pa_dsp_mask != 0, unlocks stock protected 0.0 dB / 19 dBV / 4000 mA across all
 *         verified PAs (matching WoA o1audio.sys); otherwise falls back to -15 dB / Gain=6 woofer-only.
 *   - HiFi5 ADSP via VoteMng (0xE0106000) + LPIS_ACTRL (0xE1508000) + PERI_IPC1_NS (0xEC011000)
 *     + ADSP MBX (0x49280000) + ADSP PCM DMA (0x60000000, Normal Non-Cacheable).
 */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSSharedPtr.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "ShengAudioAbi.h"

#ifndef _Static_assert
#define _Static_assert static_assert
#endif
#include "o1audio_smartpa.h"

/* Lightweight C++ declarations for O1HaloDspInfo & jinghu_halo_boot_one_pa (compiled as C11 in JinghuHaloDsp.c) */
#define O1HALO_I2C_BURST_MAX             60u
#define O1HALO_MAX_ALGS                  48u
#define CS35L43_DSP_PROTECTED_GAIN       18u

typedef struct {
    uint32_t id;
    uint32_t xm_base;
    uint32_t ym_base;
} O1HaloAlgEntry;

typedef struct {
    uint32_t       fw_id;
    uint32_t       fw_ver;
    uint32_t       n_algs;
    uint32_t       halo_state;
    uint32_t       audio_state;
    uint32_t       cspl_state;
    uint32_t       mbox_sts;
    uint32_t       cal_r;
    uint32_t       blocks_written;
    uint32_t       dbg_ccm;
    uint32_t       dbg_scr1;
    uint32_t       dbg_vio;
    uint8_t        booted;
    uint8_t        running;
    uint8_t        tuned;
    uint8_t        cal_applied;
    O1HaloAlgEntry algs[O1HALO_MAX_ALGS];
} O1HaloDspInfo;

static inline uint32_t o1halo_rd_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
O1AudStatus jinghu_halo_boot_one_pa(
    const O1AudOps *ops, O1AudState *st, uint32_t pa_idx,
    const uint8_t *wmfw, uint32_t wmfw_len,
    const uint8_t *bin1, uint32_t bin1_len,
    const uint8_t *bin2, uint32_t bin2_len,
    uint32_t cal_r, O1HaloDspInfo *info);
int printf(const char *fmt, ...);
extern processor_t cpu_to_processor(int cpu);
extern processor_t thread_bind(processor_t processor);
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
                                           integer_t priority, thread_t *new_thread) __attribute__((weak_import));
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);
void native_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void sheng_audio_service_start(void);
extern volatile int32_t native_audio_service[8];

/* Embedded stock jinghu Halo DSP firmware & per-speaker tuning blobs (AudioFwBlob.S) */
extern const uint8_t jinghu_fw_crus_calr[];        extern const uint32_t jinghu_fw_crus_calr_sz;
extern const uint8_t jinghu_fw_cs35l43_wmfw[];     extern const uint32_t jinghu_fw_cs35l43_wmfw_sz;
extern const uint8_t jinghu_fw_cs35l45_wmfw[];     extern const uint32_t jinghu_fw_cs35l45_wmfw_sz;
extern const uint8_t jinghu_fw_wul_bin[];          extern const uint32_t jinghu_fw_wul_bin_sz;
extern const uint8_t jinghu_fw_wur_bin[];          extern const uint32_t jinghu_fw_wur_bin_sz;
extern const uint8_t jinghu_fw_wdl_bin[];          extern const uint32_t jinghu_fw_wdl_bin_sz;
extern const uint8_t jinghu_fw_wdr_bin[];          extern const uint32_t jinghu_fw_wdr_bin_sz;
extern const uint8_t jinghu_fw_tul_bin[];          extern const uint32_t jinghu_fw_tul_bin_sz;
extern const uint8_t jinghu_fw_tur_bin[];          extern const uint32_t jinghu_fw_tur_bin_sz;
extern const uint8_t jinghu_fw_tdl_bin[];          extern const uint32_t jinghu_fw_tdl_bin_sz;
extern const uint8_t jinghu_fw_tdr_bin[];          extern const uint32_t jinghu_fw_tdr_bin_sz;
extern const uint8_t jinghu_fw_tul_delta[];        extern const uint32_t jinghu_fw_tul_delta_sz;
extern const uint8_t jinghu_fw_tur_delta[];        extern const uint32_t jinghu_fw_tur_delta_sz;
extern const uint8_t jinghu_fw_tdl_delta[];        extern const uint32_t jinghu_fw_tdl_delta_sz;
extern const uint8_t jinghu_fw_tdr_delta[];        extern const uint32_t jinghu_fw_tdr_delta_sz;

volatile uint32_t jinghu_audio_stage    = 0u;
volatile uint32_t jinghu_audio_pa_mask  = 0u;
volatile uint32_t jinghu_audio_dsp_mask = 0u;
volatile uint32_t jinghu_audio_adsp_ok  = 0u;
volatile uint32_t jinghu_audio_mldo7_ok = 0u;
volatile uint32_t jinghu_audio_starts   = 0u;
volatile uint32_t jinghu_audio_periods  = 0u;
volatile uint32_t jinghu_audio_v17_ok   = 0u;
volatile uint32_t jinghu_audio_v17_dc_w1c = 0u;
volatile uint32_t jinghu_audio_v17_faults = 0u;
volatile int32_t  jinghu_audio_err      = 0;
volatile uint32_t jinghu_audio_mic_ok      = 0u;
volatile uint32_t jinghu_audio_mic_devid   = 0u;
volatile uint32_t jinghu_audio_mic_fll     = 0u;
volatile uint32_t jinghu_audio_mic_starts  = 0u;
volatile uint32_t jinghu_audio_mic_periods = 0u;
volatile uint32_t jinghu_audio_mic_peak    = 0u;
volatile int32_t  jinghu_audio_mic_err     = 0;
}

namespace {

constexpr uint32_t kRate           = SHENG_AUDIO_RATE;          /* 48000 */
constexpr uint32_t kChannels       = SHENG_AUDIO_OUT_CHANNELS;  /* 2 */
constexpr uint32_t kPeriodFrames   = SHENG_AUDIO_PERIOD_FRAMES; /* 480 (10 ms) */
constexpr uint32_t kPeriodBytes    = kPeriodFrames * kChannels * sizeof(int16_t); /* 1920 B */
constexpr uint32_t kCapChannels    = 4u;                                          /* TDM9 4ch S16_LE */
constexpr uint32_t kCapPeriodBytes = kPeriodFrames * kCapChannels * sizeof(int16_t); /* 3840 B */
constexpr uint16_t kAdspPeriodNum  = 8u;
constexpr uint32_t kRingFrames     = SHENG_AUDIO_RING_FRAMES;   /* 65536 */
constexpr uint32_t kLeadFrames     = 4u * kPeriodFrames;        /* 1920 (40 ms: safely covers macOS 1024-frame CoreAudio IO cycles) */
constexpr uint32_t kKeepWarmBlocks = 500u;                      /* 500 x 10 ms = 5.0 s warm PA standby (0 ms restart!) */
constexpr uint32_t kOutMutedBit    = (1u << 4);                 /* shared with ShengAudioPlugIn.c */

/* Audio v1.7-s4 CS35L43 (CS35L42-compatible) & CS35L45 hardware safety register constants
 * (strictly separated by chip_type: NEVER write CS35L43 regs to CS35L45 tweeters!) */
constexpr uint32_t kCs35l43RegBlockEn2      = 0x0000201Cu;
constexpr uint32_t kCs35l43RegIrq1Eint3     = 0x00010018u;
constexpr uint32_t kCs35l43RegIrq1Sts1      = 0x00010090u;
constexpr uint32_t kCs35l43RegIrq1Sts2      = 0x00010094u;
constexpr uint32_t kCs35l43Eint1FatalHw     = 0x0C700000u; /* AMP_SHORT|TEMP_ERR|BST_SHORT|BST_DCM_UVP|BST_OVP */
constexpr uint32_t kCs35l43Eint1DcRise      = 0x10000000u;
constexpr uint32_t kCs35l43Eint1DcFall      = 0x20000000u;
constexpr uint32_t kCs35l43Eint1GlobalEnA   = 0x00008000u;
constexpr uint32_t kCs35l43Eint1StartupW1c  = (kCs35l43Eint1DcRise | kCs35l43Eint1DcFall | kCs35l43Eint1GlobalEnA);
constexpr uint32_t kCs35l43Eint1AllErrors   = (kCs35l43Eint1FatalHw | kCs35l43Eint1DcRise);
constexpr uint32_t kCs35l43Eint2PllUnlock   = 0x20000000u;
constexpr uint32_t kCs35l43Sts2PllLock      = 0x10000000u;
constexpr uint32_t kCs35l43Eint3Critical    = 0x00000010u;
constexpr uint32_t kCs35l43AmpHpfPcmEn      = 0x00008000u; /* AMP_CTRL bit 15: hardware DC blocker */
constexpr uint32_t kCs35l43BlkEn2Safety     = 0x00101000u; /* VPBR_EN (bit 12) | AMP_DRE_EN (bit 20) */
constexpr uint32_t kCs35l43NgConfigStock    = 0x00003F75u; /* Stock jinghu 16245: -114 dBFS, 800 ms hold */
constexpr uint32_t kCs35l45RegIrq1Eint2     = 0x0000E014u;
constexpr uint32_t kCs35l45RegIrq1Eint3     = 0x0000E018u;
constexpr uint32_t kCs35l45Eint1FatalHw     = 0x80020100u; /* AMP_SHORT_ERR|TEMP_ERR|BST_SHORT_ERR */

/* Onboard CS47L92 (I2C2 @ 0x1A) + I2S9/TDM9 + HiFi5 ADSP NORMAL_RECORD constants */
constexpr uint64_t kPaI2c2              = 0xEC102000ULL;
constexpr uint64_t kPaLmsCrg            = 0xE0000000ULL; /* LMS_CRG (all codec regs <= 0x110 < 0x800 NS-safe!) */
constexpr uint32_t kLmsCrgClkGt0W1s     = 0x0000u;       /* bit 10 = GT_CLK_CODEC */
constexpr uint32_t kLmsCrgClkGt0W1c     = 0x0004u;
constexpr uint32_t kLmsCrgClkGt0Ro      = 0x0008u;
constexpr uint32_t kLmsCrgClkDiv1       = 0x0084u;       /* hiword-mask: [13:8]=DIV_CLK_CODEC, [15]=SC_GT_CLK_CODEC */
constexpr uint32_t kLmsCrgPeriStat0     = 0x0100u;       /* bit 3 = DIV_DONE_CLK_CODEC */
constexpr uint32_t kLmsCrgClkDiv2       = 0x0110u;       /* hiword-mask: [7:6]=SEL_CLK_CODEC (1=clk_gpll_lms 49.152MHz) */
constexpr uint8_t  kCs47l92Addr         = 0x1Au; /* STRICTLY allowlisted; NEVER touch I2C2 @ 0x75 (buckboost2)! */
constexpr uint32_t kAdspCapDmaOff       = 0x10000u;
constexpr uint32_t kAdspDmaMapSize      = 0x20000u; /* 128 KiB: 0x00000 playback + 0x10000 capture */
constexpr uint8_t  kAdspSceneNormalRec  = 0x01u;
constexpr uint8_t  kAdspFuncRead        = 0x05u;
constexpr uint32_t kAdspPortBitIis9     = (1u << 9);
constexpr uint32_t kLpisIomGpio060Clk   = 0x100u; /* PAD_GPIO_060 -> func=1 (CDC_CLK) */
constexpr uint32_t kLpisIomI2s9Base     = 0x104u; /* PAD_GPIO_062..065 -> func=2 (I2S9/TDM9) */
constexpr uint32_t kPeriIomGpio081Rst   = 0x010u; /* PAD_GPIO_081 -> func=0 (CS47L92_RST, GPIO3 bit 0) */
constexpr uint32_t kGpioCs47l92Rst      = 81u;

/* ARM FF-A v1.0 xsp1 (0x8001) Secure IOC/IOM FIDs for PAD_GPIO_227/228 (HSS2 >= 0x800, PRJ-060) */
constexpr uint64_t kFfaIdGet32          = 0x84000069ULL;
constexpr uint64_t kFfaRun32            = 0x8400006DULL;
constexpr uint64_t kFfaDirectReq64      = 0xC400006FULL;
constexpr uint64_t kFfaDirectResp64     = 0xC4000070ULL;
constexpr uint32_t kFfaInterrupt32      = 0x84000062u;
constexpr uint32_t kFfaSuccess32        = 0x84000061u;
constexpr uint16_t kFfaXsp1Id           = 0x8001u;
constexpr uint64_t kFfaFidIocFnGet      = 0xC3001D02ULL;
constexpr uint64_t kFfaFidIocFnSet      = 0xC3001D03ULL;

struct MmioWin {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t limit = 0u;

    bool mapDev(uint64_t pa, uint32_t sz, uint32_t safeLimit) {
        if (va) return true;
        OSSharedPtr<IOMemoryDescriptor> d(
            IOMemoryDescriptor::withPhysicalAddress(pa, sz, kIODirectionInOut), OSNoRetain);
        if (!d) return false;
        map = d->map(kIOMapAnywhere | kIOMapInhibitCache);
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        limit = safeLimit;
        return va != nullptr;
    }

    bool mapWc(uint64_t pa, uint32_t sz) {
        if (va) return true;
        OSSharedPtr<IOMemoryDescriptor> d(
            IOMemoryDescriptor::withPhysicalAddress(pa, sz, kIODirectionInOut), OSNoRetain);
        if (!d) return false;
        map = d->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        limit = sz;
        return va != nullptr;
    }

    uint32_t rd32(uint32_t off) const {
        if (!va || off + 4u > limit) return 0xDEAD0600u;
        uint32_t v = *reinterpret_cast<const volatile uint32_t *>(va + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    void wr32(uint32_t off, uint32_t val) const {
        if (!va || off + 4u > limit) return;
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(va + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct JinghuAudioCtx {
    MmioWin periCrg;
    MmioWin periIom;
    MmioWin lpisIoc;
    MmioWin lpisIom;
    MmioWin lmsCrg;
    MmioWin gpioLpis;
    MmioWin gpioPeri;
    MmioWin i2c0;
    MmioWin i2c1;
    MmioWin i2c2;
    MmioWin voteMng;
    MmioWin lpisActrl;
    MmioWin ipc;
    MmioWin adspMbx;
    MmioWin adspDma;

    O1AudState aud;
    O1HaloDspInfo haloDsp[O1AUDIO_MAX_SMARTPA];
    O1AudLinearCond cond;
    O1AudAdspMsg txMsg;
    O1AudAdspMsg rxMsg;
    int16_t periodScratch[kPeriodFrames * kChannels];
    int16_t capScratch[kPeriodFrames * kCapChannels];

    IOBufferMemoryDescriptor *ctlDesc = nullptr;
    IOBufferMemoryDescriptor *outDesc = nullptr;
    IOBufferMemoryDescriptor *inDesc  = nullptr;
    ShengAudioControl *ctl = nullptr;
    int16_t *outRing = nullptr;
    int16_t *inRing  = nullptr;

    IOLock *reqLock = nullptr;
    volatile uint32_t wantOut = 0u;
    volatile uint32_t wantIn  = 0u;
    volatile uint32_t hwReady = 0u;
    volatile uint32_t micReady = 0u;
    uint32_t adspBooted = 0u;
    uint32_t adspVoteRc = 0u;
    uint32_t ipcTxCnt = 0u;
    uint32_t ipcRxCnt = 0u;
    bool started = false;
};

static JinghuAudioCtx gAud;

static void delayUsImpl(void *, uint32_t us)
{
    if (us >= 2000u) {
        IOSleep(us / 1000u);
        uint32_t rem = us % 1000u;
        if (rem) IODelay(rem);
    } else if (us > 0u) {
        IODelay(us);
    }
}

static int gpioSetImpl(void *ctx, uint32_t gpio, int high)
{
    auto *e = static_cast<JinghuAudioCtx *>(ctx);
    const MmioWin *bank = &e->gpioPeri;
    uint32_t bankOff = 0u, bit = 0u;
    if (gpio >= 64u && gpio <= 80u)        { bank = &e->gpioLpis; bankOff = 0x100u; bit = gpio - 64u; }
    else if (gpio >= 81u && gpio <= 112u)  { bankOff = 0x000u; bit = gpio - 81u; }
    else if (gpio >= 113u && gpio <= 144u) { bankOff = 0x080u; bit = gpio - 113u; }
    else if (gpio >= 145u && gpio <= 170u) { bankOff = 0x100u; bit = gpio - 145u; }
    else return -1;
    if (!bank->va) return -1;

    uint32_t sub = bit & 15u;
    uint32_t drOff = bankOff + ((bit < 16u) ? 0x08u : 0x0Cu);
    uint32_t drVal = (1u << (sub + 16u)) | (high ? (1u << sub) : 0u);
    bank->wr32(drOff, drVal);
    uint32_t ddr = bank->rd32(bankOff + 0x04u);
    bank->wr32(bankOff + 0x04u, ddr | (1u << bit));
    return 0;
}

static bool periI2cEnableClk(JinghuAudioCtx *e, uint32_t bit)
{
    if (bit >= 32u || !e->periCrg.va) return false;
    uint32_t mask = 1u << bit;
    if ((e->periCrg.rd32(0x018u) & mask) == 0u) e->periCrg.wr32(0x010u, mask);
    if ((e->periCrg.rd32(0x028u) & mask) == 0u) e->periCrg.wr32(0x020u, mask);
    if ((e->periCrg.rd32(0x118u) & mask) == 0u) e->periCrg.wr32(0x110u, mask);
    if ((e->periCrg.rd32(0x128u) & mask) == 0u) e->periCrg.wr32(0x120u, mask);
    IODelay(100);
    uint32_t all = e->periCrg.rd32(0x018u) & e->periCrg.rd32(0x028u) &
                   e->periCrg.rd32(0x118u) & e->periCrg.rd32(0x128u);
    return (all & mask) != 0u;
}

static const MmioWin *i2cBusWin(JinghuAudioCtx *e, uint8_t bus)
{
    if (bus == 0u) return &e->i2c0;
    if (bus == 1u) return &e->i2c1;
    if (bus == 2u) return &e->i2c2;
    return nullptr;
}

static bool dwI2cSetEn(const MmioWin *b, bool en)
{
    b->wr32(0x6Cu, en ? 1u : 0u);
    for (uint32_t i = 0u; i < 400u; ++i) {
        if ((b->rd32(0x9Cu) & 1u) == (en ? 1u : 0u)) return true;
        IODelay(10);
    }
    return false;
}

static bool dwI2cPrepare(const MmioWin *b, uint8_t addr7)
{
    if (!b || !b->va) return false;
    if (b->rd32(0xFCu) != 0x44570140u) return false;
    for (uint32_t i = 0u; i < 2000u; ++i) {
        if ((b->rd32(0x70u) & 0x21u) == 0u) break;
        IODelay(10);
    }
    if (!dwI2cSetEn(b, false)) return false;
    b->wr32(0x30u, 0u);
    b->wr32(0x00u, 0x65u); /* Fast Master 400kHz + Restart + SlaveDis */
    b->wr32(0x1Cu, 0x58u);
    b->wr32(0x20u, 0xA4u);
    b->wr32(0x04u, static_cast<uint32_t>(addr7 & 0x7Fu));
    (void)b->rd32(0x9Cu);
    (void)b->rd32(0x40u);
    if (!dwI2cSetEn(b, true)) return false;
    for (uint32_t i = 0u; i < 64u && b->rd32(0x78u) != 0u; ++i) (void)b->rd32(0x10u);
    return true;
}

static int dwI2cXferRaw(const MmioWin *b, uint8_t addr7,
                        const uint8_t *tx, uint32_t txLen,
                        uint8_t *rx, uint32_t rxLen)
{
    if (!dwI2cPrepare(b, addr7)) return -1;
    bool aborted = false;
    for (uint32_t i = 0u; i < txLen; ++i) {
        uint32_t wait = 0u;
        while ((b->rd32(0x70u) & (1u << 1)) == 0u && wait < 2000u) {
            if (b->rd32(0x34u) & (1u << 6)) { (void)b->rd32(0x54u); aborted = true; break; }
            IODelay(10);
            ++wait;
        }
        if (aborted || wait >= 2000u) { aborted = true; break; }
        uint32_t cmd = static_cast<uint32_t>(tx[i]);
        if (rxLen == 0u && i + 1u == txLen) cmd |= 0x200u;
        b->wr32(0x10u, cmd);
    }

    uint32_t rIss = 0u, rGot = 0u, elapsed = 0u;
    while (!aborted && rGot < rxLen && elapsed < 100000u) {
        if (b->rd32(0x34u) & (1u << 6)) { (void)b->rd32(0x54u); aborted = true; break; }
        while (rIss < rxLen && (rIss - rGot) < 8u) {
            uint32_t cmd = 0x100u;
            if (rIss == 0u) cmd |= 0x400u;
            if (rIss + 1u == rxLen) cmd |= 0x200u;
            b->wr32(0x10u, cmd);
            ++rIss;
        }
        bool got = false;
        while (rGot < rxLen && (b->rd32(0x70u) & (1u << 3))) {
            rx[rGot++] = static_cast<uint8_t>(b->rd32(0x10u) & 0xFFu);
            got = true;
        }
        if (!got && rGot < rxLen) { IODelay(10); elapsed += 10u; }
    }

    bool ok = false;
    if (!aborted && rGot == rxLen) {
        for (uint32_t s = 0u; s < 2500u; ++s) {
            uint32_t raw = b->rd32(0x34u);
            if (raw & (1u << 6)) { (void)b->rd32(0x54u); break; }
            uint32_t st = b->rd32(0x70u);
            if ((raw & (1u << 9)) && (st & (1u << 5)) == 0u) { ok = true; break; }
            IODelay(10);
        }
    }
    (void)b->rd32(0x40u);
    (void)dwI2cSetEn(b, false);
    return ok ? 0 : -1;
}

static int i2cRd32BeImpl(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t *out)
{
    auto *e = static_cast<JinghuAudioCtx *>(ctx);
    if (!o1aud_i2c_target_is_allowed(e->aud.target_id, bus, addr7)) return -1;
    const MmioWin *b = i2cBusWin(e, bus);
    if (!b || !b->va || !out) return -1;
    uint8_t tx[4] = {
        static_cast<uint8_t>(reg32 >> 24), static_cast<uint8_t>(reg32 >> 16),
        static_cast<uint8_t>(reg32 >> 8),  static_cast<uint8_t>(reg32 & 0xFFu)
    };
    uint8_t rx[4] = {};
    if (dwI2cXferRaw(b, addr7, tx, 4u, rx, 4u) != 0) return -1;
    *out = (static_cast<uint32_t>(rx[0]) << 24) | (static_cast<uint32_t>(rx[1]) << 16) |
           (static_cast<uint32_t>(rx[2]) << 8)  | static_cast<uint32_t>(rx[3]);
    return 0;
}

static int i2cWr32BeImpl(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint32_t val)
{
    auto *e = static_cast<JinghuAudioCtx *>(ctx);
    if (!o1aud_i2c_target_is_allowed(e->aud.target_id, bus, addr7)) return -1;
    const MmioWin *b = i2cBusWin(e, bus);
    if (!b || !b->va) return -1;
    uint8_t tx[8] = {
        static_cast<uint8_t>(reg32 >> 24), static_cast<uint8_t>(reg32 >> 16),
        static_cast<uint8_t>(reg32 >> 8),  static_cast<uint8_t>(reg32 & 0xFFu),
        static_cast<uint8_t>(val >> 24),   static_cast<uint8_t>(val >> 16),
        static_cast<uint8_t>(val >> 8),    static_cast<uint8_t>(val & 0xFFu)
    };
    return dwI2cXferRaw(b, addr7, tx, 8u, nullptr, 0u);
}

static int i2cRdBlkImpl(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, uint8_t *out, uint32_t len)
{
    auto *e = static_cast<JinghuAudioCtx *>(ctx);
    if (!o1aud_i2c_target_is_allowed(e->aud.target_id, bus, addr7)) return -1;
    const MmioWin *b = i2cBusWin(e, bus);
    if (!b || !b->va || !out || len == 0u || len > O1HALO_I2C_BURST_MAX) return -1;
    uint8_t tx[4] = {
        static_cast<uint8_t>(reg32 >> 24), static_cast<uint8_t>(reg32 >> 16),
        static_cast<uint8_t>(reg32 >> 8),  static_cast<uint8_t>(reg32 & 0xFFu)
    };
    return dwI2cXferRaw(b, addr7, tx, 4u, out, len);
}

static int i2cWrBlkImpl(void *ctx, uint8_t bus, uint8_t addr7, uint32_t reg32, const uint8_t *data, uint32_t len)
{
    auto *e = static_cast<JinghuAudioCtx *>(ctx);
    if (!o1aud_i2c_target_is_allowed(e->aud.target_id, bus, addr7)) return -1;
    const MmioWin *b = i2cBusWin(e, bus);
    if (!b || !b->va || !data || len == 0u || len > O1HALO_I2C_BURST_MAX) return -1;
    uint8_t tx[4u + O1HALO_I2C_BURST_MAX];
    tx[0] = static_cast<uint8_t>(reg32 >> 24);
    tx[1] = static_cast<uint8_t>(reg32 >> 16);
    tx[2] = static_cast<uint8_t>(reg32 >> 8);
    tx[3] = static_cast<uint8_t>(reg32 & 0xFFu);
    memcpy(tx + 4u, data, len);
    return dwI2cXferRaw(b, addr7, tx, 4u + len, nullptr, 0u);
}

/* =========================================================================
 * CS47L92 Onboard Microphone Codec (I2C2 @ 0x1A, 32-bit BE addr + 16-bit BE val)
 * ========================================================================= */

static void smcOnCpu0(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                      uint64_t a4, uint64_t a5, uint64_t out[8])
{
    processor_t p = cpu_to_processor(0);
    processor_t prev = thread_bind(p);
    thread_block(THREAD_CONTINUE_NULL);
    register uint64_t r0 __asm__("x0") = a0;
    register uint64_t r1 __asm__("x1") = a1;
    register uint64_t r2 __asm__("x2") = a2;
    register uint64_t r3 __asm__("x3") = a3;
    register uint64_t r4 __asm__("x4") = a4;
    register uint64_t r5 __asm__("x5") = a5;
    register uint64_t r6 __asm__("x6") = 0ULL;
    register uint64_t r7 __asm__("x7") = 0ULL;
    __asm__ volatile("smc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
                       "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
                     : : "memory");
    thread_bind(prev);
    if (out) {
        out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3;
        out[4] = r4; out[5] = r5; out[6] = r6; out[7] = r7;
    }
}

static bool ffaEnsureSecurePinFunc(uint32_t pin, uint32_t wantFunc)
{
    uint64_t idOut[8] = {};
    smcOnCpu0(kFfaIdGet32, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, idOut);
    uint16_t hostId = (static_cast<uint32_t>(idOut[0]) == kFfaSuccess32)
                          ? static_cast<uint16_t>(idOut[2] & 0xFFFFu)
                          : 0u;
    const uint64_t ids = (static_cast<uint64_t>(hostId) << 16) | static_cast<uint64_t>(kFfaXsp1Id);
    auto xspReq = [&](uint64_t fid, uint64_t d0, uint64_t d1, uint64_t *r0, uint64_t *r2) -> bool {
        uint64_t out[8] = {};
        smcOnCpu0(kFfaDirectReq64, ids, 0ULL, fid, d0, d1, out);
        for (uint32_t r = 0u; r < 64u && static_cast<uint32_t>(out[0]) == kFfaInterrupt32; ++r) {
            smcOnCpu0(kFfaRun32, out[1], 0ULL, 0ULL, 0ULL, 0ULL, out);
        }
        if (out[0] != kFfaDirectResp64) return false;
        if (r0) *r0 = out[3];
        if (r2) *r2 = out[5];
        return true;
    };
    uint64_t r0 = 0ULL, oldFn = 0ULL;
    if (!xspReq(kFfaFidIocFnGet, pin, 0ULL, &r0, &oldFn) || r0 != 0ULL) return false;
    if ((static_cast<uint32_t>(oldFn) & 7u) == (wantFunc & 7u)) return true;
    uint32_t nv = (static_cast<uint32_t>(oldFn) & ~7u) | (wantFunc & 7u);
    return xspReq(kFfaFidIocFnSet, pin, nv, &r0, nullptr) && r0 == 0ULL;
}

static int cs47Rd16(JinghuAudioCtx *e, uint32_t reg32, uint16_t *out)
{
    if (!e || !e->i2c2.va || !out) return -1;
    /* STRICT allowlist: ONLY CS47L92 @ 0x1A on I2C2 (NEVER touch buckboost2 @ 0x75!). */
    uint8_t tx[4] = {
        static_cast<uint8_t>(reg32 >> 24), static_cast<uint8_t>(reg32 >> 16),
        static_cast<uint8_t>(reg32 >> 8),  static_cast<uint8_t>(reg32 & 0xFFu)
    };
    uint8_t rx[2] = {};
    if (dwI2cXferRaw(&e->i2c2, kCs47l92Addr, tx, 4u, rx, 2u) != 0) return -1;
    *out = static_cast<uint16_t>((static_cast<uint16_t>(rx[0]) << 8) | rx[1]);
    return 0;
}

static int cs47Wr16(JinghuAudioCtx *e, uint32_t reg32, uint16_t val)
{
    if (!e || !e->i2c2.va) return -1;
    uint8_t tx[6] = {
        static_cast<uint8_t>(reg32 >> 24), static_cast<uint8_t>(reg32 >> 16),
        static_cast<uint8_t>(reg32 >> 8),  static_cast<uint8_t>(reg32 & 0xFFu),
        static_cast<uint8_t>(val >> 8),    static_cast<uint8_t>(val & 0xFFu)
    };
    return dwI2cXferRaw(&e->i2c2, kCs47l92Addr, tx, 6u, nullptr, 0u);
}

static bool lmsCrgSetCodecClk(JinghuAudioCtx *e, bool enable, uint32_t *gtRoOut = nullptr)
{
    if (!e || !e->lmsCrg.va) return false;
    if (enable) {
        /* Ensure PAD_GPIO_060 muxed to CDC_CLK (func=1) */
        e->lpisIom.wr32(kLpisIomGpio060Clk, 1u);
        /* 1. Select clk_gpll_lms (mux=1 -> 1671.168 MHz / 34 = 49.152 MHz) */
        e->lmsCrg.wr32(kLmsCrgClkDiv2, 0x00C00040u);
        /* 2. Disable SC_GT (bit 15=0) & set DIV_CLK_CODEC = 3 (/4 -> 12.288 MHz) */
        e->lmsCrg.wr32(kLmsCrgClkDiv1, 0xBF000300u);
        for (uint32_t t = 0u; t < 1000u; ++t) {
            if ((e->lmsCrg.rd32(kLmsCrgPeriStat0) & 0x0008u) != 0u) break;
            IODelay(1);
        }
        /* 3. Enable SC_GT_CLK_CODEC (bit 15=1) */
        e->lmsCrg.wr32(kLmsCrgClkDiv1, 0x80008000u);
        /* 4. Enable GT_CLK_CODEC (bit 10) via W1S */
        e->lmsCrg.wr32(kLmsCrgClkGt0W1s, 0x00000400u);
        uint32_t ro = e->lmsCrg.rd32(kLmsCrgClkGt0Ro);
        if (gtRoOut) *gtRoOut = ro;
        return (ro & 0x0400u) != 0u;
    } else {
        e->lmsCrg.wr32(kLmsCrgClkGt0W1c, 0x00000400u);
        e->lmsCrg.wr32(kLmsCrgClkDiv1, 0x80000000u);
        uint32_t ro = e->lmsCrg.rd32(kLmsCrgClkGt0Ro);
        if (gtRoOut) *gtRoOut = ro;
        return true;
    }
}

static bool cs47ProbeAndConfig(JinghuAudioCtx *e)
{
    if (!e || !e->i2c2.va) return false;
    bool clk2 = periI2cEnableClk(e, 2u);
    /* PAD_GPIO_227/228 (I2C2) are PRJ-060 SECURE (>= 0x800 in HSS2): verify via FF-A xsp1 ONLY! */
    bool p227 = ffaEnsureSecurePinFunc(227u, 1u);
    bool p228 = ffaEnsureSecurePinFunc(228u, 1u);

    /* Non-secure pinmux (< 0x800): CDC_CLK (GPIO_060), I2S9/TDM9 (GPIO_062..065), CS47L92_RST (GPIO_081) */
    e->lpisIom.wr32(kLpisIomGpio060Clk, 1u);
    if (e->lpisIoc.va) {
        e->lpisIoc.wr32(kLpisIomGpio060Clk, (e->lpisIoc.rd32(kLpisIomGpio060Clk) & ~0xFCu) | (4u << 4));
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t off = kLpisIomI2s9Base + i * 4u;
        e->lpisIom.wr32(off, 2u);
        if (e->lpisIoc.va) {
            e->lpisIoc.wr32(off, (e->lpisIoc.rd32(off) & ~0xFCu) | (4u << 4)); /* pull=NONE, ds=4 */
        }
    }
    e->periIom.wr32(kPeriIomGpio081Rst, 0u);

    (void)gpioSetImpl(e, kGpioCs47l92Rst, 0);
    IOSleep(5);
    (void)gpioSetImpl(e, kGpioCs47l92Rst, 1);
    IOSleep(15);

    uint16_t devid = 0u, rev = 0u;
    if (cs47Rd16(e, 0x00000000u, &devid) != 0 || (devid != 0x6371u && devid != 0x6370u)) {
        jinghu_audio_mic_err = -101;
        printf("[JINGHU_MIC] CS47L92 probe failed clk2=%u pin=(%u,%u) devid=0x%04x\n",
               clk2 ? 1u : 0u, p227 ? 1u : 0u, p228 ? 1u : 0u, devid);
        return false;
    }
    (void)cs47Rd16(e, 0x00000001u, &rev);
    jinghu_audio_mic_devid = devid;

    int rc = 0;
    /* Official Cirrus CS47L92 RevA 38-register silicon errata patch (cs47l92-tables.c) */
    static const struct { uint32_t reg; uint16_t val; } kCs47Patch[] = {
        { 0x03A2u, 0x2C29u }, { 0x03A3u, 0x0E00u }, { 0x0281u, 0x0000u }, { 0x0282u, 0x0000u },
        { 0x04EAu, 0x0100u }, { 0x022Bu, 0x0000u }, { 0x04A0u, 0x0080u }, { 0x04A1u, 0x0000u },
        { 0x04A2u, 0x0000u }, { 0x180Bu, 0x033Fu }, { 0x190Bu, 0x033Fu }, { 0x0442u, 0x0304u },
        { 0x034Cu, 0x0003u }, { 0x0124u, 0x0C49u }, { 0x0120u, 0x0345u }, { 0x0120u, 0x0305u },
        { 0x04FAu, 0x5064u }, { 0x1300u, 0x050Eu }, { 0x1302u, 0x0101u },
        { 0x1380u, 0x02E0u }, { 0x1381u, 0xF942u }, { 0x1382u, 0x04CEu }, { 0x1383u, 0xFF06u },
        { 0x1390u, 0x0304u }, { 0x1391u, 0xF8FFu }, { 0x1392u, 0x04F3u }, { 0x1393u, 0xFF00u },
        { 0x13A0u, 0x02E0u }, { 0x13A1u, 0xF942u }, { 0x13A2u, 0x04CEu }, { 0x13A3u, 0xFF06u },
        { 0x13B0u, 0x0304u }, { 0x13B1u, 0xF8FFu }, { 0x13B2u, 0x04F3u }, { 0x13B3u, 0xFF00u },
        { 0x0412u, 0x0005u }, { 0x041Au, 0x0005u }, { 0x0422u, 0x0005u },
    };
    for (unsigned i = 0u; i < sizeof(kCs47Patch) / sizeof(kCs47Patch[0]); ++i) {
        rc |= cs47Wr16(e, kCs47Patch[i].reg, kCs47Patch[i].val);
    }

    /* CRITICAL (pinctrl-cs47l92.c + jinghu live_fdt.dts aif1-pins):
     * At POR, CS47L92 GPIO5..8 (0x1708..0x170F) default to 0x2001 (FN=1 GPIO), NOT FN=0 (AIF1)!
     * Switch all 4 pins to GP_FN=0 (AIF1) + bias-bus-hold (PU|PD = 0x6000). */
    for (uint32_t pin = 4u; pin <= 7u; ++pin) {
        const uint32_t r1 = 0x00001700u + 2u * pin;
        const uint32_t r2 = r1 + 1u;
        uint16_t v1 = 0x2001u, v2 = 0xF000u;
        (void)cs47Rd16(e, r1, &v1);
        (void)cs47Rd16(e, r2, &v2);
        rc |= cs47Wr16(e, r1, static_cast<uint16_t>(v1 & ~0x03FFu));
        rc |= cs47Wr16(e, r2, static_cast<uint16_t>(v2 | 0x4000u | 0x2000u));
    }

    /* LDO2 MICVDD = 3.3V (jinghu DTS 0x325aa0), SAMPLE_RATE_1 = 48 kHz */
    rc |= cs47Wr16(e, 0x00000102u, 0x0003u); /* SAMPLE_RATE_1: 48000 Hz */
    rc |= cs47Wr16(e, 0x00000213u, 0x04E0u); /* LDO2_CONTROL_1: 3.3V MICVDD */

    /* AIF1 TDM9 slave: DSP_A, 4ch x WL=16 / SLOT_LEN=32 @ 48 kHz (BCLK=6.144MHz, 128 BCLKs/frame) */
    rc |= cs47Wr16(e, 0x00000500u, 0x000Fu); /* AIF1_BCLK_CTRL: slave, 6.144 MHz (15) */
    rc |= cs47Wr16(e, 0x00000501u, 0x0000u); /* AIF1_TX_PIN_CTRL */
    rc |= cs47Wr16(e, 0x00000502u, 0x0000u); /* AIF1_RX_PIN_CTRL */
    rc |= cs47Wr16(e, 0x00000503u, 0x0000u); /* AIF1_RATE_CTRL: SR1 */
    rc |= cs47Wr16(e, 0x00000504u, 0x0000u); /* AIF1_FORMAT: DSP_MODE_A */
    rc |= cs47Wr16(e, 0x00000505u, 0x0080u); /* AIF1_TX_BCLK_RATE: 128 BCLK/frame */
    rc |= cs47Wr16(e, 0x00000506u, 0x0080u); /* AIF1_RX_BCLK_RATE: 128 BCLK/frame */
    rc |= cs47Wr16(e, 0x00000507u, 0x1020u); /* AIF1_FRAME_CTRL_1: TX WL=16 SLOT=32 */
    rc |= cs47Wr16(e, 0x00000508u, 0x1020u); /* AIF1_FRAME_CTRL_2: RX WL=16 SLOT=32 */
    rc |= cs47Wr16(e, 0x00000509u, 0x0000u); /* AIF1_FRAME_CTRL_3: TX1 slot 0 */
    rc |= cs47Wr16(e, 0x0000050Au, 0x0001u); /* AIF1_FRAME_CTRL_4: TX2 slot 1 */
    rc |= cs47Wr16(e, 0x0000050Bu, 0x0002u); /* AIF1_FRAME_CTRL_5: TX3 slot 2 */
    rc |= cs47Wr16(e, 0x0000050Cu, 0x0003u); /* AIF1_FRAME_CTRL_6: TX4 slot 3 */

    /* Route all 4 stock jinghu built-in mics (audio_route_config.xml):
     *   AIF1TX1 (0x700) = IN2R (0x13, side-top diff)
     *   AIF1TX2 (0x708) = IN1L (0x10, side-bottom diff)
     *   AIF1TX3 (0x710) = IN2L (0x12, top)
     *   AIF1TX4 (0x718) = IN1R (0x11, back) */
    rc |= cs47Wr16(e, 0x00000700u, 0x0013u); /* AIF1TX1MIX_INPUT_1_SOURCE = IN2R */
    rc |= cs47Wr16(e, 0x00000701u, 0x0080u); /* AIF1TX1MIX_INPUT_1_VOLUME = 0 dB */
    rc |= cs47Wr16(e, 0x00000708u, 0x0010u); /* AIF1TX2MIX_INPUT_1_SOURCE = IN1L */
    rc |= cs47Wr16(e, 0x00000709u, 0x0080u); /* AIF1TX2MIX_INPUT_1_VOLUME = 0 dB */
    rc |= cs47Wr16(e, 0x00000710u, 0x0012u); /* AIF1TX3MIX_INPUT_1_SOURCE = IN2L */
    rc |= cs47Wr16(e, 0x00000711u, 0x0080u); /* AIF1TX3MIX_INPUT_1_VOLUME = 0 dB */
    rc |= cs47Wr16(e, 0x00000718u, 0x0011u); /* AIF1TX4MIX_INPUT_1_SOURCE = IN1R */
    rc |= cs47Wr16(e, 0x00000719u, 0x0080u); /* AIF1TX4MIX_INPUT_1_VOLUME = 0 dB */

    /* Keep mics & biases cleanly muted until capture starts */
    rc |= cs47Wr16(e, 0x00000519u, 0x0000u); /* AIF1_TX_ENABLES = 0 */
    rc |= cs47Wr16(e, 0x00000300u, 0x0000u); /* INPUT_ENABLES = 0 */
    rc |= cs47Wr16(e, 0x0000021Cu, 0x0000u);
    rc |= cs47Wr16(e, 0x0000021Eu, 0x0000u);
    rc |= cs47Wr16(e, 0x00000218u, 0x0000u);
    rc |= cs47Wr16(e, 0x00000219u, 0x0000u);

    bool ok = (rc == 0);
    if (!ok) jinghu_audio_mic_err = -102;
    uint16_t gp5 = 0u;
    (void)cs47Rd16(e, 0x00001708u, &gp5);
    printf("[JINGHU_MIC] CS47L92 devid=0x%04x rev=0x%04x clk2=%u pin=(%u,%u) gp5=0x%04x cfg_ok=%u (RevA38 + TDM9 32b/128BCPF)\n",
           devid, rev, clk2 ? 1u : 0u, p227 ? 1u : 0u, p228 ? 1u : 0u, gp5, ok ? 1u : 0u);
    return ok;
}

static bool cs47TryLockFll1(JinghuAudioCtx *e, uint16_t srcCode, uint16_t nVal,
                            uint16_t fbdiv, uint16_t gains, uint16_t ctrl11,
                            uint16_t *irq2Out)
{
    (void)cs47Wr16(e, 0x00000171u, 0x0004u);                                /* FLL1_CONTROL_1: HOLD=1, ENA=0 */
    (void)cs47Wr16(e, 0x00000172u, static_cast<uint16_t>(nVal & 0x03FFu));  /* FLL1_CONTROL_2: N, CTRL_UPD=0 */
    (void)cs47Wr16(e, 0x00000173u, 0x0000u);                                /* FLL1_CONTROL_3: THETA=0 */
    (void)cs47Wr16(e, 0x00000174u, 0x0001u);                                /* FLL1_CONTROL_4: LAMBDA=1 */
    (void)cs47Wr16(e, 0x00000175u, static_cast<uint16_t>(fbdiv & 0x03FFu)); /* FLL1_CONTROL_5: FB_DIV */
    (void)cs47Wr16(e, 0x00000176u, 0x0000u);                                /* FLL1_CONTROL_6: REFCLK_DIV=0 */
    (void)cs47Wr16(e, 0x00000178u, gains);                                  /* FLL1_GAIN */
    (void)cs47Wr16(e, 0x0000017Au, 0x1000u);                                /* FLL1_CONTROL_10: PHASEDET_ENA=1 */
    (void)cs47Wr16(e, 0x0000017Bu, ctrl11);                                 /* FLL1_CONTROL_11: THR | LOCKDET=1 */
    (void)cs47Wr16(e, 0x0000017Du, 0x0000u);                                /* FLL1_DIGITAL_TEST_1: fast_clk=0 */
    const uint16_t srcShift = static_cast<uint16_t>((srcCode & 0xFu) << 12);
    (void)cs47Wr16(e, 0x00000171u, static_cast<uint16_t>(srcShift | 0x0005u));
    (void)cs47Wr16(e, 0x00000172u, static_cast<uint16_t>(0x8000u | (nVal & 0x03FFu)));
    (void)cs47Wr16(e, 0x00000171u, static_cast<uint16_t>(srcShift | 0x0001u));

    for (uint32_t t = 0u; t < 25u; ++t) {
        uint16_t irq2 = 0u;
        if (cs47Rd16(e, 0x00001881u, &irq2) == 0) {
            if (irq2Out) *irq2Out = irq2;
            if ((irq2 & 0x0100u) != 0u) return true;
        }
        IOSleep(2);
    }
    return false;
}

static bool cs47LockFll1(JinghuAudioCtx *e, uint16_t *irq2Out, uint16_t *srcOut, uint32_t *mclkRoOut)
{
    /* Enable XR_CLK_CODEC (LMS_CRG 12.288 MHz on PAD_GPIO_060 -> CS47L92 MCLK1) */
    (void)lmsCrgSetCodecClk(e, true, mclkRoOut);
    IOSleep(2);

    /* madera_fllhj_set_refclk halves FOUT (98.304 MHz -> 49.152 MHz internal target!):
     *   1. Prefer AIF1 LRCLK (48 kHz, src=0xC): N=256, fbdiv=4 (48k*4*256 = 49.152 MHz), gains=0x23F0, thr=2.
     *   2. Fallback MCLK1 (12.288 MHz, src=0x0): N=4, fbdiv=1 (12.288M*1*4 = 49.152 MHz), gains=0x00F0, thr=8. */
    uint16_t irq2 = 0u;
    uint16_t src = 0xFFFFu;
    bool locked = cs47TryLockFll1(e, 0xCu, 256u, 4u, 0x23F0u, 0x0005u, &irq2);
    if (locked) {
        src = 0xCu;
    } else {
        locked = cs47TryLockFll1(e, 0x0u, 4u, 1u, 0x00F0u, 0x0011u, &irq2);
        if (locked) src = 0x0u;
    }
    if (irq2Out) *irq2Out = irq2;
    if (srcOut)  *srcOut  = src;
    jinghu_audio_mic_fll = locked ? 1u : 0u;

    /* Enable SYSCLK = 98.304 MHz from FLL1 (FREQ=4<<8 | ENA=0x40 | SRC=4) + SAMPLE_RATE_1 = 48 kHz */
    (void)cs47Wr16(e, 0x00000101u, 0x0444u);
    (void)cs47Wr16(e, 0x00000102u, 0x0003u);
    return locked;
}

static void cs47SetCaptureEnable(JinghuAudioCtx *e, bool enable)
{
    if (!e || !e->micReady) return;
    if (enable) {
        /* Ensure AIF1 TDM9 slave 4ch x 32-bit slot (128 BCLK/frame @ 6.144 MHz) is cleanly armed */
        (void)cs47Wr16(e, 0x00000519u, 0x0000u);
        (void)cs47Wr16(e, 0x00000500u, 0x000Fu); /* Slave, BCLK=6.144 MHz */
        (void)cs47Wr16(e, 0x00000501u, 0x0000u);
        (void)cs47Wr16(e, 0x00000502u, 0x0000u);
        (void)cs47Wr16(e, 0x00000503u, 0x0000u);
        (void)cs47Wr16(e, 0x00000504u, 0x0000u); /* DSP_MODE_A */
        (void)cs47Wr16(e, 0x00000505u, 0x0080u); /* 128 BCLK/frame */
        (void)cs47Wr16(e, 0x00000506u, 0x0080u); /* 128 BCLK/frame */
        (void)cs47Wr16(e, 0x00000507u, 0x1020u); /* TX_WL=16 | SLOT_LEN=32 */
        (void)cs47Wr16(e, 0x00000508u, 0x1020u); /* RX_WL=16 | SLOT_LEN=32 */
        (void)cs47Wr16(e, 0x00000509u, 0x0000u);
        (void)cs47Wr16(e, 0x0000050Au, 0x0001u);
        (void)cs47Wr16(e, 0x0000050Bu, 0x0002u);
        (void)cs47Wr16(e, 0x0000050Cu, 0x0003u);

        /* Power MICVDD (3.3V) + MICBIAS1 (2.8V) + MICBIAS2 (2.8V) per jinghu live_fdt.dts */
        (void)cs47Wr16(e, 0x00000200u, 0x0001u); /* MIC_CHARGE_PUMP_1: CPMIC_ENA=1 */
        (void)cs47Wr16(e, 0x00000213u, 0x04E0u); /* LDO2_CONTROL_1: 3.3V MICVDD */
        (void)cs47Wr16(e, 0x00000218u, 0x01A5u); /* MIC_BIAS_CTRL_1: 2.8V DISCH ENA */
        (void)cs47Wr16(e, 0x00000219u, 0x01A5u); /* MIC_BIAS_CTRL_2: 2.8V DISCH ENA */
        (void)cs47Wr16(e, 0x0000021Cu, 0x1111u); /* MIC_BIAS_CTRL_5: MICBIAS1A..D */
        (void)cs47Wr16(e, 0x0000021Eu, 0x0011u); /* MIC_BIAS_CTRL_6: MICBIAS2A..B */
        IOSleep(15);

        /* Analog MEMS Inputs IN1L/1R/2L/2R (HPF=1, PGA=+20dB); keep muted during PMU */
        (void)cs47Wr16(e, 0x00000310u, 0x8050u);
        (void)cs47Wr16(e, 0x00000314u, 0x8050u);
        (void)cs47Wr16(e, 0x00000318u, 0x8050u);
        (void)cs47Wr16(e, 0x0000031Cu, 0x8050u);
        (void)cs47Wr16(e, 0x00000311u, 0x0180u); /* MUTE=1 during PMU */
        (void)cs47Wr16(e, 0x00000315u, 0x0180u);
        (void)cs47Wr16(e, 0x00000319u, 0x0180u);
        (void)cs47Wr16(e, 0x0000031Du, 0x0180u);

        /* Enable all 4 ADCs + AIF1 TX1..TX4 */
        (void)cs47Wr16(e, 0x00000300u, 0x000Fu); /* INPUT_ENABLES: IN1R|IN1L|IN2R|IN2L */
        (void)cs47Wr16(e, 0x00000519u, 0x000Fu); /* AIF1_TX_ENABLES: TX1..TX4 */
        IOSleep(15);

        /* Exact madera_in_ev() POST_PMU sequence: clear MUTE after INPUT_ENABLES, wait 3ms, latch IN_VU! */
        (void)cs47Wr16(e, 0x00000311u, 0x0080u); /* MUTE=0, 0 dB */
        (void)cs47Wr16(e, 0x00000315u, 0x0080u);
        (void)cs47Wr16(e, 0x00000319u, 0x0080u);
        (void)cs47Wr16(e, 0x0000031Du, 0x0080u);
        IOSleep(3);
        (void)cs47Wr16(e, 0x00000311u, 0x0280u); /* IN_VU=1 | MUTE=0 | 0 dB */
        (void)cs47Wr16(e, 0x00000315u, 0x0280u);
        (void)cs47Wr16(e, 0x00000319u, 0x0280u);
        (void)cs47Wr16(e, 0x0000031Du, 0x0280u);
    } else {
        (void)cs47Wr16(e, 0x00000519u, 0x0000u);
        (void)cs47Wr16(e, 0x00000300u, 0x0000u);
        (void)cs47Wr16(e, 0x0000021Cu, 0x0000u);
        (void)cs47Wr16(e, 0x0000021Eu, 0x0000u);
        (void)cs47Wr16(e, 0x00000218u, 0x0000u);
        (void)cs47Wr16(e, 0x00000219u, 0x0000u);
        (void)cs47Wr16(e, 0x00000200u, 0x0000u);
        (void)cs47Wr16(e, 0x00000101u, 0x0404u); /* SYSCLK_ENA=0 */
        (void)cs47Wr16(e, 0x0000017Bu, 0x0000u); /* LOCKDET=0 */
        (void)cs47Wr16(e, 0x00000171u, 0x0004u); /* FLL1_ENA=0, HOLD=1 */
        (void)cs47Wr16(e, 0x00000172u, 0x0004u); /* clear CTRL_UPD for clean re-enable */
        (void)lmsCrgSetCodecClk(e, false);
    }
}

static void buildMicStartupMsg(O1AudAdspMsg *msg,
                               uint32_t smemHeadPa, uint32_t smemDataPa,
                               uint32_t periodBytes, uint16_t periodNum)
{
    memset(msg, 0, sizeof(*msg));
    msg->hdr.scene_id   = kAdspSceneNormalRec;
    msg->hdr.ins_id     = 0u;
    msg->hdr.cmd_id     = O1AUD_ADSP_CMD_SCENE_STARTUP;
    msg->hdr.func_id    = 0u;
    msg->hdr.len        = static_cast<uint16_t>(sizeof(O1AudAdspMsgHdr) + sizeof(O1AudAdspStartupInfo));
    msg->hdr.result     = 0u;
    msg->hdr.msg_source = 0u;

    auto *si = reinterpret_cast<O1AudAdspStartupInfo *>(msg->data);
    si->strm_info.codec_type  = 0u;
    si->strm_info.sample_rate = kRate;
    si->strm_info.channels    = static_cast<uint8_t>(kCapChannels);
    si->strm_info.bit_width   = 16u;

    si->smem.p_addr_head  = smemHeadPa;
    si->smem.p_addr       = smemDataPa;
    si->smem.blk_buf_size = periodBytes;
    si->smem.blk_buf_num  = periodNum;

    si->port_info.port_id              = kAdspPortBitIis9;
    si->port_info.enable_flag          = 1u;
    si->port_info.dai_info.codec_type  = 2u; /* XRING_FK_DAI_CODEC_OZO (verified live XRING O1 CS47L92 TDM9) */
    si->port_info.dai_info.sample_rate = kRate;
    si->port_info.dai_info.channels    = static_cast<uint8_t>(kCapChannels);
    si->port_info.dai_info.bit_width   = 16u;

    si->port_info.ul_peri_sel.l_i2s_idx    = 9u;
    si->port_info.ul_peri_sel.l_i2s_chn    = 0u;
    si->port_info.ul_peri_sel.r_i2s_idx    = 9u;
    si->port_info.ul_peri_sel.r_i2s_chn    = 1u;
    si->port_info.ul_peri_sel.i2s9_slot    = 0x0Fu;
    si->port_info.ul_peri_sel.ch_map_info0 = 0x00003210u;
    si->port_info.ul_peri_sel.ch_map_info1 = 0u;
}

static inline uint32_t smemReadWOff(const volatile uint8_t *base)
{
    return base ? *reinterpret_cast<const volatile uint32_t *>(base + 4u) : 0u;
}

static inline void smemWriteROff(volatile uint8_t *base, uint32_t rOff)
{
    if (base) *reinterpret_cast<volatile uint32_t *>(base + 0u) = rOff;
}

static O1AudOps makeOps(JinghuAudioCtx *e)
{
    O1AudOps ops = {};
    ops.ctx         = e;
    ops.i2c_rd32_be = i2cRd32BeImpl;
    ops.i2c_wr32_be = i2cWr32BeImpl;
    ops.i2c_rd_blk  = i2cRdBlkImpl;
    ops.i2c_wr_blk  = i2cWrBlkImpl;
    ops.gpio_set    = gpioSetImpl;
    ops.delay_us    = delayUsImpl;
    return ops;
}

static bool enableMldo7Va()
{
    int rc0 = jinghu_spmi_ch1_write8(O1AUD_PMIC_MLDO7_SW_VSET, O1AUD_PMIC_MLDO7_VSET_1800MV);
    int rc1 = jinghu_spmi_ch1_write8(O1AUD_PMIC_MLDO7_LP_REG, 0x00u);
    int rc2 = jinghu_spmi_ch1_write8(O1AUD_PMIC_MLDO7_PWR_REG, 0x01u);
    IOSleep(2);
    uint8_t pwrRb = 0u, vsetRb = 0u;
    int rc3 = jinghu_spmi_ch1_read8(O1AUD_PMIC_MLDO7_PWR_REG, &pwrRb);
    int rc4 = jinghu_spmi_ch1_read8(O1AUD_PMIC_MLDO7_VR_VSET, &vsetRb);
    bool ok = (rc0 == 0 && rc1 == 0 && rc2 == 0 && rc3 == 0 && rc4 == 0 && (pwrRb & 0x80u) != 0u);
    printf("[JINGHU_AUD] PMIC MLDO7 (1.8V VA) ok=%u pwr=0x%02x vset=0x%02x rc=(%d,%d,%d,%d,%d)\n",
           ok ? 1u : 0u, pwrRb, vsetRb, rc0, rc1, rc2, rc3, rc4);
    return ok;
}

static void loadAllHaloDsp(JinghuAudioCtx *e)
{
    O1AudOps ops = makeOps(e);
    uint32_t calrRaw[8] = {};
    if (jinghu_fw_crus_calr_sz >= 32u) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            calrRaw[i] = o1halo_rd_le32(jinghu_fw_crus_calr + i * 4u);
        }
    }
    /* Map e->aud.pa[0..7] (WUL,WUR,TUL,TUR,WDL,WDR,TDL,TDR) -> crus_calr.bin slot index */
    static const uint8_t paToCalr[8] = { 0u, 1u, 4u, 5u, 2u, 3u, 6u, 7u };
    const uint8_t *bin1Ptr[8] = {
        jinghu_fw_wul_bin, jinghu_fw_wur_bin, jinghu_fw_tul_bin, jinghu_fw_tur_bin,
        jinghu_fw_wdl_bin, jinghu_fw_wdr_bin, jinghu_fw_tdl_bin, jinghu_fw_tdr_bin,
    };
    const uint32_t bin1Len[8] = {
        jinghu_fw_wul_bin_sz, jinghu_fw_wur_bin_sz, jinghu_fw_tul_bin_sz, jinghu_fw_tur_bin_sz,
        jinghu_fw_wdl_bin_sz, jinghu_fw_wdr_bin_sz, jinghu_fw_tdl_bin_sz, jinghu_fw_tdr_bin_sz,
    };
    const uint8_t *bin2Ptr[8] = {
        nullptr, nullptr, jinghu_fw_tul_delta, jinghu_fw_tur_delta,
        nullptr, nullptr, jinghu_fw_tdl_delta, jinghu_fw_tdr_delta,
    };
    const uint32_t bin2Len[8] = {
        0u, 0u, jinghu_fw_tul_delta_sz, jinghu_fw_tur_delta_sz,
        0u, 0u, jinghu_fw_tdl_delta_sz, jinghu_fw_tdr_delta_sz,
    };

    e->aud.pa_dsp_mask = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (!e->aud.pa[i].present) continue;
        bool isL45 = (e->aud.pa[i].chip_type == O1AUDIO_PA_CS35L45_TWEETER);
        const uint8_t *wmfw = isL45 ? jinghu_fw_cs35l45_wmfw : jinghu_fw_cs35l43_wmfw;
        uint32_t wmfwLen    = isL45 ? jinghu_fw_cs35l45_wmfw_sz : jinghu_fw_cs35l43_wmfw_sz;
        O1AudStatus drc = jinghu_halo_boot_one_pa(
            &ops, &e->aud, i, wmfw, wmfwLen,
            bin1Ptr[i], bin1Len[i], bin2Ptr[i], bin2Len[i],
            calrRaw[paToCalr[i]], &e->haloDsp[i]);
        printf("[JINGHU_AUD] HALO[%u:%s] rc=%d run=%u hst=%u cspl=%u cal=0x%x blks=%u\n",
               i, e->aud.pa[i].label, static_cast<int>(drc),
               e->haloDsp[i].running, e->haloDsp[i].halo_state,
               e->haloDsp[i].cspl_state, e->haloDsp[i].cal_r,
               e->haloDsp[i].blocks_written);
    }
    jinghu_audio_dsp_mask = e->aud.pa_dsp_mask;
    printf("[JINGHU_AUD] HALO_DSP complete: pa_mask=0x%02x dsp_mask=0x%02x\n",
           e->aud.pa_present_mask, e->aud.pa_dsp_mask);
}

/* Audio v1.7-s4: W1C clear all sticky IRQ latches on both CS35L43 woofers & CS35L45 tweeters */
static void jinghuSmartPaClearStickyIrqs(const O1AudOps *ops, const O1AudState *st)
{
    if (!ops || !st) return;
    for (uint32_t i = 0u; i < st->pa_count; ++i) {
        const O1AUDIO_PA_STATUS *pa = &st->pa[i];
        if (!pa->present) continue;
        if (pa->chip_type == O1AUDIO_PA_CS35L43_WOOFER) {
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_1, 0xFFFFFFFFu);
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_2, 0xFFFFFFFFu);
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, kCs35l43RegIrq1Eint3,    0xFFFFFFFFu);
        } else if (pa->chip_type == O1AUDIO_PA_CS35L45_TWEETER) {
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, CS35L45_REG_IRQ1_EINT_1, 0xFFFFFFFFu);
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, kCs35l45RegIrq1Eint2,    0xFFFFFFFFu);
            (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, kCs35l45RegIrq1Eint3,    0xFFFFFFFFu);
        }
    }
}

/* Audio v1.7-s4: Post-Halo hardware safety hardening (strictly separated CS35L43 vs CS35L45!) */
static void jinghuSmartPaApplyV17Safety(JinghuAudioCtx *e)
{
    if (!e) return;
    O1AudOps ops = makeOps(e);
    uint32_t ngEn = 1u;
    (void)PE_parse_boot_argn("jinghu-audio-ng", &ngEn, sizeof(ngEn));

    uint32_t wConfigured = 0u, tFenced = 0u;
    uint32_t sampleAc = 0u, sampleWd = 0u, sampleEn2 = 0u, sampleNg = 0u;

    for (uint32_t i = 0u; i < e->aud.pa_count; ++i) {
        O1AUDIO_PA_STATUS *pa = &e->aud.pa[i];
        if (!pa->present) continue;

        if (pa->chip_type == O1AUDIO_PA_CS35L43_WOOFER) {
            /* 1. Ensure AMP_CTRL bit 15 (AMP_HPF_PCM_EN hardware DC blocker) stays armed & preserved */
            uint32_t ac = 0u;
            if (o1aud_pa_rd32(&ops, &e->aud, pa->bus_id, pa->addr7, CS35L43_REG_AMP_CTRL, &ac) == O1AUD_OK) {
                uint32_t nextAc = ac | kCs35l43AmpHpfPcmEn;
                if (nextAc != ac) {
                    (void)o1aud_pa_wr32(&ops, &e->aud, pa->bus_id, pa->addr7, CS35L43_REG_AMP_CTRL, nextAc);
                }
                pa->boot_amp_ctrl |= kCs35l43AmpHpfPcmEn;
                if (wConfigured == 0u) sampleAc = nextAc;
            }

            /* 2. ALIVE_DCIN_WD (0x7424): exact Android cs35l43.c normal status-only DC watchdog (WD_MODE=0|THLD=1|EN=1) */
            uint32_t wd = 0u;
            if (o1aud_pa_rd32(&ops, &e->aud, pa->bus_id, pa->addr7, CS35L43_REG_ALIVE_DCIN_WD, &wd) == O1AUD_OK) {
                uint32_t nextWd = (wd & ~0x00000C7Fu) | 0x00000003u;
                if (nextWd != wd) {
                    (void)o1aud_pa_wr32(&ops, &e->aud, pa->bus_id, pa->addr7, CS35L43_REG_ALIVE_DCIN_WD, nextWd);
                }
                if (wConfigured == 0u) sampleWd = nextWd;
            }

            /* 3. BLOCK_ENABLES2 (0x201C): RMW-set VPBR_EN (bit 12) | AMP_DRE_EN (bit 20), preserving Halo DSP bits */
            uint32_t en2 = 0u;
            if (o1aud_pa_rd32(&ops, &e->aud, pa->bus_id, pa->addr7, kCs35l43RegBlockEn2, &en2) == O1AUD_OK) {
                uint32_t nextEn2 = en2 | kCs35l43BlkEn2Safety;
                if (nextEn2 != en2) {
                    (void)o1aud_pa_wr32(&ops, &e->aud, pa->bus_id, pa->addr7, kCs35l43RegBlockEn2, nextEn2);
                }
                if (wConfigured == 0u) sampleEn2 = nextEn2;
            }

            /* 4. NG_CONFIG (0x6808): stock jinghu 0x3F75 (-114 dBFS, 800 ms hold) for zero idle hiss */
            if (ngEn != 0u) {
                (void)o1aud_pa_wr32(&ops, &e->aud, pa->bus_id, pa->addr7, CS35L43_REG_NG_CONFIG, kCs35l43NgConfigStock);
                if (wConfigured == 0u) sampleNg = kCs35l43NgConfigStock;
            }
            wConfigured++;
        } else if (pa->chip_type == O1AUDIO_PA_CS35L45_TWEETER) {
            /* Fail-closed tweeter gate: if Halo DSP did not boot on this CS35L45, lock strictly muted */
            if ((e->aud.pa_dsp_mask & (1u << i)) == 0u) {
                o1aud_smartpa_mute_one(&ops, &e->aud, pa);
                tFenced++;
            }
        }
    }

    jinghuSmartPaClearStickyIrqs(&ops, &e->aud);
    jinghu_audio_v17_ok = (wConfigured > 0u) ? 1u : 0u;
    printf("[JINGHU_AUD] v1.7-s4 safety armed: l43=%u l45_fenced=%u ac=0x%08x wd=0x%08x en2=0x%08x ng=0x%04x\n",
           wConfigured, tFenced, sampleAc, sampleWd, sampleEn2, sampleNg);
}

/* Audio v1.7-s4: Live EINT1/STS1/EINT2/STS2/EINT3 health monitor across all 8 SmartPAs.
 * Returns true if a real hardware fault tripped (all amps are immediately muted & powered down). */
static bool jinghuSmartPaCheckV17Health(const O1AudOps *ops, O1AudState *st, uint32_t *startupDcClearedMask)
{
    if (!ops || !st) return false;
    bool anyFault = false;

    for (uint32_t i = 0u; i < st->pa_count; ++i) {
        O1AUDIO_PA_STATUS *pa = &st->pa[i];
        if (!pa->present) continue;

        if (pa->chip_type == O1AUDIO_PA_CS35L43_WOOFER) {
            uint32_t eint1 = 0u, sts1 = 0u, eint2 = 0u, sts2 = 0u, eint3 = 0u;
            if (o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_1, &eint1) != O1AUD_OK ||
                o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, kCs35l43RegIrq1Sts1,    &sts1)  != O1AUD_OK) {
                continue;
            }
            (void)o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_2, &eint2);
            (void)o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, kCs35l43RegIrq1Sts2,    &sts2);
            (void)o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, kCs35l43RegIrq1Eint3,   &eint3);

            bool fatal = false;
            if (((eint1 | sts1) & kCs35l43Eint1FatalHw) != 0u) {
                fatal = true; /* AMP_SHORT | TEMP_ERR | BST_SHORT | BST_DCM_UVP | BST_OVP */
            } else if ((sts1 & kCs35l43Eint1DcRise) != 0u) {
                fatal = true; /* Live DC active right now */
            } else if ((eint1 & kCs35l43Eint1DcRise) != 0u) {
                const uint32_t bit = (1u << i);
                const bool alreadyCleared = startupDcClearedMask && ((*startupDcClearedMask & bit) != 0u);
                const bool selfClearedStartup =
                    !alreadyCleared &&
                    ((eint1 & kCs35l43Eint1DcFall) != 0u) &&
                    ((eint1 & kCs35l43Eint1GlobalEnA) != 0u);
                if (selfClearedStartup) {
                    /* Exact Android cs35l43.c:2644-2647 double-W1C clear + immediate re-verify */
                    (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_1, kCs35l43Eint1StartupW1c);
                    (void)o1aud_pa_wr32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_1, kCs35l43Eint1StartupW1c);
                    if (startupDcClearedMask) *startupDcClearedMask |= bit;
                    __atomic_fetch_add(&jinghu_audio_v17_dc_w1c, 1u, __ATOMIC_RELAXED);
                    uint32_t re1 = 0u, rs1 = 0u;
                    (void)o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, CS35L43_REG_IRQ1_EINT_1, &re1);
                    (void)o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, kCs35l43RegIrq1Sts1,    &rs1);
                    if (((re1 | rs1) & kCs35l43Eint1AllErrors) != 0u) {
                        eint1 = re1;
                        sts1 = rs1;
                        fatal = true;
                    }
                } else {
                    fatal = true; /* Un-fallen, mid-stream, or repeated DC fault */
                }
            }
            if ((eint2 & kCs35l43Eint2PllUnlock) != 0u && (sts2 & kCs35l43Sts2PllLock) == 0u) {
                fatal = true;
            }
            if ((eint3 & kCs35l43Eint3Critical) != 0u) {
                fatal = true;
            }
            if (fatal) {
                pa->fault_flags = (eint1 | sts1) & kCs35l43Eint1AllErrors;
                if (pa->fault_flags == 0u) pa->fault_flags = 1u;
                printf("[JINGHU_AUD] CRITICAL v1.7-s4 FAULT PA[%u:%s] i2c%u@0x%02x e1=0x%08x s1=0x%08x e2=0x%08x s2=0x%08x e3=0x%08x\n",
                       i, pa->label, pa->bus_id, pa->addr7, eint1, sts1, eint2, sts2, eint3);
                anyFault = true;
            }
        } else if (pa->chip_type == O1AUDIO_PA_CS35L45_TWEETER && ((st->pa_dsp_mask & (1u << i)) != 0u)) {
            uint32_t e1 = 0u;
            if (o1aud_pa_rd32(ops, st, pa->bus_id, pa->addr7, CS35L45_REG_IRQ1_EINT_1, &e1) == O1AUD_OK) {
                if ((e1 & kCs35l45Eint1FatalHw) != 0u) {
                    pa->fault_flags = e1 & kCs35l45Eint1FatalHw;
                    printf("[JINGHU_AUD] CRITICAL v1.7-s4 CS35L45 FAULT PA[%u:%s] i2c%u@0x%02x e1=0x%08x\n",
                           i, pa->label, pa->bus_id, pa->addr7, e1);
                    anyFault = true;
                }
            }
        }
    }

    if (anyFault) {
        o1aud_smartpa_mute_all_and_powerdown(ops, st);
        st->fault_auto_mute_cnt++;
        __atomic_fetch_add(&jinghu_audio_v17_faults, 1u, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

static int adspVotePower(JinghuAudioCtx *e, bool on)
{
    if (!e->voteMng.va) return -1;
    const uint32_t bit = 1u << O1AUD_VOTE_ASP_ARB;
    for (uint32_t t = 0u; t < 200u; ++t) {
        if ((e->voteMng.rd32(O1AUD_VOTE_M1_ACK) & bit) != 0u) break;
        IOSleep(1);
    }
    e->voteMng.wr32(O1AUD_VOTE_M1_MSG_ARB2 + 0x0u, O1AUD_VOTE_ASP_REG_ID);
    e->voteMng.wr32(O1AUD_VOTE_M1_MSG_ARB2 + 0x4u, on ? 1u : 0u);
    e->voteMng.wr32(O1AUD_VOTE_M1_MSG_ARB2 + 0x8u, 0xFFu);
    e->voteMng.wr32(O1AUD_VOTE_M1_MSG_ARB2 + 0xCu, 0u);
    e->voteMng.wr32(O1AUD_VOTE_M1_EN, bit);
    bool acked = false;
    for (uint32_t t = 0u; t < 500u; ++t) {
        if ((e->voteMng.rd32(O1AUD_VOTE_M1_ACK) & bit) != 0u) { acked = true; break; }
        IOSleep(1);
    }
    if (!acked) return -3;
    e->adspVoteRc = e->voteMng.rd32(O1AUD_VOTE_M1_MSG_ARB2 + 0x8u);
    return (e->adspVoteRc == 0u) ? 0 : -4;
}

static int adspCopyImage()
{
    constexpr uint32_t kChunk = 0x100000u; /* 1 MiB */
    for (uint32_t off = 0u; off < O1AUD_ADSP_IMG_SIZE; off += kChunk) {
        OSSharedPtr<IOMemoryDescriptor> sDesc(
            IOMemoryDescriptor::withPhysicalAddress(O1AUD_PA_ADSP_IMG + off, kChunk, kIODirectionIn), OSNoRetain);
        OSSharedPtr<IOMemoryDescriptor> dDesc(
            IOMemoryDescriptor::withPhysicalAddress(O1AUD_PA_ADSP_RUN + off, kChunk, kIODirectionOut), OSNoRetain);
        if (!sDesc || !dDesc) return -1;
        IOMemoryMap *sMap = sDesc->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        IOMemoryMap *dMap = dDesc->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!sMap || !dMap) {
            if (sMap) sMap->release();
            if (dMap) dMap->release();
            return -2;
        }
        const volatile uint64_t *src = reinterpret_cast<const volatile uint64_t *>(sMap->getVirtualAddress());
        volatile uint64_t *dst       = reinterpret_cast<volatile uint64_t *>(dMap->getVirtualAddress());
        for (uint32_t i = 0u; i < kChunk / 8u; ++i) dst[i] = src[i];
        __asm__ volatile("dsb sy" ::: "memory");
        dMap->release();
        sMap->release();
    }
    return 0;
}

static int adspBoot(JinghuAudioCtx *e)
{
    if (e->adspBooted) return 0;
    if (!e->voteMng.va || !e->lpisActrl.va || !e->ipc.va || !e->adspMbx.va || !e->adspDma.va) return -1;

    uint32_t magic = 0u;
    {
        OSSharedPtr<IOMemoryDescriptor> hDesc(
            IOMemoryDescriptor::withPhysicalAddress(O1AUD_PA_ADSP_IMG, 0x1000u, kIODirectionIn), OSNoRetain);
        if (hDesc) {
            IOMemoryMap *hMap = hDesc->map(kIOMapAnywhere | kIOMapInhibitCache);
            if (hMap) {
                magic = *reinterpret_cast<const volatile uint32_t *>(hMap->getVirtualAddress());
                __asm__ volatile("dsb ld" ::: "memory");
                hMap->release();
            }
        }
    }
    e->aud.adsp_shmem_magic = magic;
    if (magic == 0u || magic == 0xFFFFFFFFu) {
        printf("[JINGHU_AUD] ADSP boot aborted: no preloaded image @ 0x41680000 (magic=0x%08x)\n", magic);
        return -2;
    }

    uint32_t curSt = e->lpisActrl.rd32(O1AUD_LPIS_AUDSYS_PWR_STATE);
    if (curSt != 1u && curSt != 2u) {
        if (adspCopyImage() != 0) return -3;
        o1aud_mbx_init(e->adspMbx.va, static_cast<uint32_t>(O1AUD_PA_ADSP_MBX));
    }
    e->lpisActrl.wr32(O1AUD_LPIS_ACPU2ADSP_IRQ_LOCK, 1u);
    if (curSt == 3u) {
        for (uint32_t t = 0u; t < 500u; ++t) {
            if (e->lpisActrl.rd32(O1AUD_LPIS_AUDSYS_PD_DONE) == 0u) break;
            IOSleep(1);
        }
    }
    if (curSt != 1u && curSt != 2u) {
        int vrc = adspVotePower(e, true);
        if (vrc != 0) {
            printf("[JINGHU_AUD] ADSP vote_mng failed rc=%d ack=0x%x\n", vrc, e->adspVoteRc);
            return -4;
        }
    }

    uint32_t pwrSt = e->lpisActrl.rd32(O1AUD_LPIS_AUDSYS_PWR_STATE);
    for (uint32_t t = 0u; t < 1000u && pwrSt != 1u && pwrSt != 2u; ++t) {
        IOSleep(1);
        pwrSt = e->lpisActrl.rd32(O1AUD_LPIS_AUDSYS_PWR_STATE);
    }
    e->adspBooted = (pwrSt == 1u || pwrSt == 2u) ? 1u : 0u;
    printf("[JINGHU_AUD] ADSP boot magic=0x%08x prev_st=%u pwr_st=%u vote_rc=%u booted=%u\n",
           magic, curSt, pwrSt, e->adspVoteRc, e->adspBooted);
    return e->adspBooted ? 0 : -5;
}

static int ipcSendAdsp(JinghuAudioCtx *e, const O1AudAdspMsg *msg, uint32_t len)
{
    if (!e->ipc.va || !e->adspMbx.va || !msg) return -1;
    if (o1aud_mbx_put(e->adspMbx.va, msg, len) != 0) return -2;

    const uint32_t m = O1AUD_IPC_TX_MBOX;
    const uint32_t srcMask = 1u << O1AUD_IPC_SRC_CHN;
    const uint32_t dstMask = 1u << O1AUD_IPC_DST_CHN;
    const uint32_t base = m * 0x40u;

    for (uint32_t t = 0u; t < 200u; ++t) {
        if (e->ipc.rd32(base + 0x00u) == 0u) break;
        IODelay(500);
    }
    bool gotSrc = false;
    for (uint32_t t = 0u; t < 10u; ++t) {
        e->ipc.wr32(base + 0x00u, srcMask);
        if (e->ipc.rd32(base + 0x00u) == srcMask) { gotSrc = true; break; }
        IODelay(10);
    }
    if (!gotSrc) return -3;

    e->ipc.wr32(base + 0x10u, 0u);
    e->ipc.wr32(base + 0x04u, dstMask);
    e->ipc.wr32(base + 0x14u, dstMask | srcMask);

    uint32_t copyBytes = (len > 60u) ? 60u : len;
    uint32_t nwords = (copyBytes + 3u) / 4u;
    const uint8_t *raw = reinterpret_cast<const uint8_t *>(msg);
    for (uint32_t w = 0u; w < 15u; ++w) {
        uint32_t val = 0u;
        if (w < nwords) {
            for (uint32_t b = 0u; b < 4u; ++b) {
                uint32_t idx = w * 4u + b;
                if (idx < copyBytes) val |= static_cast<uint32_t>(raw[idx]) << (b * 8u);
            }
        }
        uint32_t drOff = (w < 7u) ? (base + 0x24u + w * 4u)
                                  : (0x0A00u + m * 0x20u + (w - 7u) * 4u);
        e->ipc.wr32(drOff, val);
    }

    e->ipc.wr32(base + 0x20u, 1u);
    bool acked = false;
    for (uint32_t t = 0u; t < 400u; ++t) {
        if ((e->ipc.rd32(base + 0x20u) & 2u) != 0u) { acked = true; break; }
        IODelay(500);
    }
    e->ipc.wr32(base + 0x08u, srcMask);
    e->ipc.wr32(base + 0x20u, 0u);
    e->ipc.wr32(base + 0x00u, 0u);
    e->ipcTxCnt++;
    return acked ? 0 : -4;
}

static int ipcPollRx(JinghuAudioCtx *e, O1AudAdspMsg *outMsg)
{
    if (!e->ipc.va || !e->adspMbx.va) return 0;
    const uint32_t rbase = O1AUD_IPC_RX_MBOX * 0x40u;
    const uint32_t srcMask = 1u << O1AUD_IPC_SRC_CHN;
    if (e->ipc.rd32(rbase + 0x20u) == 1u) {
        e->ipc.wr32(rbase + 0x08u, srcMask);
        if (e->ipc.rd32(rbase + 0x10u) == 0u) {
            e->ipc.wr32(rbase + 0x20u, 2u);
        }
    }
    int got = o1aud_mbx_get(e->adspMbx.va, outMsg);
    if (got == 1) {
        e->ipcRxCnt++;
        return 1;
    }
    return 0;
}

static uint64_t udiv128By64(uint64_t hi, uint64_t lo, uint64_t den)
{
    if (den == 0u) return 0u;
    uint64_t q = 0u;
    uint64_t r = hi % den;
    for (int i = 63; i >= 0; --i) {
        uint64_t bit = (lo >> i) & 1u;
        bool carry = (r >> 63) != 0u;
        r = (r << 1) | bit;
        if (carry || r >= den) {
            r -= den;
            q |= (1ULL << i);
        }
    }
    return q;
}

static uint64_t framesNow(const ShengAudioControl *c)
{
    if (!c || !c->ticks_per_frame_q32) return 0u;
    const uint64_t now = mach_absolute_time();
    const uint64_t anchor = c->out_anchor_host;
    if (now <= anchor) return 0u;
    const uint64_t dt = now - anchor;
    return udiv128By64(dt >> 32, dt << 32, c->ticks_per_frame_q32);
}

static bool allocSharedBuffers(JinghuAudioCtx *e)
{
    const IOOptionBits shOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    e->ctlDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shOpts, 4096u, 4096u);
    e->outDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, shOpts, kRingFrames * kChannels * sizeof(int16_t), 4096u);
    e->inDesc  = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, shOpts, kRingFrames * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t), 4096u);
    if (!e->ctlDesc || !e->outDesc || !e->inDesc) return false;

    memset(e->ctlDesc->getBytesNoCopy(), 0, e->ctlDesc->getLength());
    memset(e->outDesc->getBytesNoCopy(), 0, e->outDesc->getLength());
    memset(e->inDesc->getBytesNoCopy(),  0, e->inDesc->getLength());

    e->ctl     = static_cast<ShengAudioControl *>(e->ctlDesc->getBytesNoCopy());
    e->outRing = static_cast<int16_t *>(e->outDesc->getBytesNoCopy());
    e->inRing  = static_cast<int16_t *>(e->inDesc->getBytesNoCopy());

    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    ShengAudioControl *c = e->ctl;
    c->rate               = kRate;
    c->out_channels       = kChannels;
    c->in_channels        = SHENG_AUDIO_IN_CHANNELS;
    c->period_frames      = kPeriodFrames;
    c->ring_frames        = kRingFrames;
    c->lead_frames        = kLeadFrames;
    c->in_lead_frames     = kLeadFrames;
    c->zero_period_frames = kRingFrames; /* Must match ShengAudioPlugIn initial gZeroPeriod (65536) to prevent 170ms HALS_IORawClock re-anchors */
    const uint64_t num = 1000000000ULL * static_cast<uint64_t>(tb.denom);
    const uint64_t den = static_cast<uint64_t>(kRate) * static_cast<uint64_t>(tb.numer);
    c->ticks_per_frame_q32 = udiv128By64(num >> 32, num << 32, den);
    c->out_anchor_host    = mach_absolute_time();
    c->in_anchor_host     = c->out_anchor_host;
    c->effects_mode       = 0u;
    c->volume_gain_q24    = (1u << 24);
    c->drift_min          = 0x7FFFFFFF;
    c->drift_max          = -0x7FFFFFFF;
    c->version            = SHENG_AUDIO_VERSION;
    __atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

static bool probeHardware(JinghuAudioCtx *e)
{
    o1aud_state_init(&e->aud, O1AUDIO_TARGET_ID_JINGHU);
    o1aud_linear_cond_init(&e->cond);

    jinghu_audio_stage = 1u;
    bool mapped =
        e->periCrg.mapDev(O1AUD_PA_PERI_CRG,        0x1000u, 0x800u) &&
        e->periIom.mapDev(O1AUD_PA_PERI_IOM,        0x1000u, 0x800u) &&
        e->lpisIoc.mapDev(O1AUD_PA_LPIS_IOC,        0x1000u, 0x800u) &&
        e->lpisIom.mapDev(O1AUD_PA_LPIS_IOM,        0x1000u, 0x800u) &&
        e->lmsCrg.mapDev(kPaLmsCrg,                 0x1000u, 0x800u) &&
        e->gpioLpis.mapDev(O1AUD_PA_GPIO_LPIS,      0x1000u, 0x1000u) &&
        e->gpioPeri.mapDev(O1AUD_PA_GPIO_PERI,      0x1000u, 0x1000u) &&
        e->i2c0.mapDev(O1AUD_PA_I2C0,               0x1000u, 0x1000u) &&
        e->i2c1.mapDev(O1AUD_PA_I2C1,               0x1000u, 0x1000u) &&
        e->i2c2.mapDev(kPaI2c2,                     0x1000u, 0x1000u) &&
        e->voteMng.mapDev(O1AUD_PA_VOTE_MNG_LPCTRL, 0x1000u, 0x1000u) &&
        e->lpisActrl.mapDev(O1AUD_PA_LPIS_ACTRL,    0x1000u, 0x1000u) &&
        e->ipc.mapDev(O1AUD_PA_PERI_IPC1_NS,        0x1000u, 0x1000u) &&
        e->adspMbx.mapWc(O1AUD_PA_ADSP_MBX,         O1AUD_ADSP_MBX_SIZE) &&
        e->adspDma.mapWc(O1AUD_PA_ADSP_PCM_DMA,     kAdspDmaMapSize);
    if (!mapped) {
        jinghu_audio_err = -10;
        printf("[JINGHU_AUD] FAIL: MMIO/ADSP mapping failed\n");
        return false;
    }

    jinghu_audio_stage = 2u;
    bool mldo7Ok = enableMldo7Va();
    jinghu_audio_mldo7_ok = mldo7Ok ? 1u : 0u;

    bool clk0 = periI2cEnableClk(e, 0u);
    bool clk1 = periI2cEnableClk(e, 1u);

    e->periIom.wr32(O1AUD_PERI_IOM_GPIO116_I2C0, 1u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO117_I2C0, 1u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO120_I2C1, 1u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO121_I2C1, 1u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO109, 0u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO110, 0u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO122, 0u);
    e->periIom.wr32(O1AUD_PERI_IOM_GPIO155, 0u);
    for (uint32_t i = 0u; i < 4u; ++i) {
        e->lpisIom.wr32(O1AUD_LPIS_IOM_I2S7_BASE + i * 4u, 2u);
        e->lpisIom.wr32(O1AUD_LPIS_IOM_I2S8_BASE + i * 4u, 2u);
    }
    e->lpisIom.wr32(O1AUD_LPIS_IOM_GPIO066, 0u);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_BOOST_EN, 0);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_LEN0, 1);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_LEN1, 1);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_LEN2, 1);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_PA_ALL_RST, 0);
    IOSleep(3);
    (void)gpioSetImpl(e, O1AUD_GPIO_JINGHU_PA_ALL_RST, 1);
    IOSleep(210);

    jinghu_audio_stage = 3u;
    O1AudOps ops = makeOps(e);
    e->aud.pa_present_mask = 0u;
    for (uint32_t i = 0u; i < e->aud.pa_count; ++i) {
        (void)o1aud_smartpa_init_one(&ops, &e->aud, i);
    }
    o1aud_smartpa_mute_all_and_powerdown(&ops, &e->aud);
    jinghu_audio_pa_mask = e->aud.pa_present_mask;

    printf("[JINGHU_AUD] SmartPA probe clk=(%u,%u) pa_mask=0x%02x (WUL=%06x WUR=%06x TUL=%06x TUR=%06x WDL=%06x WDR=%06x TDL=%06x TDR=%06x)\n",
           clk0 ? 1u : 0u, clk1 ? 1u : 0u, e->aud.pa_present_mask,
           e->aud.pa[0].devid & 0xFFFFFFu, e->aud.pa[1].devid & 0xFFFFFFu,
           e->aud.pa[2].devid & 0xFFFFFFu, e->aud.pa[3].devid & 0xFFFFFFu,
           e->aud.pa[4].devid & 0xFFFFFFu, e->aud.pa[5].devid & 0xFFFFFFu,
           e->aud.pa[6].devid & 0xFFFFFFu, e->aud.pa[7].devid & 0xFFFFFFu);

    /* Boot stock Cirrus Halo DSP firmware + per-speaker tuning + factory ReDC across all 8 PAs! */
    loadAllHaloDsp(e);

    /* Apply Audio v1.7-s4 hardware safety (DC blocker, normal DC watchdog, DRE/VPBR, stock NG, W1C IRQs) */
    jinghuSmartPaApplyV17Safety(e);

    /* Non-fatal probe of CS47L92 onboard microphone codec (I2C2 @ 0x1A); never blocks 8-speaker playback! */
    bool micOk = cs47ProbeAndConfig(e);
    e->micReady = micOk ? 1u : 0u;
    jinghu_audio_mic_ok = micOk ? 1u : 0u;

    jinghu_audio_stage = 4u;
    int arc = adspBoot(e);
    jinghu_audio_adsp_ok = (arc == 0 && e->adspBooted != 0u) ? 1u : 0u;
    if (arc != 0) {
        jinghu_audio_err = arc;
        printf("[JINGHU_AUD] WARN: ADSP boot failed rc=%d\n", arc);
        return false;
    }

    jinghu_audio_stage = 5u;
    return (e->aud.pa_present_mask & 0x33u) != 0u;
}

static uint32_t pullPeriodFromSharedRing(JinghuAudioCtx *e, uint64_t periodIdx, int16_t *dst)
{
    const uint64_t framePos = periodIdx * kPeriodFrames;
    const uint32_t at = static_cast<uint32_t>(framePos % kRingFrames);
    const uint32_t head = (kRingFrames - at < kPeriodFrames) ? (kRingFrames - at) : kPeriodFrames;
    const bool muted = (__atomic_load_n(&e->ctl->state, __ATOMIC_ACQUIRE) & kOutMutedBit) != 0u;

    if (muted) {
        memset(dst, 0, kPeriodBytes);
    } else {
        memcpy(dst, e->outRing + at * kChannels, head * kChannels * sizeof(int16_t));
        if (head < kPeriodFrames) {
            memcpy(dst + head * kChannels, e->outRing, (kPeriodFrames - head) * kChannels * sizeof(int16_t));
        }
    }
    memset(e->outRing + at * kChannels, 0, head * kChannels * sizeof(int16_t));
    if (head < kPeriodFrames) {
        memset(e->outRing, 0, (kPeriodFrames - head) * kChannels * sizeof(int16_t));
    }
    __atomic_store_n(&e->ctl->out_consumed, (periodIdx + 1u) * kPeriodFrames, __ATOMIC_RELEASE);
    __atomic_store_n(&e->ctl->out_frames, e->ctl->out_frames + kPeriodFrames, __ATOMIC_RELEASE);

    /* Track late HAL writes & unexpected zero holes (same diagnostics as UniXNU-sheng AudioProbe) */
    const uint64_t written = __atomic_load_n(&e->ctl->out_written, __ATOMIC_ACQUIRE);
    if (!muted && written < (periodIdx + 1u) * kPeriodFrames && e->ctl->out_written_host != 0u) {
        e->ctl->out_late = e->ctl->out_late + 1u;
    } else if (!muted && written >= (periodIdx + 1u) * kPeriodFrames) {
        uint32_t zrun = 0u, maxZ = 0u, loud = 0u;
        for (uint32_t f = 0u; f < kPeriodFrames; ++f) {
            bool q = (dst[2u * f] == 0 && dst[2u * f + 1u] == 0);
            zrun = q ? (zrun + 1u) : 0u;
            if (zrun > maxZ) maxZ = zrun;
            if (!q) loud++;
        }
        if (maxZ >= 64u && loud > 0u) {
            e->ctl->out_holes = e->ctl->out_holes + 1u;
        }
    }

    (void)o1aud_condition_wavert_pcm16(&e->cond, dst, kPeriodFrames);

    uint32_t peak = 0u;
    for (uint32_t i = 0u; i < kPeriodFrames * kChannels; ++i) {
        int32_t v = dst[i];
        uint32_t a = static_cast<uint32_t>(v < 0 ? -v : v);
        if (a > peak) peak = a;
    }
    return peak;
}

static inline void copyPeriodToAdspDma(volatile uint8_t *slot, const int16_t *src)
{
    volatile uint64_t *d64 = reinterpret_cast<volatile uint64_t *>(slot);
    const uint64_t *s64 = reinterpret_cast<const uint64_t *>(src);
    constexpr uint32_t kWords = kPeriodBytes / sizeof(uint64_t);
    for (uint32_t i = 0u; i < kWords; ++i) {
        d64[i] = s64[i];
    }
}

static inline void copyAdspDmaToCapScratch(int16_t *dst, const volatile uint8_t *slot)
{
    uint64_t *d64 = reinterpret_cast<uint64_t *>(dst);
    const volatile uint64_t *s64 = reinterpret_cast<const volatile uint64_t *>(slot);
    constexpr uint32_t kWords = kCapPeriodBytes / sizeof(uint64_t);
    __asm__ volatile("dsb ld" ::: "memory");
    for (uint32_t i = 0u; i < kWords; ++i) {
        d64[i] = s64[i];
    }
}

static void runUnifiedAudioSession(JinghuAudioCtx *e)
{
    O1AudOps ops = makeOps(e);
    volatile uint8_t *capBase = e->adspDma.va + kAdspCapDmaOff;

    /* Output stream state */
    bool outHwOn = false;
    bool outWasActive = false;
    uint32_t outPutBlocks = 0u, outRelBlocks = 0u;
    uint64_t outNextPeriod = 0u;
    uint32_t outActiveRunBlocks = 0u;
    bool outBaseLeadValid = false;
    int64_t outBaseLead = 0;
    uint32_t outIdleWarmBlocks = 0u, outWarmHits = 0u, outUnderruns = 0u;
    uint32_t outFaultTick = 0u, outMaxPeak = 0u;
    uint32_t outStartupDcClearedMask = 0u;
    bool     outInitialHealthChecked = false;
    uint32_t outStartResyncs = 0u, outStartLate = 0u, outStartHoles = 0u, outStartDrops = 0u;

    /* Input (CS47L92 + TDM9) capture state */
    bool inHwOn = false;
    bool inFailedForReq = false;
    uint32_t inPutBlocks = 0u;       /* AP-owned smem.r_off: free capture slots handed to ADSP (fk-acore.c:2413!) */
    uint32_t inConsumedBlocks = 0u;  /* periods copied into ShengAudio inRing */
    uint32_t inRxNotifs = 0u;        /* ADSP_AUD_CTRL_READ notifications received */
    uint64_t inWritePos = 0u;
    uint32_t inPeakCh[4] = {};
    int16_t  inFirstSample[4] = {};
    bool     inHaveSample = false;

    auto startOutputHw = [&]() -> bool {
        o1aud_linear_cond_init(&e->cond);
        memset(e->outRing, 0, kRingFrames * kChannels * sizeof(int16_t));
        for (uint32_t i = 0u; i < O1AUD_SMEM_HEAD_SIZE + kAdspPeriodNum * kPeriodBytes; ++i) {
            e->adspDma.va[i] = 0u;
        }
        outPutBlocks = 2u;
        outRelBlocks = 0u;
        o1aud_smem_write_head(e->adspDma.va, 0u, outPutBlocks, 0u, kPeriodBytes);
        __asm__ volatile("dsb sy" ::: "memory");

        o1aud_adsp_build_startup_msg(
            &e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
            static_cast<uint32_t>(O1AUD_PA_ADSP_PCM_DMA),
            static_cast<uint32_t>(O1AUD_PA_ADSP_PCM_DMA + O1AUD_SMEM_HEAD_SIZE),
            kPeriodBytes, kAdspPeriodNum, O1AUD_ADSP_PORT_BIT_IIS7, 4u);

        int irc = ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        int startupRsp = -1;
        if (irc == 0) {
            for (uint32_t t = 0u; t < 250u && startupRsp < 0; ++t) {
                while (ipcPollRx(e, &e->rxMsg) == 1) {
                    if (e->rxMsg.hdr.scene_id == O1AUD_ADSP_SCENE_NORMAL_PLAY &&
                        e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_SCENE_STARTUP) {
                        startupRsp = static_cast<int>(e->rxMsg.hdr.result);
                        break;
                    }
                }
                if (startupRsp < 0) IOSleep(1);
            }
        }
        if (irc != 0 || startupRsp != 0) {
            jinghu_audio_err = -20;
            printf("[JINGHU_AUD] ADSP STARTUP failed irc=%d rsp=%d\n", irc, startupRsp);
            return false;
        }

        o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                  O1AUD_ADSP_CMD_AUD_CTRL, O1AUD_ADSP_FUNC_START);
        if (ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len) != 0) {
            jinghu_audio_err = -21;
            o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                      O1AUD_ADSP_CMD_SCENE_SHUTDOWN, 0u);
            (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
            return false;
        }
        IOSleep(2);

        /* Audio v1.7-s4: W1C clear all sticky IRQ1_EINT_1/2/3 latches immediately before unmute
         * so stale PLL_UNLOCK from a prior stop never false-trips stream #2+! */
        jinghuSmartPaClearStickyIrqs(&ops, &e->aud);
        outStartupDcClearedMask = 0u;
        outInitialHealthChecked = false;

        O1AudStatus vrc = (e->aud.pa_dsp_mask != 0u)
            ? o1aud_smartpa_set_volume(&ops, &e->aud, 0, CS35L43_DSP_PROTECTED_GAIN, 0, 0)
            : o1aud_smartpa_set_volume(&ops, &e->aud, O1AUDIO_CS35L43_MAX_DIG_EIGHTH_DB, 6u, 0, 0);
        if (vrc != O1AUD_OK) {
            jinghu_audio_err = -22;
            printf("[JINGHU_AUD] SmartPA unmute blocked rc=%d\n", static_cast<int>(vrc));
            o1aud_smartpa_mute_all_and_powerdown(&ops, &e->aud);
            o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                      O1AUD_ADSP_CMD_AUD_CTRL, O1AUD_ADSP_FUNC_STOP);
            (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
            o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                      O1AUD_ADSP_CMD_SCENE_SHUTDOWN, 0u);
            (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
            return false;
        }

        uint32_t hwROff = o1aud_smem_read_r_off(e->adspDma.va);
        if (static_cast<int32_t>(hwROff - outRelBlocks) > 0 && static_cast<uint32_t>(hwROff - outRelBlocks) < 16u) {
            outRelBlocks = hwROff;
        }
        while (outPutBlocks < outRelBlocks + 1u) {
            memset(e->periodScratch, 0, kPeriodBytes);
            volatile uint8_t *slot = e->adspDma.va + O1AUD_SMEM_HEAD_SIZE +
                                     (outPutBlocks % kAdspPeriodNum) * kPeriodBytes;
            copyPeriodToAdspDma(slot, e->periodScratch);
            __asm__ volatile("dsb sy" ::: "memory");
            outPutBlocks++;
            o1aud_smem_write_w_off(e->adspDma.va, outPutBlocks);
            __asm__ volatile("dsb sy" ::: "memory");
        }

        __atomic_or_fetch(&e->ctl->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&jinghu_audio_starts, 1u, __ATOMIC_RELAXED);
        outNextPeriod = framesNow(e->ctl) / kPeriodFrames;
        __atomic_store_n(&e->ctl->out_consumed, outNextPeriod * kPeriodFrames, __ATOMIC_RELEASE);
        outActiveRunBlocks = 0u;
        outBaseLeadValid = false;
        outBaseLead = 0;
        outIdleWarmBlocks = 0u;
        outWarmHits = 0u;
        outUnderruns = 0u;
        outFaultTick = 0u;
        outMaxPeak = 0u;
        outWasActive = true;
        outStartResyncs = static_cast<uint32_t>(e->ctl->play_resyncs);
        outStartLate    = e->ctl->out_late;
        outStartHoles   = e->ctl->out_holes;
        outStartDrops   = e->ctl->late_drops;
        outHwOn = true;
        printf("[JINGHU_AUD] STREAM START #%u (dsp_mask=0x%02x lead=%u ADSP TDM7 4ch warm=5s)\n",
               jinghu_audio_starts, e->aud.pa_dsp_mask, kLeadFrames);
        return true;
    };

    auto stopOutputHw = [&]() {
        if (!outHwOn) return;
        outHwOn = false;
        outWasActive = false;
        __atomic_and_fetch(&e->ctl->state, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
        o1aud_smartpa_mute_all_and_powerdown(&ops, &e->aud);
        o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                  O1AUD_ADSP_CMD_AUD_CTRL, O1AUD_ADSP_FUNC_STOP);
        (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        IOSleep(2);
        o1aud_adsp_build_ctrl_msg(&e->txMsg, O1AUD_ADSP_SCENE_NORMAL_PLAY,
                                  O1AUD_ADSP_CMD_SCENE_SHUTDOWN, 0u);
        (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        const auto *diag = reinterpret_cast<const ShengAudioDiag *>(
            reinterpret_cast<const uint8_t *>(e->ctl) + SHENG_AUDIO_DIAG_OFFSET);
        printf("[JINGHU_AUD] STREAM STOP (sent=%u done=%u warm=%u pk=%u mix=%u wr=%u drops=%u resync=%u late=%u holes=%u ur=%u base=%d drift=[%d,%d])\n",
               outPutBlocks, outRelBlocks, outWarmHits, outMaxPeak, diag->mix_peak, diag->writes,
               e->ctl->late_drops - outStartDrops,
               static_cast<uint32_t>(e->ctl->play_resyncs) - outStartResyncs,
               e->ctl->out_late - outStartLate,
               e->ctl->out_holes - outStartHoles,
               outUnderruns,
               e->ctl->base_lead, e->ctl->drift_min, e->ctl->drift_max);
    };

    auto startInputHw = [&]() -> bool {
        if (!e->micReady || !e->inRing) return false;
        memset(e->inRing, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t));
        for (uint32_t i = 0u; i < O1AUD_SMEM_HEAD_SIZE + kAdspPeriodNum * kCapPeriodBytes; ++i) {
            capBase[i] = 0u;
        }
        /* fk-acore.c:2413 & 4552: for capture, AP writes free buffer count into smem.r_off!
         * ADSP only writes captured periods while (r_off > w_off). Pre-post kAdspPeriodNum (8) slots! */
        inPutBlocks = kAdspPeriodNum;
        inConsumedBlocks = 0u;
        inRxNotifs = 0u;
        inPeakCh[0] = inPeakCh[1] = inPeakCh[2] = inPeakCh[3] = 0u;
        inFirstSample[0] = inFirstSample[1] = inFirstSample[2] = inFirstSample[3] = 0;
        inHaveSample = false;
        o1aud_smem_write_head(capBase, inPutBlocks, 0u, 0u, kCapPeriodBytes);
        __asm__ volatile("dsb sy" ::: "memory");

        buildMicStartupMsg(
            &e->txMsg,
            static_cast<uint32_t>(O1AUD_PA_ADSP_PCM_DMA + kAdspCapDmaOff),
            static_cast<uint32_t>(O1AUD_PA_ADSP_PCM_DMA + kAdspCapDmaOff + O1AUD_SMEM_HEAD_SIZE),
            kCapPeriodBytes, kAdspPeriodNum);
        int irc = ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        int rsp = -1;
        if (irc == 0) {
            for (uint32_t t = 0u; t < 250u && rsp < 0; ++t) {
                while (ipcPollRx(e, &e->rxMsg) == 1) {
                    if (e->rxMsg.hdr.scene_id == kAdspSceneNormalRec &&
                        e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_SCENE_STARTUP) {
                        rsp = static_cast<int>(e->rxMsg.hdr.result);
                        break;
                    }
                    if (e->rxMsg.hdr.scene_id == O1AUD_ADSP_SCENE_NORMAL_PLAY &&
                        e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_AUD_CTRL &&
                        e->rxMsg.hdr.func_id == O1AUD_ADSP_FUNC_WRITE) {
                        outRelBlocks++;
                    }
                }
                if (rsp < 0) IOSleep(1);
            }
        }
        if (irc != 0 || rsp != 0) {
            jinghu_audio_mic_err = -120;
            printf("[JINGHU_MIC] ADSP NORMAL_RECORD STARTUP failed irc=%d rsp=%d\n", irc, rsp);
            return false;
        }

        o1aud_adsp_build_ctrl_msg(&e->txMsg, kAdspSceneNormalRec,
                                  O1AUD_ADSP_CMD_AUD_CTRL, O1AUD_ADSP_FUNC_START);
        if (ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len) != 0) {
            jinghu_audio_mic_err = -121;
            o1aud_adsp_build_ctrl_msg(&e->txMsg, kAdspSceneNormalRec,
                                      O1AUD_ADSP_CMD_SCENE_SHUTDOWN, 0u);
            (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
            return false;
        }
        int startRsp = -1;
        for (uint32_t t = 0u; t < 40u && startRsp < 0; ++t) {
            while (ipcPollRx(e, &e->rxMsg) == 1) {
                if (e->rxMsg.hdr.scene_id == kAdspSceneNormalRec &&
                    e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_AUD_CTRL &&
                    e->rxMsg.hdr.func_id == O1AUD_ADSP_FUNC_START) {
                    startRsp = static_cast<int>(e->rxMsg.hdr.result);
                    break;
                }
                if (e->rxMsg.hdr.scene_id == O1AUD_ADSP_SCENE_NORMAL_PLAY &&
                    e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_AUD_CTRL &&
                    e->rxMsg.hdr.func_id == O1AUD_ADSP_FUNC_WRITE) {
                    outRelBlocks++;
                }
            }
            if (startRsp < 0) IOSleep(1);
        }
        IOSleep(5); /* Let ADSP TDM9 48kHz LRCLK + 6.144MHz BCLK stabilize before locking CS47L92 FLL1! */

        /* Lock CS47L92 FLL1HJ (AIF1 LRCLK 48kHz or MCLK1 12.288MHz -> 98.304 MHz SYSCLK) & unmute 4 mics */
        uint16_t irq2 = 0u, fllSrc = 0xFFFFu, inSts = 0u, v1l = 0u, sys1 = 0u, gp5 = 0u;
        uint32_t mclkRo = 0u;
        bool fllOk = cs47LockFll1(e, &irq2, &fllSrc, &mclkRo);
        cs47SetCaptureEnable(e, true);
        (void)cs47Rd16(e, 0x00000301u, &inSts);
        (void)cs47Rd16(e, 0x00000311u, &v1l);
        (void)cs47Rd16(e, 0x00000101u, &sys1);
        (void)cs47Rd16(e, 0x00001708u, &gp5);

        /* Align capture ring cursor to shared audio timeline (matches ShengAudioPlugIn mInputTime!) */
        inWritePos = framesNow(e->ctl);
        __atomic_store_n(&e->ctl->in_written, inWritePos, __ATOMIC_RELEASE);
        __atomic_store_n(&e->ctl->in_frames,  inWritePos, __ATOMIC_RELEASE);
        __atomic_or_fetch(&e->ctl->state, ShengAudioInputRunning | ShengAudioInputReady, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&jinghu_audio_mic_starts, 1u, __ATOMIC_RELAXED);
        jinghu_audio_mic_err = 0;
        inHwOn = true;
        printf("[JINGHU_MIC] CAPTURE START #%u (srsp=%d mclkRo=0x%04x fll1=%u(src=0x%x irq2=0x%04x) in_sts=0x%04x v1l=0x%04x sys=0x%04x gp5=0x%04x @ frame=%llu)\n",
               jinghu_audio_mic_starts, startRsp, mclkRo, fllOk ? 1u : 0u, fllSrc, irq2,
               inSts, v1l, sys1, gp5, static_cast<unsigned long long>(inWritePos));
        return true;
    };

    auto stopInputHw = [&]() {
        if (!inHwOn) return;
        inHwOn = false;
        __atomic_and_fetch(&e->ctl->state, ~ShengAudioInputRunning, __ATOMIC_ACQ_REL);
        cs47SetCaptureEnable(e, false);
        o1aud_adsp_build_ctrl_msg(&e->txMsg, kAdspSceneNormalRec,
                                  O1AUD_ADSP_CMD_AUD_CTRL, O1AUD_ADSP_FUNC_STOP);
        (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        IOSleep(2);
        o1aud_adsp_build_ctrl_msg(&e->txMsg, kAdspSceneNormalRec,
                                  O1AUD_ADSP_CMD_SCENE_SHUTDOWN, 0u);
        (void)ipcSendAdsp(e, &e->txMsg, e->txMsg.hdr.len);
        printf("[JINGHU_MIC] CAPTURE STOP (periods=%u put=%u rx=%u fll=%u s0=(%d,%d,%d,%d) ch_peak=[%u,%u,%u,%u] w_off=%u)\n",
               inConsumedBlocks, inPutBlocks, inRxNotifs, jinghu_audio_mic_fll,
               inFirstSample[0], inFirstSample[1], inFirstSample[2], inFirstSample[3],
               inPeakCh[0], inPeakCh[1], inPeakCh[2], inPeakCh[3],
               smemReadWOff(capBase));
    };

    for (;;) {
        const bool wantOut = (__atomic_load_n(&e->wantOut, __ATOMIC_ACQUIRE) != 0u);
        const bool wantIn  = (__atomic_load_n(&e->wantIn,  __ATOMIC_ACQUIRE) != 0u);

        if (!wantIn) inFailedForReq = false;

        if (wantOut && !outHwOn) {
            if (!startOutputHw()) {
                if (!inHwOn && !wantIn) break;
            }
        }
        if (wantIn && !inHwOn && e->micReady && !inFailedForReq) {
            if (!startInputHw()) {
                inFailedForReq = true;
            }
        }
        if (!wantIn && inHwOn) {
            stopInputHw();
        }
        if (!outHwOn && !inHwOn) {
            break;
        }

        /* Single IPC RX poll demultiplexing both NORMAL_PLAY (9) and NORMAL_RECORD (1) */
        while (ipcPollRx(e, &e->rxMsg) == 1) {
            if (e->rxMsg.hdr.scene_id == O1AUD_ADSP_SCENE_NORMAL_PLAY &&
                e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_AUD_CTRL &&
                e->rxMsg.hdr.func_id == O1AUD_ADSP_FUNC_WRITE) {
                outRelBlocks++;
                e->ctl->periods_done = outRelBlocks;
            } else if (e->rxMsg.hdr.scene_id == kAdspSceneNormalRec &&
                       e->rxMsg.hdr.cmd_id == O1AUD_ADSP_CMD_AUD_CTRL &&
                       e->rxMsg.hdr.func_id == kAdspFuncRead) {
                inRxNotifs++;
            }
        }

        /* Service active output stream (with 5s warm PA standby) */
        if (outHwOn) {
            if (wantOut && !outWasActive) {
                outWasActive = true;
                outIdleWarmBlocks = 0u;
                outWarmHits++;
                outActiveRunBlocks = 0u;
                outBaseLeadValid = false;
                outNextPeriod = framesNow(e->ctl) / kPeriodFrames;
                __atomic_store_n(&e->ctl->out_consumed, outNextPeriod * kPeriodFrames, __ATOMIC_RELEASE);
                __atomic_or_fetch(&e->ctl->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
            } else if (!wantOut && outWasActive) {
                outWasActive = false;
                outIdleWarmBlocks = 0u;
                __atomic_and_fetch(&e->ctl->state, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
            }

            uint32_t hwROff = o1aud_smem_read_r_off(e->adspDma.va);
            if (static_cast<int32_t>(hwROff - outRelBlocks) > 0 && static_cast<uint32_t>(hwROff - outRelBlocks) < 16u) {
                outRelBlocks = hwROff;
                e->ctl->periods_done = outRelBlocks;
            }
            if (static_cast<int32_t>(outRelBlocks - outPutBlocks) >= 0) {
                outUnderruns++;
            }

            while (static_cast<int32_t>(outPutBlocks - outRelBlocks) < 3) {
                if (wantOut) {
                    const uint64_t nowF = framesNow(e->ctl);
                    const int64_t lead = static_cast<int64_t>(outNextPeriod * kPeriodFrames) - static_cast<int64_t>(nowF);
                    if (outActiveRunBlocks == 5u && !outBaseLeadValid) {
                        outBaseLead = lead;
                        outBaseLeadValid = true;
                        e->ctl->base_lead = static_cast<int32_t>(outBaseLead);
                    } else if (outBaseLeadValid) {
                        const int64_t drift = lead - outBaseLead;
                        if (drift < e->ctl->drift_min) e->ctl->drift_min = static_cast<int32_t>(drift);
                        if (drift > e->ctl->drift_max) e->ctl->drift_max = static_cast<int32_t>(drift);
                        const int64_t limit = 3 * static_cast<int64_t>(kPeriodFrames);
                        if (drift > limit || drift < -limit) {
                            int64_t snapped = static_cast<int64_t>(nowF) + outBaseLead + static_cast<int64_t>(kPeriodFrames / 2u);
                            if (snapped < 0) snapped = 0;
                            outNextPeriod = static_cast<uint64_t>(snapped) / kPeriodFrames;
                            e->ctl->play_resyncs = e->ctl->play_resyncs + 1;
                        }
                    }
                    uint32_t pk = pullPeriodFromSharedRing(e, outNextPeriod, e->periodScratch);
                    if (pk > outMaxPeak) outMaxPeak = pk;
                    outNextPeriod++;
                    outActiveRunBlocks++;
                } else {
                    memset(e->periodScratch, 0, kPeriodBytes);
                    (void)o1aud_condition_wavert_pcm16(&e->cond, e->periodScratch, kPeriodFrames);
                    outIdleWarmBlocks++;
                }

                volatile uint8_t *slot = e->adspDma.va + O1AUD_SMEM_HEAD_SIZE +
                                         (outPutBlocks % kAdspPeriodNum) * kPeriodBytes;
                copyPeriodToAdspDma(slot, e->periodScratch);
                __asm__ volatile("dsb sy" ::: "memory");
                outPutBlocks++;
                o1aud_smem_write_w_off(e->adspDma.va, outPutBlocks);
                __asm__ volatile("dsb sy" ::: "memory");
                e->ctl->periods_sent = outPutBlocks;
                __atomic_store_n(&jinghu_audio_periods, outPutBlocks, __ATOMIC_RELAXED);
            }

            if (!wantOut && outIdleWarmBlocks >= kKeepWarmBlocks) {
                stopOutputHw();
            } else {
                outFaultTick++;
                const bool earlyCheck = (!outInitialHealthChecked && outFaultTick >= 25u);
                if (earlyCheck || outFaultTick >= 500u) {
                    if (earlyCheck) outInitialHealthChecked = true;
                    if (outFaultTick >= 500u) outFaultTick = 0u;
                    if (jinghuSmartPaCheckV17Health(&ops, &e->aud, &outStartupDcClearedMask) ||
                        o1aud_smartpa_check_faults(&ops, &e->aud)) {
                        jinghu_audio_err = -23;
                        printf("[JINGHU_AUD] CRITICAL: SmartPA v1.7-s4 fault detected -> auto-muted!\n");
                        stopOutputHw();
                    }
                }
            }
        }

        /* Service active capture stream (TDM9 4ch S16_LE -> ShengAudio mono inRing) */
        if (inHwOn) {
            uint32_t hwWOff = smemReadWOff(capBase);
            /* Fallback: if ADSP increments w_off via IPC notification rather than smem header, use max */
            if (inRxNotifs > hwWOff && (inRxNotifs - hwWOff) < 64u) {
                hwWOff = inRxNotifs;
            }
            uint32_t avail = hwWOff - inConsumedBlocks;
            if (avail > kAdspPeriodNum) {
                /* Skip overrun slots cleanly */
                inConsumedBlocks = hwWOff - 2u;
                avail = 2u;
            }
            while (avail > 0u) {
                const volatile uint8_t *slot = capBase + O1AUD_SMEM_HEAD_SIZE +
                                               (inConsumedBlocks % kAdspPeriodNum) * kCapPeriodBytes;
                copyAdspDmaToCapScratch(e->capScratch, slot);
                if (!inHaveSample) {
                    inFirstSample[0] = e->capScratch[0];
                    inFirstSample[1] = e->capScratch[1];
                    inFirstSample[2] = e->capScratch[2];
                    inFirstSample[3] = e->capScratch[3];
                    inHaveSample = true;
                }
                uint32_t periodPeak = 0u;
                for (uint32_t f = 0u; f < kPeriodFrames; ++f) {
                    const int16_t s0 = e->capScratch[f * 4u + 0u];
                    const int16_t s1 = e->capScratch[f * 4u + 1u];
                    const int16_t s2 = e->capScratch[f * 4u + 2u];
                    const int16_t s3 = e->capScratch[f * 4u + 3u];
                    const uint32_t a0 = static_cast<uint32_t>(s0 < 0 ? -s0 : s0);
                    const uint32_t a1 = static_cast<uint32_t>(s1 < 0 ? -s1 : s1);
                    const uint32_t a2 = static_cast<uint32_t>(s2 < 0 ? -s2 : s2);
                    const uint32_t a3 = static_cast<uint32_t>(s3 < 0 ? -s3 : s3);
                    if (a0 > inPeakCh[0]) inPeakCh[0] = a0;
                    if (a1 > inPeakCh[1]) inPeakCh[1] = a1;
                    if (a2 > inPeakCh[2]) inPeakCh[2] = a2;
                    if (a3 > inPeakCh[3]) inPeakCh[3] = a3;
                    int32_t mono32 = (static_cast<int32_t>(s0) + static_cast<int32_t>(s1)) >> 1;
                    if (mono32 > 32767) mono32 = 32767;
                    if (mono32 < -32768) mono32 = -32768;
                    const uint32_t am = static_cast<uint32_t>(mono32 < 0 ? -mono32 : mono32);
                    if (am > periodPeak) periodPeak = am;
                    e->inRing[static_cast<uint32_t>((inWritePos + f) % kRingFrames)] = static_cast<int16_t>(mono32);
                }
                inWritePos += kPeriodFrames;
                inConsumedBlocks++;
                avail--;
                /* Hand back a fresh free capture slot to ADSP by advancing smem.r_off (put_block_no) */
                inPutBlocks = inConsumedBlocks + kAdspPeriodNum;
                smemWriteROff(capBase, inPutBlocks);
                __asm__ volatile("dsb sy" ::: "memory");
                __atomic_store_n(&e->ctl->in_written, inWritePos, __ATOMIC_RELEASE);
                __atomic_store_n(&e->ctl->in_frames,  inWritePos, __ATOMIC_RELEASE);
                __atomic_store_n(&jinghu_audio_mic_periods, inConsumedBlocks, __ATOMIC_RELAXED);
                if (periodPeak > jinghu_audio_mic_peak) {
                    __atomic_store_n(&jinghu_audio_mic_peak, periodPeak, __ATOMIC_RELAXED);
                }
            }
        }

        if (!outHwOn && !inHwOn) break;
        IOSleep(2);
    }

    stopInputHw();
    stopOutputHw();
    for (uint32_t t = 0u; t < 15u; ++t) {
        (void)ipcPollRx(e, &e->rxMsg);
        IOSleep(2);
    }
}

static void audioWorkerThread(void *, wait_result_t)
{
    IOSleep(3500);
    if (!allocSharedBuffers(&gAud)) {
        jinghu_audio_err = -1;
        printf("[JINGHU_AUD] FAIL: shared ring allocation failed\n");
        thread_terminate(current_thread());
        return;
    }

    bool ok = probeHardware(&gAud);
    if (!ok) {
        printf("[JINGHU_AUD] hardware probe incomplete (stage=%u pa=0x%x dsp=0x%x adsp=%u err=%d)\n",
               jinghu_audio_stage, jinghu_audio_pa_mask, jinghu_audio_dsp_mask, jinghu_audio_adsp_ok, jinghu_audio_err);
        thread_terminate(current_thread());
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        jinghu_audio_err = -30;
        thread_terminate(current_thread());
        return;
    }
    native_audio_service_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        jinghu_audio_err = -31;
        thread_terminate(current_thread());
        return;
    }
    sheng_audio_service_start();
    if (native_audio_service[0] != 1) {
        jinghu_audio_err = -32;
        printf("[JINGHU_AUD] FAIL: ShengAudio service publish failed (%d)\n", native_audio_service[0]);
        thread_terminate(current_thread());
        return;
    }

    uint32_t readyBits = ShengAudioOutputReady | (gAud.micReady ? ShengAudioInputReady : 0u);
    __atomic_or_fetch(&gAud.ctl->state, readyBits, __ATOMIC_ACQ_REL);
    __atomic_store_n(&gAud.hwReady, 1u, __ATOMIC_RELEASE);
    jinghu_audio_stage = 6u;
    printf("[JINGHU_AUD] PASS: ShengAudio IOService published (pa=0x%02x dsp=0x%02x adsp=%u mldo7=%u mic=%u)\n",
           jinghu_audio_pa_mask, jinghu_audio_dsp_mask, jinghu_audio_adsp_ok, jinghu_audio_mldo7_ok, jinghu_audio_mic_ok);

    for (;;) {
        const bool wo = (__atomic_load_n(&gAud.wantOut, __ATOMIC_ACQUIRE) != 0u);
        const bool wi = (__atomic_load_n(&gAud.wantIn,  __ATOMIC_ACQUIRE) != 0u && gAud.micReady != 0u);
        if (wo || wi) {
            runUnifiedAudioSession(&gAud);
            while ((__atomic_load_n(&gAud.wantOut, __ATOMIC_ACQUIRE) != 0u && jinghu_audio_err != 0) &&
                   __atomic_load_n(&gAud.wantIn, __ATOMIC_ACQUIRE) == 0u) {
                IOSleep(50);
            }
        } else {
            IOSleep(10);
        }
    }
}

} // namespace

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type)
{
    IOBufferMemoryDescriptor *m = nullptr;
    if (type == ShengAudioMemoryControl)     m = gAud.ctlDesc;
    else if (type == ShengAudioMemoryOutput) m = gAud.outDesc;
    else if (type == ShengAudioMemoryInput)  m = gAud.inDesc;
    if (m) m->retain();
    return m;
}

extern "C" int sheng_audio_request(uint32_t selector)
{
    if (!__atomic_load_n(&gAud.hwReady, __ATOMIC_ACQUIRE)) return -1;
    if (selector == ShengAudioStartOutput) {
        jinghu_audio_err = 0;
        __atomic_store_n(&gAud.wantOut, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    if (selector == ShengAudioStopOutput) {
        __atomic_store_n(&gAud.wantOut, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    if (selector == ShengAudioStartInput) {
        __atomic_store_n(&gAud.wantIn, 1u, __ATOMIC_RELEASE);
        return 0;
    }
    if (selector == ShengAudioStopInput) {
        __atomic_store_n(&gAud.wantIn, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    return -1;
}

extern "C" void sheng_audio_probe(void)
{
    uint32_t dis = 1u;
    if (PE_parse_boot_argn("jinghu-audio", &dis, sizeof(dis)) && dis == 0u) return;
    if (gAud.started) return;
    gAud.started = true;
    gAud.reqLock = IOLockAlloc();
    thread_t th = nullptr;
    kern_return_t kr = (&kernel_thread_start_priority != nullptr)
        ? kernel_thread_start_priority(audioWorkerThread, nullptr, 81, &th)
        : kernel_thread_start(audioWorkerThread, nullptr, &th);
    if (kr == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}
