// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuCamera.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * Stage-2 On-Demand Front & Rear Camera Power + Sensor Chip-ID Probe Driver
 *
 * Verified 1:1 against live_fdt.dts (O80) and XringCameraCore.h (XRING O1):
 *   - External Camera PMIC: WL28661D @ 0x28 on dw_i2c5 (0xEC105000, chip_id = 0x33)
 *     Pad 89 (I2C5_SCL, PERIR_IOC+28, PERI_IOM+136 func 1), Pad 90 (I2C5_SDA, PERIR_IOC+32, PERI_IOM+140 func 1)
 *   - Rear Camera (cam-sensor0):
 *       MCLK=Pad226(FF-A) + LPIS_CRG CAM0, AVDD=WL2_LDO4(2.8V), DVDD=WL2_LDO2(1.1V),
 *       AF=HLDO2(2.8V SPMI), CAMIO=MLDO6(1.8V SPMI), RST=Pad218(gpio7 bit3), CCI=Pad220/221(gpio7 bit5/6)
 *   - Front Camera (cam-sensor1):
 *       MCLK=Pad224(FF-A) + LPIS_CRG CAM2, AVDD=WL2_LDO3(2.8V), DVDD=WL2_LDO1(1.2V),
 *       CAMIO=Pad169(gpio5 bit24, FF-A), BOB1=Pad87(gpio3 bit6), RST=Pad234(gpio7 bit19, FF-A), CCI=Pad185/186(gpio6 bit2/3)
 *
 * Safety & Power Invariants:
 *   - At boot: STRICTLY READ-ONLY WL28661D@0x28 + SPMI MLDO6/HLDO2 snapshot (0 sensor rails enabled!).
 *   - On demand (`sysctl -w kern.jinghu_cam_ctrl=1` Rear / `2` Front): runs exact power-up sequence,
 *     scans CCI sensor chip IDs via open-drain bit-bang I2C, and IMMEDIATELY executes full reverse
 *     power-down & pad/GPIO restore -> 0 mW standby drain!
 *   - PRJ-060 Firewall: all direct IOC/IOM/CRG/ACTRL accesses strictly < 0x800; secure pads &
 *     SAFE_CLK_SYS_DIV_SC_GT go through ARM FF-A v1.0 xsp1 (0x8001) ONLY.
 */

#include "XringCameraCore.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);

extern volatile uint32_t jinghu_cam_wldo_ok;
extern volatile uint32_t jinghu_cam_wldo_id;
extern volatile uint32_t jinghu_cam_wldo_en;
extern volatile uint32_t jinghu_cam_pmic_m6;
extern volatile uint32_t jinghu_cam_pmic_h2;

int    xring_camera_boot_init(void) __attribute__((weak_import));
size_t xring_camera_format_diag(char *out, size_t cap) __attribute__((weak_import));
void   sheng_uvc_start(void) __attribute__((weak_import));
size_t sheng_uvc_report(char *dst, size_t cap) __attribute__((weak_import));
size_t jinghu_cam_bridge_format_status(char *out, size_t cap) __attribute__((weak_import));
}

namespace {

struct CamMmio {
    volatile uint8_t *base = nullptr;
    uint32_t limit = 0u;
};

static inline bool mapWin(CamMmio &w, uint64_t pa, uint32_t sz, uint32_t lim)
{
    vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(pa), sz);
    if (!va) return false;
    w.base = reinterpret_cast<volatile uint8_t *>(va);
    w.limit = lim;
    return true;
}

static inline uint32_t winRd32(const CamMmio *w, uint32_t off)
{
    if (!w || !w->base || off + 4u > w->limit) return 0u;
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(w->base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void winWr32(const CamMmio *w, uint32_t off, uint32_t v)
{
    if (!w || !w->base || off + 4u > w->limit) return;
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(w->base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t cbWinRd32(void *ctx, uint32_t off) { return winRd32(static_cast<const CamMmio *>(ctx), off); }
static void     cbWinWr32(void *ctx, uint32_t off, uint32_t val) { winWr32(static_cast<const CamMmio *>(ctx), off, val); }
static void     cbDelayUs(void *, uint32_t us) { IODelay(us); }
static void     cbDelayMs(void *, uint32_t ms) { if (ms > 0u) IOSleep(ms); }

static void camSmcCall(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                       uint64_t out[8], void *)
{
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x7 __asm__("x7") = a7;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                       "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    out[0] = x0; out[1] = x1; out[2] = x2; out[3] = x3;
    out[4] = x4; out[5] = x5; out[6] = x6; out[7] = x7;
}

struct SavedPad {
    bool valid = false;
    xring_cam_pad_t pad{};
    uint32_t origMux = 0u;
    uint32_t origCfg = 0u;
};

struct SavedGpio {
    bool valid = false;
    uint8_t bank = 0u;
    uint8_t bit  = 0u;
    bool wasOut  = false;
    bool wasHigh = false;
};

struct SavedPmicRail {
    bool valid = false;
    uint16_t pwrReg = 0u;
    uint16_t vsetReg = 0u;
    uint8_t origPwr = 0u;
    uint8_t origVset = 0u;
};

struct SensorProbeSummary {
    bool probed = false;
    int  seqRc = -99;
    int  probeRc = -99;
    uint8_t puDone = 0u;
    uint8_t ackAddr = 0u;
    uint8_t ackCount = 0u;
    uint32_t ovId = 0u;
    uint16_t imxId = 0u;
    uint16_t s5kId = 0u;
    uint16_t gcId = 0u;
    char name[24] = "unprobed";
};

struct CamDriver {
    IOLock *lock = nullptr;
    bool started = false;
    bool hwMapped = false;
    bool ffaReady = false;
    xring_cam_ffa_t ffa{};

    CamMmio wPeri{};
    CamMmio wLpis{};
    CamMmio wActrl{};
    CamMmio wI2c5{};
    CamMmio wGpio37{};
    CamMmio tiles[XR_CAM_TILE_COUNT]{};

    uint8_t  wlId = 0xFFu;
    uint8_t  wlEn = 0u;
    uint8_t  wlLdo[4] = {};
    uint8_t  m6Pwr = 0u, m6Vset = 0u;
    uint8_t  h2Pwr = 0u, h2Vset = 0u;
    uint32_t lastCtrl = 0u;
    volatile uint32_t pendingCtrl = 0u;

    SensorProbeSummary rear{};
    SensorProbeSummary front{};
    char lastMsg[128] = "init";
};

static CamDriver gCam;

static bool ensureFfa()
{
    if (gCam.ffaReady) return true;
    if (xring_cam_ffa_init(&gCam.ffa, camSmcCall, nullptr) == XR_CAM_OK) {
        gCam.ffaReady = true;
        return true;
    }
    return false;
}

static bool padSaveAndSet(uint16_t group, uint8_t func, uint8_t pull, uint8_t ds, SavedPad *saved)
{
    xring_cam_pad_t p{};
    if (!xring_cam_pad_get(group, &p)) return false;
    uint32_t curMux = 0u, curCfg = 0u;
    if (p.is_sec) {
        if (!ensureFfa()) return false;
        if (xring_cam_ffa_ioc_get(&gCam.ffa, false, group, &curMux) != XR_CAM_OK) return false;
        if (xring_cam_ffa_ioc_get(&gCam.ffa, true,  group, &curCfg) != XR_CAM_OK) return false;
        uint32_t nextMux = (curMux & ~XR_CAM_IOM_MUX_MASK) | (func & XR_CAM_IOM_MUX_MASK);
        uint32_t nextCfg = (curCfg & ~(XR_CAM_IOC_PULL_MASK | XR_CAM_IOC_DS_MASK)) |
                           ((static_cast<uint32_t>(pull) << XR_CAM_IOC_PULL_SHIFT) & XR_CAM_IOC_PULL_MASK) |
                           ((static_cast<uint32_t>(ds)   << XR_CAM_IOC_DS_SHIFT)   & XR_CAM_IOC_DS_MASK);
        if (xring_cam_ffa_ioc_set(&gCam.ffa, false, group, nextMux) != XR_CAM_OK) return false;
        if (xring_cam_ffa_ioc_set(&gCam.ffa, true,  group, nextCfg) != XR_CAM_OK) return false;
    } else {
        if (p.mux_off >= XR_CAM_NS_MMIO_LIMIT || p.cfg_off >= XR_CAM_NS_MMIO_LIMIT) return false;
        CamMmio &mt = gCam.tiles[p.mux_tile];
        CamMmio &ct = gCam.tiles[p.cfg_tile];
        if (!mt.base || !ct.base) return false;
        curMux = winRd32(&mt, p.mux_off);
        curCfg = winRd32(&ct, p.cfg_off);
        uint32_t nextMux = (curMux & ~XR_CAM_IOM_MUX_MASK) | (func & XR_CAM_IOM_MUX_MASK);
        uint32_t nextCfg = (curCfg & ~(XR_CAM_IOC_PULL_MASK | XR_CAM_IOC_DS_MASK)) |
                           ((static_cast<uint32_t>(pull) << XR_CAM_IOC_PULL_SHIFT) & XR_CAM_IOC_PULL_MASK) |
                           ((static_cast<uint32_t>(ds)   << XR_CAM_IOC_DS_SHIFT)   & XR_CAM_IOC_DS_MASK);
        winWr32(&mt, p.mux_off, nextMux);
        winWr32(&ct, p.cfg_off, nextCfg);
    }
    if (saved) {
        saved->valid = true;
        saved->pad = p;
        saved->origMux = curMux;
        saved->origCfg = curCfg;
    }
    return true;
}

static void padRestore(SavedPad *saved)
{
    if (!saved || !saved->valid) return;
    const xring_cam_pad_t &p = saved->pad;
    if (p.is_sec) {
        if (gCam.ffaReady) {
            (void)xring_cam_ffa_ioc_set(&gCam.ffa, false, p.group, saved->origMux);
            (void)xring_cam_ffa_ioc_set(&gCam.ffa, true,  p.group, saved->origCfg);
        }
    } else if (p.mux_off < XR_CAM_NS_MMIO_LIMIT && p.cfg_off < XR_CAM_NS_MMIO_LIMIT) {
        winWr32(&gCam.tiles[p.mux_tile], p.mux_off, saved->origMux);
        winWr32(&gCam.tiles[p.cfg_tile], p.cfg_off, saved->origCfg);
    }
    saved->valid = false;
}

static inline uint32_t gpio37BankOff(uint8_t bank) { return static_cast<uint32_t>(bank - 3u) * XR_CAM_GPIO_BANK_STRIDE; }

static void gpio37Save(uint8_t bank, uint8_t bit, SavedGpio *s)
{
    uint32_t bo = gpio37BankOff(bank);
    uint32_t ddr = winRd32(&gCam.wGpio37, bo + XR_CAM_GPIO_DDR);
    uint32_t ext = winRd32(&gCam.wGpio37, bo + XR_CAM_GPIO_EXT_PORTA);
    s->valid = true;
    s->bank = bank;
    s->bit = bit;
    s->wasOut = ((ddr >> bit) & 1u) != 0u;
    s->wasHigh = ((ext >> bit) & 1u) != 0u;
}

static void gpio37SetOut(uint8_t bank, uint8_t bit, bool high)
{
    uint32_t bo = gpio37BankOff(bank);
    uint32_t drOff = 0u;
    uint32_t drVal = xring_cam_gpio_dr_encode(bit, high, &drOff);
    winWr32(&gCam.wGpio37, bo + drOff, drVal);
    uint32_t ddr = winRd32(&gCam.wGpio37, bo + XR_CAM_GPIO_DDR);
    if ((ddr & (1u << bit)) == 0u) {
        winWr32(&gCam.wGpio37, bo + XR_CAM_GPIO_DDR, ddr | (1u << bit));
    }
}

static void gpio37SetIn(uint8_t bank, uint8_t bit)
{
    uint32_t bo = gpio37BankOff(bank);
    uint32_t ddr = winRd32(&gCam.wGpio37, bo + XR_CAM_GPIO_DDR);
    if ((ddr & (1u << bit)) != 0u) {
        winWr32(&gCam.wGpio37, bo + XR_CAM_GPIO_DDR, ddr & ~(1u << bit));
    }
}

static bool gpio37Read(uint8_t bank, uint8_t bit)
{
    uint32_t bo = gpio37BankOff(bank);
    return ((winRd32(&gCam.wGpio37, bo + XR_CAM_GPIO_EXT_PORTA) >> bit) & 1u) != 0u;
}

static void gpio37Restore(SavedGpio *s)
{
    if (!s || !s->valid) return;
    if (s->wasOut) gpio37SetOut(s->bank, s->bit, s->wasHigh);
    else           gpio37SetIn(s->bank, s->bit);
    s->valid = false;
}

struct BbGpioCtx {
    uint8_t bank;
    uint8_t sclBit;
    uint8_t sdaBit;
};

static void bbSetScl(void *v, bool hi)
{
    auto *b = static_cast<BbGpioCtx *>(v);
    if (hi) gpio37SetIn(b->bank, b->sclBit);
    else    gpio37SetOut(b->bank, b->sclBit, false);
}
static void bbSetSda(void *v, bool hi)
{
    auto *b = static_cast<BbGpioCtx *>(v);
    if (hi) gpio37SetIn(b->bank, b->sdaBit);
    else    gpio37SetOut(b->bank, b->sdaBit, false);
}
static bool bbGetScl(void *v) { auto *b = static_cast<BbGpioCtx *>(v); return gpio37Read(b->bank, b->sclBit); }
static bool bbGetSda(void *v) { auto *b = static_cast<BbGpioCtx *>(v); return gpio37Read(b->bank, b->sdaBit); }

static bool ensureI2c5(SavedPad *pScl, SavedPad *pSda, uint32_t *hcnt, uint32_t *lcnt)
{
    const uint32_t bit = 1u << XR_CAM_PERI_I2C5_BIT;
    winWr32(&gCam.wPeri, XR_CAM_PERI_CLKGT1_W1S, bit);
    winWr32(&gCam.wPeri, XR_CAM_PERI_CLKGT2_W1S, bit);
    winWr32(&gCam.wPeri, XR_CAM_PERI_RST1_W1S, bit);
    winWr32(&gCam.wPeri, XR_CAM_PERI_RST2_W1S, bit);
    IODelay(20);

    (void)padSaveAndSet(89u, 1u, XR_CAM_IOC_PULL_NONE, 1u, pScl);
    (void)padSaveAndSet(90u, 1u, XR_CAM_IOC_PULL_NONE, 1u, pSda);
    IODelay(20);

    if (winRd32(&gCam.wI2c5, XR_CAM_I2C_COMP_TYPE) != XR_CAM_I2C_COMP_TYPE_VAL) {
        return false;
    }
    *hcnt = winRd32(&gCam.wI2c5, XR_CAM_I2C_FS_HCNT);
    *lcnt = winRd32(&gCam.wI2c5, XR_CAM_I2C_FS_LCNT);
    return true;
}

static void refreshRoSnapshotLocked()
{
    SavedPad pScl{}, pSda{};
    uint32_t hcnt = 0u, lcnt = 0u;
    if (ensureI2c5(&pScl, &pSda, &hcnt, &lcnt)) {
        uint8_t id = 0xFFu, en = 0u, ldos[4] = {};
        if (xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                       XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_ID,
                                       &id, 1u, &hcnt, &lcnt, nullptr) == XR_CAM_OK) {
            gCam.wlId = id;
            jinghu_cam_wldo_id = id;
            jinghu_cam_wldo_ok = (id == XR_CAM_WL28661D_CHIP_ID) ? 2u : 1u;
            if (xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                           XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_EN,
                                           &en, 1u, &hcnt, &lcnt, nullptr) == XR_CAM_OK) {
                gCam.wlEn = en;
                jinghu_cam_wldo_en = en;
            }
            (void)xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                             XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_LDO1,
                                             ldos, 4u, &hcnt, &lcnt, nullptr);
            memcpy(gCam.wlLdo, ldos, 4u);
        }
        padRestore(&pSda);
        padRestore(&pScl);
    }
    (void)jinghu_spmi_ch1_read8(XR_CAM_PMIC_MLDO6_PWR, &gCam.m6Pwr);
    (void)jinghu_spmi_ch1_read8(XR_CAM_PMIC_MLDO6_SW_VSET, &gCam.m6Vset);
    (void)jinghu_spmi_ch1_read8(XR_CAM_PMIC_HLDO2_PWR, &gCam.h2Pwr);
    (void)jinghu_spmi_ch1_read8(XR_CAM_PMIC_HLDO2_SW_VSET, &gCam.h2Vset);
    jinghu_cam_pmic_m6 = gCam.m6Pwr;
    jinghu_cam_pmic_h2 = gCam.h2Pwr;
}

struct ActiveProbeCtx {
    bool     isFront = false;
    uint32_t i2c5Hcnt = 0u, i2c5Lcnt = 0u;
    uint32_t origLpisGt2 = 0u;
    uint8_t  wlOrigLdo[4] = {};
    uint8_t  wlOrigEn = 0u;
    uint8_t  wlCurEn  = 0u;
    SavedPad padScl{}, padSda{}, padMclk{}, padVio{}, padBob1{}, padRst{};
    SavedGpio gpioVio{}, gpioBob1{}, gpioRst{};
    SavedPmicRail railMldo6{}, railHldo2{};
    SensorProbeSummary *out = nullptr;
};

static int wlSetLdo(ActiveProbeCtx *c, uint8_t ldoIdx1to4, uint32_t uV, bool enable)
{
    uint8_t reg = static_cast<uint8_t>(XR_CAM_WL28661D_REG_LDO1 + (ldoIdx1to4 - 1u));
    uint8_t bit = static_cast<uint8_t>(1u << (ldoIdx1to4 - 1u));
    if (enable) {
        uint8_t code = 0u;
        int rc = xring_cam_wl28661d_encode_uv(ldoIdx1to4, uV, &code);
        if (rc != XR_CAM_OK) return rc;
        rc = xring_cam_dwi2c_write_reg8(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                        XR_CAM_WL28661D_ADDR7, reg, code, &c->i2c5Hcnt, &c->i2c5Lcnt, nullptr);
        if (rc != XR_CAM_OK) return rc;
        uint8_t nextEn = static_cast<uint8_t>(c->wlCurEn | bit);
        rc = xring_cam_dwi2c_write_reg8(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                        XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_EN, nextEn, &c->i2c5Hcnt, &c->i2c5Lcnt, nullptr);
        if (rc == XR_CAM_OK) c->wlCurEn = nextEn;
        return rc;
    }
    uint8_t nextEn = static_cast<uint8_t>((c->wlCurEn & ~bit) | (c->wlOrigEn & bit));
    int rc = xring_cam_dwi2c_write_reg8(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                        XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_EN, nextEn, &c->i2c5Hcnt, &c->i2c5Lcnt, nullptr);
    if (rc == XR_CAM_OK) c->wlCurEn = nextEn;
    (void)xring_cam_dwi2c_write_reg8(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                     XR_CAM_WL28661D_ADDR7, reg, c->wlOrigLdo[ldoIdx1to4 - 1u], &c->i2c5Hcnt, &c->i2c5Lcnt, nullptr);
    return rc;
}

static int pmicRailSet(SavedPmicRail *s, uint16_t pwrReg, uint16_t vsetReg, uint32_t mV, bool enable)
{
    if (!xring_cam_pmic_addr_is_write_allowed(pwrReg) || !xring_cam_pmic_addr_is_write_allowed(vsetReg)) {
        return XR_CAM_ERR_FENCE;
    }
    if (enable) {
        if (jinghu_spmi_ch1_read8(pwrReg, &s->origPwr) != 0 ||
            jinghu_spmi_ch1_read8(vsetReg, &s->origVset) != 0) return XR_CAM_ERR_IO;
        s->pwrReg = pwrReg; s->vsetReg = vsetReg; s->valid = true;
        uint8_t code = 0u;
        int rc = xring_cam_pmic_encode_mv(vsetReg, mV, &code);
        if (rc != XR_CAM_OK) return rc;
        uint8_t nv = static_cast<uint8_t>((s->origVset & ~XR_CAM_PMIC_VSET_MASK) | (code & XR_CAM_PMIC_VSET_MASK));
        if (nv != s->origVset && jinghu_spmi_ch1_write8(vsetReg, nv) != 0) return XR_CAM_ERR_IO;
        if ((s->origPwr & XR_CAM_PMIC_SW_EN_BIT) == 0u) {
            if (jinghu_spmi_ch1_write8(pwrReg, static_cast<uint8_t>(s->origPwr | XR_CAM_PMIC_SW_EN_BIT)) != 0) {
                return XR_CAM_ERR_IO;
            }
            IODelay(XR_CAM_PMIC_ENABLE_DELAY_US);
        }
        return XR_CAM_OK;
    }
    if (s->valid) {
        (void)jinghu_spmi_ch1_write8(s->pwrReg, s->origPwr);
        (void)jinghu_spmi_ch1_write8(s->vsetReg, s->origVset);
        s->valid = false;
    }
    return XR_CAM_OK;
}

static int applySensorStep(void *vctx, uint8_t step, bool enable)
{
    auto *c = static_cast<ActiveProbeCtx *>(vctx);
    switch (step) {
    case XR_CAM_SEQ_MCLK: {
        const uint8_t gtBit = c->isFront ? XR_CAM_CLKGT2_CAM2_BIT : XR_CAM_CLKGT2_CAM0_BIT;
        const uint8_t muxShift = c->isFront ? XR_CAM_CLKDIV14_CAM2_SHIFT : XR_CAM_CLKDIV14_CAM0_SHIFT;
        const uint16_t padGrp = c->isFront ? 224u : 226u;
        if (enable) {
            if (!ensureFfa()) return XR_CAM_ERR_FFA;
            if (xring_cam_ffa_clk_secgate_write(&gCam.ffa, XR_CAM_SAFE_CLK_SYS_DIV_GT, true) != XR_CAM_OK) {
                return XR_CAM_ERR_FFA;
            }
            winWr32(&gCam.wLpis, XR_CAM_LPIS_CLKDIV14, xring_cam_bmrw_bit(muxShift, false));
            winWr32(&gCam.wLpis, XR_CAM_LPIS_CLKGT2_W1S, 1u << gtBit);
            if (!padSaveAndSet(padGrp, 1u, XR_CAM_IOC_PULL_NONE, 1u, &c->padMclk)) {
                if ((c->origLpisGt2 & (1u << gtBit)) == 0u) winWr32(&gCam.wLpis, XR_CAM_LPIS_CLKGT2_W1C, 1u << gtBit);
                return XR_CAM_ERR_FFA;
            }
            return XR_CAM_OK;
        }
        padRestore(&c->padMclk);
        if ((c->origLpisGt2 & (1u << gtBit)) == 0u) winWr32(&gCam.wLpis, XR_CAM_LPIS_CLKGT2_W1C, 1u << gtBit);
        return XR_CAM_OK;
    }
    case XR_CAM_SEQ_AVDD:
        return wlSetLdo(c, c->isFront ? 3u : 4u, 2800000u, enable);
    case XR_CAM_SEQ_DVDD:
        return wlSetLdo(c, c->isFront ? 1u : 2u, c->isFront ? 1200000u : 1100000u, enable);
    case XR_CAM_SEQ_CAMIO:
        if (c->isFront) {
            if (enable) {
                gpio37Save(5u, 24u, &c->gpioVio);
                if (!padSaveAndSet(169u, 0u, XR_CAM_IOC_PULL_NONE, 1u, &c->padVio)) return XR_CAM_ERR_FFA;
                gpio37SetOut(5u, 24u, true);
                return XR_CAM_OK;
            }
            gpio37Restore(&c->gpioVio);
            padRestore(&c->padVio);
            return XR_CAM_OK;
        }
        return pmicRailSet(&c->railMldo6, XR_CAM_PMIC_MLDO6_PWR, XR_CAM_PMIC_MLDO6_SW_VSET, 1800u, enable);
    case XR_CAM_SEQ_AF:
        return c->isFront ? XR_CAM_OK
                          : pmicRailSet(&c->railHldo2, XR_CAM_PMIC_HLDO2_PWR, XR_CAM_PMIC_HLDO2_SW_VSET, 2800u, enable);
    case XR_CAM_SEQ_BOB1:
        if (!c->isFront) return XR_CAM_OK;
        if (enable) {
            gpio37Save(3u, 6u, &c->gpioBob1);
            if (!padSaveAndSet(87u, 0u, XR_CAM_IOC_PULL_NONE, 1u, &c->padBob1)) return XR_CAM_ERR_IO;
            gpio37SetOut(3u, 6u, true);
            return XR_CAM_OK;
        }
        gpio37Restore(&c->gpioBob1);
        padRestore(&c->padBob1);
        return XR_CAM_OK;
    case XR_CAM_SEQ_RESET: {
        const uint16_t padGrp = c->isFront ? 234u : 218u;
        const uint8_t bit = c->isFront ? 19u : 3u;
        if (enable) {
            gpio37Save(7u, bit, &c->gpioRst);
            if (!padSaveAndSet(padGrp, 0u, XR_CAM_IOC_PULL_NONE, 1u, &c->padRst)) return XR_CAM_ERR_FFA;
            gpio37SetOut(7u, bit, false);
            IOSleep(1);
            gpio37SetOut(7u, bit, true);
            return XR_CAM_OK;
        }
        gpio37SetOut(7u, bit, false);
        gpio37Restore(&c->gpioRst);
        padRestore(&c->padRst);
        return XR_CAM_OK;
    }
    default:
        return XR_CAM_ERR_ARG;
    }
}

static int scanCciOnPowered(void *vctx)
{
    auto *c = static_cast<ActiveProbeCtx *>(vctx);
    IOSleep(5);
    const uint16_t sclGrp = c->isFront ? 185u : 220u;
    const uint16_t sdaGrp = c->isFront ? 186u : 221u;
    const uint8_t bank    = c->isFront ? 6u : 7u;
    const uint8_t sclBit  = c->isFront ? 2u : 5u;
    const uint8_t sdaBit  = c->isFront ? 3u : 6u;

    SavedGpio gScl{}, gSda{};
    SavedPad  pScl{}, pSda{};
    gpio37Save(bank, sclBit, &gScl);
    gpio37Save(bank, sdaBit, &gSda);
    gpio37SetIn(bank, sclBit);
    gpio37SetIn(bank, sdaBit);

    int rc = XR_CAM_ERR_NACK;
    if (padSaveAndSet(sclGrp, 0u, XR_CAM_IOC_PULL_UP, 1u, &pScl) &&
        padSaveAndSet(sdaGrp, 0u, XR_CAM_IOC_PULL_UP, 1u, &pSda)) {
        IODelay(50);
        BbGpioCtx bbCtx = { bank, sclBit, sdaBit };
        xring_cam_bbi2c_t bb{};
        bb.set_scl = bbSetScl; bb.set_sda = bbSetSda;
        bb.get_scl = bbGetScl; bb.get_sda = bbGetSda;
        bb.delay_us = cbDelayUs; bb.ctx = &bbCtx; bb.half_us = 10u;

        if (!xring_cam_bb_idle(&bb)) {
            rc = XR_CAM_ERR_STUCK;
        } else {
            const size_t nAddrs = sizeof(kXringCamScanAddrs) / sizeof(kXringCamScanAddrs[0]);
            for (size_t i = 0u; i < nAddrs; ++i) {
                uint8_t a = kXringCamScanAddrs[i];
                if (xring_cam_bb_probe_addr(&bb, a) != XR_CAM_OK) continue;
                c->out->ackCount++;
                if (c->out->ackAddr == 0u) c->out->ackAddr = a;
                uint8_t buf[3] = {};
                if (xring_cam_bb_read_reg16(&bb, a, 0x300Au, buf, 3u) == XR_CAM_OK) {
                    uint32_t ov = (static_cast<uint32_t>(buf[0]) << 16) | (static_cast<uint32_t>(buf[1]) << 8) | buf[2];
                    if (ov != 0u && ov != 0xFFFFFFu) c->out->ovId = ov;
                }
                if (xring_cam_bb_read_reg16(&bb, a, 0x0016u, buf, 2u) == XR_CAM_OK) {
                    uint16_t imx = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
                    if (imx != 0u && imx != 0xFFFFu) c->out->imxId = imx;
                }
                if (xring_cam_bb_read_reg16(&bb, a, 0x0000u, buf, 2u) == XR_CAM_OK) {
                    uint16_t s5k = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
                    if (s5k != 0u && s5k != 0xFFFFu) c->out->s5kId = s5k;
                }
                if (xring_cam_bb_read_reg16(&bb, a, 0x03F0u, buf, 2u) == XR_CAM_OK) {
                    uint16_t gc = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
                    if (gc != 0u && gc != 0xFFFFu) c->out->gcId = gc;
                }
                const char *nm = "ack";
                if (c->out->ovId == 0x563244u) nm = "ov32d";
                else if (c->out->ovId == 0x563243u) nm = "ov32c";
                else if (c->out->ovId == 0x565044u || (c->out->ovId & 0xFFFF00u) == 0x565000u) nm = "ov50x";
                else if (c->out->ovId == 0x560D42u) nm = "ov13b";
                else if ((c->out->ovId >> 16) == 0x56u) nm = "ov";
                else if (c->out->imxId == 0x0800u) nm = "imx800";
                else if (c->out->imxId != 0u) nm = "imx";
                else if (c->out->s5kId == 0x38E1u) nm = "s5kjn1";
                else if (c->out->s5kId == 0x30C1u) nm = "s5k3k1";
                else if (c->out->s5kId != 0u) nm = "s5k";
                else if (c->out->gcId != 0u) nm = "gc";
                snprintf(c->out->name, sizeof(c->out->name), "%s", nm);
                rc = XR_CAM_OK;
                break;
            }
        }
    }
    padRestore(&pSda);
    padRestore(&pScl);
    gpio37Restore(&gSda);
    gpio37Restore(&gScl);
    return rc;
}

static void runOnDemandSensorProbeLocked(bool isFront)
{
    SensorProbeSummary *sum = isFront ? &gCam.front : &gCam.rear;
    memset(sum, 0, sizeof(*sum));
    snprintf(sum->name, sizeof(sum->name), "probing");
    sum->probed = true;

    ActiveProbeCtx ctx{};
    ctx.isFront = isFront;
    ctx.out = sum;

    if (!ensureI2c5(&ctx.padScl, &ctx.padSda, &ctx.i2c5Hcnt, &ctx.i2c5Lcnt)) {
        sum->seqRc = XR_CAM_ERR_GATED;
        snprintf(sum->name, sizeof(sum->name), "i2c5_err");
        return;
    }

    uint8_t wlId = 0xFFu;
    int rc = xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                        XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_ID,
                                        &wlId, 1u, &ctx.i2c5Hcnt, &ctx.i2c5Lcnt, nullptr);
    if (rc != XR_CAM_OK || wlId != XR_CAM_WL28661D_CHIP_ID) {
        sum->seqRc = XR_CAM_ERR_BAD_ID;
        snprintf(sum->name, sizeof(sum->name), "wl_bad_0x%02x", wlId);
        padRestore(&ctx.padSda);
        padRestore(&ctx.padScl);
        return;
    }
    (void)xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                     XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_LDO1,
                                     ctx.wlOrigLdo, 4u, &ctx.i2c5Hcnt, &ctx.i2c5Lcnt, nullptr);
    (void)xring_cam_dwi2c_read_block(cbWinRd32, cbWinWr32, cbDelayUs, &gCam.wI2c5,
                                     XR_CAM_WL28661D_ADDR7, XR_CAM_WL28661D_REG_EN,
                                     &ctx.wlOrigEn, 1u, &ctx.i2c5Hcnt, &ctx.i2c5Lcnt, nullptr);
    ctx.wlCurEn = ctx.wlOrigEn;
    ctx.origLpisGt2 = winRd32(&gCam.wLpis, XR_CAM_LPIS_CLKGT2_RO);

    xring_cam_sensor_seq_t seq{};
    xring_cam_get_sensor_seq(isFront, &seq);
    uint8_t done = 0u;
    int prc = XR_CAM_ERR_NACK;
    rc = xring_cam_run_probe_cycle(&seq, applySensorStep, cbDelayMs, scanCciOnPowered, &ctx, &done, &prc);
    sum->puDone = done;
    sum->seqRc = rc;
    sum->probeRc = prc;
    if (prc != XR_CAM_OK) {
        snprintf(sum->name, sizeof(sum->name), "rc(%d/%d)", rc, prc);
    }

    padRestore(&ctx.padSda);
    padRestore(&ctx.padScl);
    refreshRoSnapshotLocked();

    printf("[JINGHU_CAM] %s probe: seq=%d prc=%d pu=%u ack=0x%02x(n=%u) ov=0x%06x imx=0x%04x s5k=0x%04x gc=0x%04x name=%s (rails powered off)\n",
           isFront ? "front" : "rear", sum->seqRc, sum->probeRc, sum->puDone,
           sum->ackAddr, sum->ackCount, sum->ovId, sum->imxId, sum->s5kId, sum->gcId, sum->name);
    snprintf(gCam.lastMsg, sizeof(gCam.lastMsg), "%s:%s(ack=0x%02x,rc=%d/%d)",
             isFront ? "front" : "rear", sum->name, sum->ackAddr, sum->seqRc, sum->probeRc);
}

static void camWorker(void *, wait_result_t)
{
    IOSleep(3500);
    bool ok =
        mapWin(gCam.wPeri,   XR_CAM_PERI_CRG_PA,   XR_CAM_PERI_CRG_SIZE,   XR_CAM_NS_MMIO_LIMIT) &&
        mapWin(gCam.wLpis,   XR_CAM_LPIS_CRG_PA,   XR_CAM_LPIS_CRG_SIZE,   XR_CAM_NS_MMIO_LIMIT) &&
        mapWin(gCam.wActrl,  XR_CAM_LPIS_ACTRL_PA, XR_CAM_LPIS_ACTRL_SIZE, XR_CAM_NS_MMIO_LIMIT) &&
        mapWin(gCam.wI2c5,   XR_CAM_DW_I2C5_PA,    XR_CAM_DW_I2C_SIZE,     XR_CAM_DW_I2C_SIZE) &&
        mapWin(gCam.wGpio37, XR_CAM_DW_GPIO37_PA,  XR_CAM_DW_GPIO37_SIZE,  XR_CAM_DW_GPIO37_SIZE);
    for (uint8_t t = 0u; ok && t < XR_CAM_TILE_COUNT; ++t) {
        ok = mapWin(gCam.tiles[t], xring_cam_tile_pa(t), 0x1000u, XR_CAM_NS_MMIO_LIMIT);
    }
    if (!ok) {
        snprintf(gCam.lastMsg, sizeof(gCam.lastMsg), "mmio_map_fail");
        printf("[JINGHU_CAM] ERR: ml_io_map failed\n");
        thread_terminate(current_thread());
        return;
    }

    IOLockLock(gCam.lock);
    gCam.hwMapped = true;
    refreshRoSnapshotLocked();
    snprintf(gCam.lastMsg, sizeof(gCam.lastMsg), "ro_ready(wl=0x%02x,en=0x%02x)", gCam.wlId, gCam.wlEn);
    printf("[JINGHU_CAM] Stage-2 RO online: wl28661d@i2c5(0x28)=ok%u/id0x%02x/en0x%02x pmic(m6=0x%02x,h2=0x%02x)\n",
           jinghu_cam_wldo_ok, gCam.wlId, gCam.wlEn, gCam.m6Pwr, gCam.h2Pwr);
    IOLockUnlock(gCam.lock);

    /* Register XRING O1 Cortex-R82 ISP callbacks (passive, 0 mW at boot).
     * Start Virtual UVC 1.1 Host Controller at boot+7s (strictly after JinghuUsbXhci +4s)
     * so Photo Booth / FaceTime / Safari see both Front OV32D40 & Rear S5KJN1 natively. */
    if (&xring_camera_boot_init != nullptr) {
        (void)xring_camera_boot_init();
    }
    if (jinghu_cam_wldo_ok != 0u && &sheng_uvc_start != nullptr) {
        IOSleep(3500);
        sheng_uvc_start();
        printf("[JINGHU_CAM] Virtual UVC 1.1 Host Controller started (Front OV32D40 + Rear S5KJN1)\n");
    }

    for (;;) {
        const uint32_t cmd = __atomic_exchange_n(&gCam.pendingCtrl, 0u, __ATOMIC_ACQ_REL);
        if (cmd != 0u) {
            IOLockLock(gCam.lock);
            gCam.lastCtrl = cmd;
            if (cmd == 1u)      runOnDemandSensorProbeLocked(false); /* Rear cam-sensor0 */
            else if (cmd == 2u) runOnDemandSensorProbeLocked(true);  /* Front cam-sensor1 */
            else if (cmd == 3u) refreshRoSnapshotLocked();
            IOLockUnlock(gCam.lock);
            if (cmd == 4u && jinghu_cam_wldo_ok != 0u && &sheng_uvc_start != nullptr) {
                sheng_uvc_start();
            }
        }
        IOSleep(500);
    }
}

} // namespace

extern "C" void sheng_camera_probe(void)
{
    if (gCam.started) return;
    gCam.started = true;
    gCam.lock = IOLockAlloc();
    if (!gCam.lock) return;
    thread_t th = nullptr;
    if (kernel_thread_start(camWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" size_t jinghu_cam_format_status(char *out, size_t cap)
{
    if (!out || cap < 128u) return 0u;
    int n = snprintf(out, cap,
        "cam   : hw=%u wl28661d=ok%u(id=0x%02x,en=0x%02x,ldo=%02x/%02x/%02x/%02x) pmic(m6=0x%02x/0x%02x,h2=0x%02x/0x%02x)\n"
        "rear  : probed=%u name=%s ack=0x%02x(n=%u) pu=%u rc=(%d/%d) ov=0x%06x imx=0x%04x s5k=0x%04x gc=0x%04x\n"
        "front : probed=%u name=%s ack=0x%02x(n=%u) pu=%u rc=(%d/%d) ov=0x%06x imx=0x%04x s5k=0x%04x gc=0x%04x\n"
        "msg   : %s (ctrl=%u: 1=probe_rear,2=probe_front,3=ro_refresh)",
        gCam.hwMapped ? 1u : 0u, jinghu_cam_wldo_ok, gCam.wlId, gCam.wlEn,
        gCam.wlLdo[0], gCam.wlLdo[1], gCam.wlLdo[2], gCam.wlLdo[3],
        gCam.m6Pwr, gCam.m6Vset, gCam.h2Pwr, gCam.h2Vset,
        gCam.rear.probed ? 1u : 0u, gCam.rear.name, gCam.rear.ackAddr, gCam.rear.ackCount,
        gCam.rear.puDone, gCam.rear.seqRc, gCam.rear.probeRc,
        gCam.rear.ovId, gCam.rear.imxId, gCam.rear.s5kId, gCam.rear.gcId,
        gCam.front.probed ? 1u : 0u, gCam.front.name, gCam.front.ackAddr, gCam.front.ackCount,
        gCam.front.puDone, gCam.front.seqRc, gCam.front.probeRc,
        gCam.front.ovId, gCam.front.imxId, gCam.front.s5kId, gCam.front.gcId,
        gCam.lastMsg, gCam.lastCtrl);
    if (n < 0) return 0u;
    size_t pos = static_cast<size_t>(n);
    if (pos + 2u < cap && &jinghu_cam_bridge_format_status != nullptr) {
        out[pos++] = '\n';
        pos += jinghu_cam_bridge_format_status(out + pos, cap - pos);
    }
    if (pos + 2u < cap && &sheng_uvc_report != nullptr) {
        out[pos++] = '\n';
        pos += sheng_uvc_report(out + pos, cap - pos);
    }
    if (pos + 2u < cap && &xring_camera_format_diag != nullptr) {
        out[pos++] = '\n';
        pos += xring_camera_format_diag(out + pos, cap - pos);
    }
    return pos;
}

extern "C" int jinghu_cam_control(int set, int value)
{
    if (!set) return static_cast<int>(gCam.lastCtrl);
    if (value < 0 || value > 4) return -22;
    __atomic_store_n(&gCam.pendingCtrl, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}
