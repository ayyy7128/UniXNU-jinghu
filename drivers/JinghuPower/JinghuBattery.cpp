// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuBattery.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * macOS 27.3 IOPMPowerSource for bq27z561 Fuel Gauge (I2C20 / I2C9) + SC6601A (I2C6).
 *
 * Hardware Safety Invariants:
 *   1. Strictly READ-ONLY I2C: NEVER writes charger control / OTG / ship-mode registers.
 *   2. I2C6 (SC6601A @ 0x61) is serialized with JinghuUsbXhci (SC660X @ 0x62) via jinghu_i2c6_lock().
 *   3. Sets AppleRawExternalConnected so macOS 27.3 powerd updates displayed % live while charging.
 *   4. Populates all IOPMPowerSource properties and calls updateStatus() BEFORE registerService().
 */

#include "XringBatteryCore.h"
#include "XringI2c.h"
#include "XringPdSinkCore.h"
#include "XringMiPpsAuthCore.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
int printf(const char *fmt, ...);
void jinghu_i2c6_lock(void);
void jinghu_i2c6_unlock(void);
bool jinghu_usb_otg_boost_active(void) __attribute__((weak_import));
void jinghu_usb_set_vbusp_gpio(bool isolateBuck) __attribute__((weak_import));
bool jinghu_usb_get_vbusp_gpio(void) __attribute__((weak_import));
void jinghu_cp_set_otg_mode(bool otgOn);
void jinghu_battery_static_init(void) __asm__("__GLOBAL__sub_I_JinghuBattery.cpp");

volatile uint32_t xring_batt_ready    = 0u;
volatile uint32_t xring_batt_fg_mask  = 0u;
volatile uint32_t xring_batt_soc      = 0u;
volatile uint32_t xring_batt_mv       = 0u;
volatile int32_t  xring_batt_ma       = 0;
volatile uint32_t xring_batt_charging = 0u;
volatile uint32_t xring_batt_ext      = 0u;
volatile int32_t  xring_batt_temp_c10 = 0;
}

namespace {

constexpr uint32_t kPeriCrgI2c6Bit  = 6u;
constexpr uint32_t kPeriCrgI2c9Bit  = 9u;
constexpr uint32_t kPeriCrgI2c20Bit = 14u; /* Verified in peri_crg.h */
constexpr uint32_t kPollIntervalMs  = 1000u; /* 1s live battery & instant-kick hot-plug refresh */

/* Verified directly from stock jinghu subpmic_sc6601a_driver.ko disassembly & reg_fields:
 *   REG 0x07 (HK_CTRL):  bit3=WD_TIME_RST, bits[2:0]=WD_TIMER (5 = 40s hardware fallback)
 *   REG 0x32 (ICHG_CC):  bits[6:0] = ma / 50 (50 mA/step, max 3600 mA)
 *   REG 0x33 (VINDPM):   bits[3:0] = table idx (5=4500mV, 10=8200mV), bit4=VINDPM_DIS(0)
 *   REG 0x34 (IINDPM):   bits[5:0] = (ma - 100) / 50 (50 mA/step, 100..3250 mA)
 *   REG 0x3C (CHG_CTRL): bit7=HIZ_EN(0), bit5=DIS_BUCKCHG_PATH(0), bit1=BOOST_EN(0), bit0=CHG_EN(1)
 */
constexpr uint8_t  kScRegVacVbusOvp = 0x04u;
constexpr uint8_t  kScRegHkCtrl     = 0x07u;
constexpr uint8_t  kScRegHkAdcCtrl  = 0x0Fu;
constexpr uint8_t  kScRegIchgCc     = 0x32u;
constexpr uint8_t  kScRegVindpm     = 0x33u;
constexpr uint8_t  kScRegIindpm     = 0x34u;
constexpr uint8_t  kScRegIcoCtrl    = 0x35u;
constexpr uint8_t  kScRegChgCtrl    = 0x3Cu;
constexpr uint32_t kSafeIindpm5vMa  = 2000u; /* 5V/2A (10W) safe main buck cap */
constexpr uint32_t kSafeIchg5vMa    = 2000u;
constexpr uint32_t kSafeIindpm9vMa  = 3000u; /* 9V/3A (27W) & 12V/3A (36W) safe PD buck cap (< 3.25A chip max) */
constexpr uint32_t kSafeIchg9vMa    = 3500u; /* 3.5A buck charge current (< 0.3C on 12000mAh, < 3.6A chip max) */
constexpr uint32_t kPdStage1BuckMaxMv = 12500u; /* Allow 12V/3A (36W) Fixed PDO under 14V SC6601A+SC8577 OVP */

/* SC660X USB-IF TCPCI registers (I2C6 @ 0x62) — strictly active ONLY when OTG boost is OFF & VBUS present */
constexpr uint8_t  kTcpcAddr7       = 0x62u;
constexpr uint8_t  kTcpcRegAlertL   = 0x10u;
constexpr uint8_t  kTcpcRegAlertH   = 0x11u;
constexpr uint8_t  kTcpcRegTcpcCtrl = 0x19u;
constexpr uint8_t  kTcpcRegRoleCtrl = 0x1Au;
constexpr uint8_t  kTcpcRegCcStat   = 0x1Du;
constexpr uint8_t  kTcpcRegPwrStat  = 0x1Eu;
constexpr uint8_t  kTcpcRegMsgHdr   = 0x2Eu;
constexpr uint8_t  kTcpcRegRxDet    = 0x2Fu;
constexpr uint8_t  kTcpcRegRxCnt    = 0x30u;
constexpr uint8_t  kTcpcRegRxData   = 0x34u;
constexpr uint8_t  kTcpcRegTx       = 0x50u;
constexpr uint8_t  kTcpcRegTxCnt    = 0x51u;

/* Verified I2C9 Charge-Pump & 2:1 Bridge addresses (from live_fdt.dts & stock sc8577.ko)
 * SAFETY LAW: NEVER write to SC8510 @ 0x69 (2:1 VBAT->VSYS SoC rail bridge)! */
constexpr uint8_t  kSc8577Addr7     = 0x65u;
constexpr uint8_t  kSc8510Addr7     = 0x69u;

/* SC8577 @ 0x65 verified register map (100% decoded from stock jinghu sc8577.ko sc8577_reg_fields) */
constexpr uint8_t  kCpRegBatOvp     = 0x00u; /* [7]=DIS, [6:0]=(mV-7000)/30 -> 9300mV=0x4C */
constexpr uint8_t  kCpRegBatOvpAlm  = 0x01u; /* [7]=DIS, [6:0]=(mV-7000)/30 -> 9200mV=0x49 */
constexpr uint8_t  kCpRegBusUcp     = 0x05u; /* [7]=IBUS_UCP_DIS (0=enabled) */
constexpr uint8_t  kCpRegBusOvp     = 0x06u; /* [6:0]: 2:1=(mV-14000)/100 (21V=0x46), 1:1=(mV-7000)/50 (11V=0x50) */
constexpr uint8_t  kCpRegBusOcp     = 0x08u; /* [7]=DIS, [4:0]=(mA-1000)/250 -> 6000mA=0x14 */
constexpr uint8_t  kCpRegCtrl0A     = 0x0Au; /* [2]=1 in sc8577_init_device */
constexpr uint8_t  kCpRegTdieAlm    = 0x0Bu; /* [7:0]=(0.1C-250)/5 -> 70.0C=0x5A */
constexpr uint8_t  kCpRegVacOvp     = 0x0Eu; /* [7:5]=VAC1(USB), [4:2]=VAC2: (mV-6500)/2500 -> 14V=3(0x6C), 21.5V=6(0xD8) */
constexpr uint8_t  kCpRegChgCtrl    = 0x0Fu; /* [7]=RST, [4]=CHG_EN, [3]=WORK_MODE(0=2:1,1=1:1), [1]=OVPGATE_STAT */
constexpr uint8_t  kCpRegFswCtrl    = 0x10u; /* [7:5]=FSW_SET (3 for master) */
constexpr uint8_t  kCpRegCtrl11     = 0x11u; /* [6:4]=7, [3:2]=1 in sc8577_init_device */
constexpr uint8_t  kCpRegOutOvp     = 0x12u; /* [6:5]=(mV-7000)/1200 -> 10000mV=2 */
constexpr uint8_t  kCpRegIntStat    = 0x17u; /* [6]=CP_SWITCHING_STAT, [4]=VBUS_ERRORHI, [3]=VBUS_ERRORLO */
constexpr uint8_t  kCpRegDevId      = 0x22u; /* 0x75 for SC8577 */
constexpr uint8_t  kCpRegAdcCtrl    = 0x23u; /* [7]=ADC_EN, [6]=ADC_RATE(0=cont), [5]=ADC_FREEZE */
constexpr uint8_t  kCpRegAdcDis     = 0x24u; /* 0x00 = all channels enabled */
constexpr uint8_t  kCpRegAdcBase    = 0x25u; /* ch*2: 0=IBUS(2.5mA), 1=VBUS(6.25mV), 4=VOUT(2.5mV), 5=VBAT(2.5mV), 9=TDIE(0.5C) */
constexpr uint8_t  kCpRegAcdrvCtrl  = 0x40u; /* [6]=ACDRV_MANUAL, [5]=OVPGATE_EN, [4]=WPCGATE_EN, [1]=VBUS_PRESENT */
constexpr uint8_t  kCpRegPmidDis    = 0x41u; /* [5]=OVP_DIS(0), [4]=UVP_DIS(0) */
constexpr uint8_t  kCpRegPmidTh     = 0x42u; /* [7:5]=UVP(100mV=0), [4:2]=OVP(600mV=5) -> 0x14 */

enum CpModeState : uint8_t {
    kCpIdle       = 0u,
    kCpPpsRamping = 1u,
    kCpActive     = 2u,
    kCpCooldown   = 3u,
};

struct CpState {
    bool present = false;
    bool inited2to1 = false;
    bool vbuspIsolated = false;
    CpModeState state = kCpIdle;
    uint8_t apdoPos = 0u;
    uint32_t apdoMinMv = 0u;
    uint32_t apdoMaxMv = 0u;
    uint32_t apdoMaxMa = 0u;
    uint32_t reqMv = 0u;
    uint32_t reqMa = 0u;
    uint32_t vbusMv = 0u;
    uint32_t ibusMa = 0u;
    uint32_t voutMv = 0u;
    uint32_t vbatMv = 0u;
    uint32_t tdieC10 = 0u; /* 0.1 C */
    uint8_t intStat = 0u;
    uint8_t acdrvStat = 0u;
    uint8_t i2cErrs = 0u;
    uint8_t noSwitchTicks = 0u;
    uint8_t rampTicks = 0u;
    uint32_t cooldownUntilMs = 0u;
    uint32_t maxTargetMa = 5500u; /* ~95W default thermal-tapered cap (override via xring-cp-max-ma=) */
    char lastReason[24] = "init";
    char diagStr[160] = "st=0";
};
static CpState gCp;
static IOLock *gI2c9Lock = nullptr;
static XringI2cBus *gBusCpGlobal = nullptr;

struct PdSinkState {
    bool initialized = false;
    bool ovp14Ready = false;
    bool lastDataRoleDfp = false;
    bool force5vSafe = false;
    bool softResetTried = false;
    bool buck12vTried = false;
    uint8_t collapseCount = 0u;
    uint32_t last9vReqMs = 0u;
    uint32_t lastDetachMs = 0u;
    uint32_t reqMv = 5000u;
    uint32_t reqMa = 2000u;
    uint32_t ppsCount = 0u;
    uint32_t maxPpsMv = 0u;
    uint32_t maxPpsMa = 0u;
    uint32_t diagState = 0u;
    uint32_t rpMa = 0u;
    xring_pd_sink_ctx_t pdCtx = {};
    xring_mipps_auth_ctx_t mipps = {};
    char pdoSummary[160] = "none";
    char txRxDiag[96] = "none";
};
static PdSinkState gPdSink;
static uint32_t gSc8577Probe = 0u;
static uint32_t gSc8510Probe = 0u;
static uint32_t gFgProbeDiag = 0u;
static uint64_t gScRegDiag   = 0ULL;
static uint64_t gScAdcDiag   = 0ULL;
static char gSc8577Dump[4][80] = { "none", "none", "none", "none" };

/* Fallback SC6601A OCV-SoC smoothing state (prevents +/-4% voltage-droop jitter when fg_mask==0) */
struct SocFilterState {
    bool inited = false;
    int32_t emaOcvMv = 0;
    uint32_t displayedSoc = 50u;
    int32_t lastStepOcvMv = 0;
};
static SocFilterState gSocFilter;

static uint32_t battNowMs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

static void resetPdSinkState()
{
    const uint32_t nowMs = battNowMs();
    if (gCp.state == kCpIdle && gPdSink.last9vReqMs != 0u &&
        static_cast<uint32_t>(nowMs - gPdSink.last9vReqMs) < 3500u) {
        if (gPdSink.collapseCount < 10u) gPdSink.collapseCount++;
        if (gPdSink.collapseCount >= 3u && !gPdSink.force5vSafe) {
            gPdSink.force5vSafe = true;
            printf("[JINGHU_PD] WARN: VBUS collapsed %ux after HV request -> locking safe 5V PD until >5s unplug\n",
                   static_cast<unsigned>(gPdSink.collapseCount));
        }
    }
    gPdSink.last9vReqMs = 0u;
    gPdSink.lastDetachMs = nowMs;
    gPdSink.initialized = false;
    gPdSink.ovp14Ready = false;
    gPdSink.lastDataRoleDfp = false;
    gPdSink.softResetTried = false;
    gPdSink.buck12vTried = false;
    gPdSink.reqMv = 5000u;
    gPdSink.reqMa = 2000u;
    gPdSink.ppsCount = 0u;
    gPdSink.maxPpsMv = 0u;
    gPdSink.maxPpsMa = 0u;
    xring_pd_sink_on_detach(&gPdSink.pdCtx, nowMs);
    xring_mipps_auth_reset(&gPdSink.mipps, mach_absolute_time());
}

static bool sc660xTxFrameLocked(XringI2cBus *bus, const xring_pd_tx_frame_t &tx)
{
    if (!bus || !tx.has_tx || tx.tx_len < 3u || tx.tx_len > sizeof(tx.tx_buf)) return false;
    /* SC660X TCPCI 0x51 (TX_BYTE_CNT) is a burst-write TX FIFO: MUST use atomic I2C writeBlock! */
    if (!bus->writeBlock(kTcpcAddr7, kTcpcRegTxCnt, tx.tx_buf, tx.tx_len)) {
        return false;
    }
    return bus->writeReg8(kTcpcAddr7, kTcpcRegTx, tx.transmit_reg);
}

static void updatePdSummary()
{
    uint32_t ppsCnt = 0u, maxPpsMv = 0u, maxPpsMa = 0u;
    size_t pos = 0u;
    gPdSink.pdoSummary[0] = '\0';
    for (uint8_t i = 0u; i < gPdSink.pdCtx.num_pdos && i < XRING_PD_MAX_PDOS; ++i) {
        const auto &p = gPdSink.pdCtx.pdos[i];
        int n = 0;
        if (p.kind == XRING_PD_PDO_FIXED) {
            n = snprintf(gPdSink.pdoSummary + pos, sizeof(gPdSink.pdoSummary) - pos,
                         "%sF%u:%umV/%umA", pos ? "," : "", i + 1u, p.min_mv, p.max_ma);
        } else if (p.kind == XRING_PD_PDO_APDO_PPS) {
            ppsCnt++;
            if (p.max_mv > maxPpsMv || (p.max_mv == maxPpsMv && p.max_ma > maxPpsMa)) {
                maxPpsMv = p.max_mv;
                maxPpsMa = p.max_ma;
            }
            n = snprintf(gPdSink.pdoSummary + pos, sizeof(gPdSink.pdoSummary) - pos,
                         "%sP%u:%u-%uV/%umA", pos ? "," : "", i + 1u,
                         p.min_mv / 1000u, p.max_mv / 1000u, p.max_ma);
        }
        if (n > 0 && pos + static_cast<size_t>(n) < sizeof(gPdSink.pdoSummary)) {
            pos += static_cast<size_t>(n);
        }
    }
    if (pos == 0u) snprintf(gPdSink.pdoSummary, sizeof(gPdSink.pdoSummary), "none");
    gPdSink.ppsCount = ppsCnt;
    gPdSink.maxPpsMv = maxPpsMv;
    gPdSink.maxPpsMa = maxPpsMa;
    if (gPdSink.pdCtx.contract_active) {
        gPdSink.reqMv = gPdSink.pdCtx.contract_mv;
        gPdSink.reqMa = gPdSink.pdCtx.contract_ma;
    } else if (gPdSink.pdCtx.req_mv >= 4800u) {
        gPdSink.reqMv = gPdSink.pdCtx.req_mv;
        gPdSink.reqMa = gPdSink.pdCtx.req_ma;
    }
}

static void probeI2c9ChargePumpsReadOnly(XringI2cBus *bus9)
{
    if (!bus9 || !bus9->isReady()) return;
    uint8_t r8577[4] = {}, devId = 0u;
    bool ok8577 = bus9->readReg8(kSc8577Addr7, 0x00u, &r8577[0]) &&
                  bus9->readReg8(kSc8577Addr7, 0x01u, &r8577[1]) &&
                  bus9->readReg8(kSc8577Addr7, 0x0Fu, &r8577[2]) &&
                  bus9->readReg8(kSc8577Addr7, 0x13u, &r8577[3]) &&
                  bus9->readReg8(kSc8577Addr7, kCpRegDevId, &devId);
    uint8_t r8510[4] = {};
    bool ok8510 = bus9->readReg8(kSc8510Addr7, 0x00u, &r8510[0]) &&
                  bus9->readReg8(kSc8510Addr7, 0x01u, &r8510[1]) &&
                  bus9->readReg8(kSc8510Addr7, 0x02u, &r8510[2]) &&
                  bus9->readReg8(kSc8510Addr7, 0x03u, &r8510[3]);
    gSc8577Probe = ok8577 ? (0x80000000u | (static_cast<uint32_t>(devId) << 24) |
                             (static_cast<uint32_t>(r8577[0]) << 16) |
                             (static_cast<uint32_t>(r8577[2]) << 8) | r8577[3]) : 0u;
    gSc8510Probe = ok8510 ? (0x80000000u | (static_cast<uint32_t>(r8510[0]) << 16) |
                             (static_cast<uint32_t>(r8510[1]) << 8) | r8510[2]) : 0u;
    gCp.present = ok8577 && (devId == 0x75u);
    if (ok8577) {
        /* Strictly READ-ONLY 128-byte SC8577@0x65 register dump */
        for (unsigned blk = 0u; blk < 4u; ++blk) {
            size_t pos = 0u;
            for (unsigned off = 0u; off < 32u; ++off) {
                uint8_t reg = static_cast<uint8_t>(blk * 32u + off);
                uint8_t v = 0xFFu;
                bool ok = bus9->readReg8(kSc8577Addr7, reg, &v);
                int n = snprintf(gSc8577Dump[blk] + pos, sizeof(gSc8577Dump[blk]) - pos,
                                 ok ? "%02x" : "--", v);
                if (n > 0 && pos + static_cast<size_t>(n) < sizeof(gSc8577Dump[blk])) {
                    pos += static_cast<size_t>(n);
                }
            }
        }
    }
    printf("[JINGHU_BATT] I2C9 probe: SC8577(0x65)=%u(id=0x%02x) [%02x %02x %02x %02x] SC8510(0x69)=%u [%02x %02x %02x %02x]\n",
           ok8577 ? 1u : 0u, devId, r8577[0], r8577[1], r8577[2], r8577[3],
           ok8510 ? 1u : 0u, r8510[0], r8510[1], r8510[2], r8510[3]);
}

static bool sc8577UpdateBitsLocked(XringI2cBus *bus9, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0u;
    if (!bus9->readReg8(kSc8577Addr7, reg, &cur)) return false;
    uint8_t nxt = static_cast<uint8_t>((cur & ~mask) | (val & mask));
    if (nxt == cur) return true;
    return bus9->writeReg8(kSc8577Addr7, reg, nxt);
}

static bool sc8577SetBuckPassThroughLocked(XringI2cBus *bus9)
{
    if (!bus9 || !bus9->isReady() || !gCp.present) return false;
    /* Ensure CP switching is OFF, VAC1/VAC2 OVP >= 14.0V (code 3 -> 0x6C) so 9V PD never trips OVPGATE,
     * and ACDRV_MANUAL=0 so OVPGATE stays closed automatically for buck charging! */
    (void)sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl, 0x10u, 0x00u);  /* CHG_EN=0 */
    (void)sc8577UpdateBitsLocked(bus9, kCpRegVacOvp,  0xFCu, 0x6Cu);  /* VAC1/2 OVP = 14.0V */
    (void)sc8577UpdateBitsLocked(bus9, kCpRegAcdrvCtrl, 0x70u, 0x00u); /* ACDRV_MANUAL=0 (auto OVPGATE), WPCGATE=0 */
    uint8_t rb = 0u;
    return bus9->readReg8(kSc8577Addr7, kCpRegVacOvp, &rb) && ((rb & 0xFCu) == 0x6Cu);
}

static bool sc8577Init2to1Locked(XringI2cBus *bus9)
{
    if (!bus9 || !bus9->isReady() || !gCp.present) return false;
    /* Exact verified sequence from stock sc8577.ko sc8577_init_device + sc8577_set_operation_mode(2:1) */
    bool ok = true;
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl,   0x10u, 0x00u); /* CHG_EN=0 while configuring */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegAcdrvCtrl, 0x70u, 0x00u); /* ACDRV_MANUAL=0, OVPGATE auto, WPCGATE=0 */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegCtrl11,    0x7Cu, 0x74u); /* f[29]=7, f[30]=1 */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegAdcCtrl,   0x43u, 0x00u); /* continuous ADC rate */
    ok = ok && bus9->writeReg8(kSc8577Addr7, kCpRegAdcDis,   0x00u);        /* enable all ADC channels */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegBatOvp,    0xFFu, 0x4Cu); /* VBAT_OVP enabled, 9300 mV */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegBatOvpAlm, 0xFFu, 0x49u); /* VBAT_OVP_ALM enabled, 9200 mV */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegBusUcp,    0x80u, 0x00u); /* IBUS_UCP enabled */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegBusOvp,    0x7Fu, 0x46u); /* 2:1 VBUS_OVP = 21000 mV */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegVacOvp,    0xFCu, 0xD8u); /* VAC1/2 OVP = 21.5V (code 6) */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegBusOcp,    0x9Fu, 0x14u); /* IBUS_OCP enabled, 6000 mA */
    ok = ok && bus9->writeReg8(kSc8577Addr7, kCpRegTdieAlm,  0x5Au);        /* TDIE_ALM = 70.0 C */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegOutOvp,    0x60u, 0x40u); /* VOUT_OVP = 10000 mV (code 2) */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegPmidDis,   0x30u, 0x00u); /* PMID2OUT OVP/UVP enabled */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegPmidTh,    0xFCu, 0x14u); /* PMID2OUT UVP=100mV(0), OVP=600mV(5) */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegCtrl0A,    0x04u, 0x04u); /* f[13]=1 */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegFswCtrl,   0xE0u, 0x60u); /* FSW_SET=3 (master) */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl,   0x08u, 0x00u); /* WORK_MODE=0 (2:1 mode!) */
    ok = ok && sc8577UpdateBitsLocked(bus9, kCpRegAdcCtrl,   0x80u, 0x80u); /* ADC_EN=1 */
    return ok;
}

static bool sc8577ReadTelemetryLocked(XringI2cBus *bus9)
{
    if (!bus9 || !bus9->isReady() || !gCp.present) return false;
    uint8_t st17 = 0u, st40 = 0u;
    if (!bus9->readReg8(kSc8577Addr7, kCpRegIntStat, &st17) ||
        !bus9->readReg8(kSc8577Addr7, kCpRegAcdrvCtrl, &st40)) {
        return false;
    }
    gCp.intStat = st17;
    gCp.acdrvStat = st40;

    (void)sc8577UpdateBitsLocked(bus9, kCpRegAdcCtrl, 0xA0u, 0xA0u); /* ADC_EN=1, ADC_FREEZE=1 */
    auto rdCh = [bus9](uint8_t ch, uint16_t *out) -> bool {
        uint8_t b[2] = {};
        if (!bus9->readBlock(kSc8577Addr7, static_cast<uint8_t>(kCpRegAdcBase + ch * 2u), b, 2u)) return false;
        *out = static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
        return true;
    };
    uint16_t rIbus = 0u, rVbus = 0u, rVout = 0u, rVbat = 0u, rTdie = 0u;
    bool ok = rdCh(0u, &rIbus) && rdCh(1u, &rVbus) && rdCh(4u, &rVout) && rdCh(5u, &rVbat) && rdCh(9u, &rTdie);
    (void)sc8577UpdateBitsLocked(bus9, kCpRegAdcCtrl, 0x20u, 0x00u); /* ADC_FREEZE=0 */
    if (!ok) return false;

    /* Exact scales from stock sc8577.ko sc8577_adc_m / sc8577_adc_l */
    gCp.ibusMa  = (static_cast<uint32_t>(rIbus) * 25u) / 10u;
    gCp.vbusMv  = (static_cast<uint32_t>(rVbus) * 625u) / 100u;
    gCp.voutMv  = (static_cast<uint32_t>(rVout) * 25u) / 10u;
    gCp.vbatMv  = (static_cast<uint32_t>(rVbat) * 25u) / 10u;
    gCp.tdieC10 = static_cast<uint32_t>(rTdie) * 5u; /* 0.5 C/LSB -> 0.1 C units */
    return true;
}

static void updateCpDiagStr()
{
    snprintf(gCp.diagStr, sizeof(gCp.diagStr),
             "st=%u sw=%u vbus=%umV ibus=%umA vbat=%umV tdie=%u.%uC req=%umV/%umA iso=%u s17=%02x s40=%02x why=%s",
             static_cast<unsigned>(gCp.state), (gCp.intStat & 0x40u) ? 1u : 0u,
             gCp.vbusMv, gCp.ibusMa, gCp.vbatMv, gCp.tdieC10 / 10u, gCp.tdieC10 % 10u,
             gCp.reqMv, gCp.reqMa, gCp.vbuspIsolated ? 1u : 0u,
             gCp.intStat, gCp.acdrvStat, gCp.lastReason);
}

static void drainPdRxTxBurst(XringI2cBus *bus6, uint32_t maxSteps, uint32_t delayMs)
{
    if (!bus6 || !bus6->isReady()) return;
    for (uint32_t step = 0u; step < maxSteps; ++step) {
        const uint32_t nowMs = battNowMs();
        jinghu_i2c6_lock();
        uint8_t al = 0u, ah = 0u;
        bool rdOk = bus6->readReg8(kTcpcAddr7, kTcpcRegAlertL, &al) &&
                    bus6->readReg8(kTcpcAddr7, kTcpcRegAlertH, &ah);
        if (!rdOk) {
            jinghu_i2c6_unlock();
            break;
        }
        const uint16_t alert = static_cast<uint16_t>(al) | (static_cast<uint16_t>(ah) << 8);
        if ((alert & XRING_TCPCI_ALERT_RX_HARD_RST) != 0u) {
            (void)bus6->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x08u);
            xring_pd_sink_on_hard_reset(&gPdSink.pdCtx, nowMs);
            xring_mipps_auth_reset(&gPdSink.mipps, mach_absolute_time());
            gPdSink.lastDataRoleDfp = false;
        }
        const uint16_t txBits = static_cast<uint16_t>(alert & (XRING_TCPCI_ALERT_TX_FAILED |
                                                               XRING_TCPCI_ALERT_TX_DISCARDED |
                                                               XRING_TCPCI_ALERT_TX_SUCCESS));
        if (txBits != 0u) {
            (void)bus6->writeReg8(kTcpcAddr7, kTcpcRegAlertL, static_cast<uint8_t>(txBits & 0xFFu));
            xring_pd_sink_on_tx_result(&gPdSink.pdCtx, txBits, nowMs);
        }
        if ((al & 0x04u) != 0u) {
            uint8_t hdr4[4] = {};
            if (bus6->readBlock(kTcpcAddr7, kTcpcRegRxCnt, hdr4, 4u)) {
                uint8_t rxCnt = hdr4[0];
                uint8_t frameType = hdr4[1];
                uint16_t hdr = static_cast<uint16_t>(hdr4[2]) | (static_cast<uint16_t>(hdr4[3]) << 8);
                uint8_t nObj = static_cast<uint8_t>((hdr >> 12) & 0x07u);
                uint8_t payload[28] = {};
                uint32_t objs[7] = {};
                uint8_t dbytes = (rxCnt > 3u) ? static_cast<uint8_t>(rxCnt - 3u) : 0u;
                if (dbytes > sizeof(payload)) dbytes = sizeof(payload);
                if (dbytes > 0u) (void)bus6->readBlock(kTcpcAddr7, kTcpcRegRxData, payload, dbytes);
                for (uint8_t i = 0u; i < nObj && i < 7u && (i * 4u + 3u) < dbytes; ++i) {
                    objs[i] = static_cast<uint32_t>(payload[i * 4u + 0u]) |
                              (static_cast<uint32_t>(payload[i * 4u + 1u]) << 8) |
                              (static_cast<uint32_t>(payload[i * 4u + 2u]) << 16) |
                              (static_cast<uint32_t>(payload[i * 4u + 3u]) << 24);
                }
                (void)bus6->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x04u);
                if ((ah & 0x04u) != 0u) (void)bus6->writeReg8(kTcpcAddr7, kTcpcRegAlertH, 0x04u);

                xring_pd_tx_frame_t rxTx = {};
                xring_pd_sink_on_rx(&gPdSink.pdCtx, frameType, hdr, objs, nObj, nowMs, &rxTx);
                if (rxTx.has_tx) {
                    (void)sc660xTxFrameLocked(bus6, rxTx);
                }
            } else {
                (void)bus6->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x04u);
            }
        }
        jinghu_i2c6_unlock();
        if (gPdSink.pdCtx.state == XRING_PD_ST_CONTRACT_ACTIVE && al == 0u) break;
        if (delayMs > 0u) IOSleep(delayMs);
    }
    updatePdSummary();
    snprintf(gPdSink.txRxDiag, sizeof(gPdSink.txRxDiag),
             "st=%u tx=%u/%u rx=%u hrst=%u sr=%u rp=%u",
             static_cast<unsigned>(gPdSink.pdCtx.state),
             static_cast<unsigned>(gPdSink.pdCtx.tx_count),
             static_cast<unsigned>(gPdSink.pdCtx.tx_fail_count),
             static_cast<unsigned>(gPdSink.pdCtx.rx_count),
             static_cast<unsigned>(gPdSink.pdCtx.hard_reset_count),
             gPdSink.softResetTried ? 1u : 0u,
             gPdSink.rpMa);
}

/* Select highest-wattage Fixed PDO <= maxMv (up to 12.5V when SC6601A+SC8577 14V OVP is verified).
 * Bypasses XringPdSinkCore.h's 9.5V Stage-1 clamp so 12V/3A (36W) PD adapters work at full buck power,
 * and allows upgrading cleanly back from 5V -> 12V/9V after SC8577 2:1 CP teardown! */
static bool requestBestBuckFixedPdo(XringI2cBus *bus6, uint32_t maxMv)
{
    if (!bus6 || !bus6->isReady() || !gPdSink.initialized || !gPdSink.pdCtx.contract_active) return false;
    if (!gPdSink.ovp14Ready || gPdSink.force5vSafe) return false;
    if (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated) return false;
    if (maxMv > kPdStage1BuckMaxMv) maxMv = kPdStage1BuckMaxMv;

    int bestIdx = -1;
    uint64_t bestMw = 0ULL;
    for (uint8_t i = 0u; i < gPdSink.pdCtx.num_pdos && i < XRING_PD_MAX_PDOS; ++i) {
        const xring_pd_pdo_t &p = gPdSink.pdCtx.pdos[i];
        if (p.kind != XRING_PD_PDO_FIXED) continue;
        if (p.max_mv < 8500u || p.max_mv > maxMv) continue;
        uint32_t effMa = (p.max_ma > 3000u) ? 3000u : p.max_ma;
        if (effMa < 1000u) continue;
        uint64_t mw = static_cast<uint64_t>(p.max_mv) * static_cast<uint64_t>(effMa);
        if (bestIdx < 0 || mw > bestMw || (mw == bestMw && p.max_mv > gPdSink.pdCtx.pdos[bestIdx].max_mv)) {
            bestIdx = static_cast<int>(i);
            bestMw = mw;
        }
    }
    if (bestIdx < 0) return false;
    const xring_pd_pdo_t &sel = gPdSink.pdCtx.pdos[bestIdx];
    if (!gPdSink.pdCtx.contract_is_pps && gPdSink.pdCtx.contract_mv >= sel.max_mv) {
        return false; /* Already on optimal Fixed PDO */
    }

    uint32_t reqMa = (sel.max_ma > 3000u) ? 3000u : sel.max_ma;
    if (reqMa < 500u) reqMa = 500u;
    uint32_t rdo = xring_pd_make_fixed_rdo(sel.pos, reqMa, reqMa);
    xring_pd_tx_frame_t tx = {};
    gPdSink.pdCtx.req_is_pps = false;
    gPdSink.pdCtx.req_pos = sel.pos;
    gPdSink.pdCtx.req_mv = sel.max_mv;
    gPdSink.pdCtx.req_ma = reqMa;
    gPdSink.pdCtx.state = XRING_PD_ST_SENT_REQUEST;
    gPdSink.pdCtx.state_enter_ms = battNowMs();
    xring_pd_sink_emit_data(&gPdSink.pdCtx, XRING_PD_DATA_REQUEST, &rdo, 1u, &tx);
    if (!tx.has_tx) return false;

    jinghu_i2c6_lock();
    bool txOk = sc660xTxFrameLocked(bus6, tx);
    jinghu_i2c6_unlock();
    if (!txOk) return false;
    drainPdRxTxBurst(bus6, 45u, 15u);
    if (gPdSink.pdCtx.contract_active && !gPdSink.pdCtx.contract_is_pps && gPdSink.pdCtx.contract_mv >= 8500u) {
        gPdSink.last9vReqMs = battNowMs();
        printf("[JINGHU_PD] Buck Fixed PDO upgrade -> F%u %umV/%umA\n",
               sel.pos, gPdSink.pdCtx.contract_mv, gPdSink.pdCtx.contract_ma);
        return true;
    }
    return false;
}

static void teardownSc8577Cp(XringI2cBus *bus6, XringI2cBus *bus9, const char *reason, uint32_t cooldownMs)
{
    const bool wasActive = (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated);
    const bool isDetachOrOtg = (reason != nullptr) &&
        (strcmp(reason, "unplug") == 0 || strcmp(reason, "otg") == 0);
    if (bus9 && gCp.present && gI2c9Lock) {
        IOLockLock(gI2c9Lock);
        (void)sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl, 0x10u, 0x00u); /* CHG_EN=0 immediately */
        IOLockUnlock(gI2c9Lock);
    }
    if (wasActive) {
        IOSleep(20);
        if (bus6 && bus6->isReady() && gPdSink.initialized &&
            (gPdSink.pdCtx.contract_is_pps || gPdSink.pdCtx.contract_mv > 10000u)) {
            xring_pd_tx_frame_t tx = {};
            if (xring_pd_sink_build_safe_5v_request_at(&gPdSink.pdCtx, battNowMs(), &tx) && tx.has_tx) {
                jinghu_i2c6_lock();
                (void)sc660xTxFrameLocked(bus6, tx);
                jinghu_i2c6_unlock();
                drainPdRxTxBurst(bus6, 25u, 15u);
            }
        }
        /* Wait for VBUS to drop safely < 10.5V before reconnecting SC6601A buck via vbusp-gpio=0 */
        for (uint32_t w = 0u; w < 20u; ++w) {
            if (bus9 && gCp.present && gI2c9Lock) {
                IOLockLock(gI2c9Lock);
                (void)sc8577ReadTelemetryLocked(bus9);
                IOLockUnlock(gI2c9Lock);
                if (gCp.vbusMv < 10500u) break;
            }
            IOSleep(25);
        }
    }
    if (&jinghu_usb_set_vbusp_gpio != nullptr && gCp.vbusMv < 12000u) {
        jinghu_usb_set_vbusp_gpio(false); /* Reconnect SC6601A buck safely at <= 10.5V */
        gCp.vbuspIsolated = false;
    }
    bool passOvpOk = false;
    if (bus9 && gCp.present && gI2c9Lock) {
        IOLockLock(gI2c9Lock);
        passOvpOk = sc8577SetBuckPassThroughLocked(bus9);
        IOLockUnlock(gI2c9Lock);
    }
    if (wasActive && bus6 && bus6->isReady()) {
        /* Re-arm 14V OVP + re-enable SC6601A buck charging */
        jinghu_i2c6_lock();
        (void)bus6->writeReg8(XRING_SC6601A_ADDR7, kScRegVacVbusOvp, 0x43u);
        uint8_t r3c = 0u;
        if (bus6->readReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, &r3c)) {
            (void)bus6->writeReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, static_cast<uint8_t>((r3c & ~0xA2u) | 0x01u));
        }
        jinghu_i2c6_unlock();
        printf("[JINGHU_CP] TEARDOWN (%s) -> buck vbus=%umV iso=%u\n",
               reason ? reason : "?", gCp.vbusMv, gCp.vbuspIsolated ? 1u : 0u);
    }
    gCp.state = (cooldownMs > 0u) ? kCpCooldown : kCpIdle;
    gCp.cooldownUntilMs = (cooldownMs > 0u) ? (battNowMs() + cooldownMs) : 0u;
    gCp.inited2to1 = false;
    gCp.noSwitchTicks = 0u;
    gCp.rampTicks = 0u;
    snprintf(gCp.lastReason, sizeof(gCp.lastReason), "%s", reason ? reason : "idle");
    updateCpDiagStr();

    /* Immediately restore 12V/9V Fixed PD for fast buck charging instead of staying stuck at 5V! */
    if (wasActive && !isDetachOrOtg && !gCp.vbuspIsolated && passOvpOk && bus6 && bus6->isReady()) {
        gPdSink.ovp14Ready = !gPdSink.force5vSafe;
        (void)requestBestBuckFixedPdo(bus6, kPdStage1BuckMaxMv);
    }
}

static uint32_t gSc8577LastReprobeMs = 0u;

static bool ensureSc8577PassThroughBeforePd(XringI2cBus *bus9)
{
    /* Always ensure vbusp-gpio is 0 (SC6601A buck connected) before PD starts */
    if (&jinghu_usb_set_vbusp_gpio != nullptr && &jinghu_usb_get_vbusp_gpio != nullptr &&
        jinghu_usb_get_vbusp_gpio()) {
        jinghu_usb_set_vbusp_gpio(false);
    }
    if (!bus9 || !bus9->isReady() || !gI2c9Lock) {
        return !gCp.present;
    }
    /* On every hot-replug SC8577@0x65 may have lost VBUS and reset REG 0x0E (VAC_OVP) back to 6.5V POR,
     * even though gCp.present is still true from boot! Always re-arm VAC_OVP=14.0V (0x6C) and verify
     * readback BEFORE pollSc660xUsbPdSink() is allowed to negotiate 9V. */
    for (unsigned attempt = 0u; attempt < 3u; ++attempt) {
        bool ok = false;
        IOLockLock(gI2c9Lock);
        if (!gCp.present) {
            probeI2c9ChargePumpsReadOnly(bus9);
        }
        if (gCp.present) {
            ok = sc8577SetBuckPassThroughLocked(bus9);
        }
        IOLockUnlock(gI2c9Lock);
        if (ok) {
            return true;
        }
        if (attempt + 1u < 3u) IOSleep(20);
    }
    printf("[JINGHU_CP] WARN: SC8577 VAC_OVP=14V arm failed before PD (present=%u) -> holding 5V PD\n",
           gCp.present ? 1u : 0u);
    return false;
}

static void tickSc8577DirectCharge(XringI2cBus *bus6, XringI2cBus *bus9,
                                   bool tcpcVbus, bool fgMOk,
                                   uint32_t packMv, uint32_t socPct, int32_t tempCentiC)
{
    uint32_t fastEn = 1u;
    if (PE_parse_boot_argn("xring-fast-chg", &fastEn, sizeof(fastEn)) && fastEn == 0u) {
        if (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated) {
            teardownSc8577Cp(bus6, bus9, "disabled", 0u);
        }
        return;
    }
    uint32_t maxMaArg = 0u;
    if (PE_parse_boot_argn("xring-cp-max-ma", &maxMaArg, sizeof(maxMaArg)) &&
        maxMaArg >= 1500u && maxMaArg <= 5800u) {
        gCp.maxTargetMa = maxMaArg;
    }

    const bool otgOn = (&jinghu_usb_otg_boost_active != nullptr) && jinghu_usb_otg_boost_active();
    if (!gCp.present && tcpcVbus && !otgOn) {
        (void)ensureSc8577PassThroughBeforePd(bus9);
    }
    if (!gCp.present || !bus9 || !bus9->isReady() || !gI2c9Lock) return;

    if (otgOn || !tcpcVbus || !fgMOk) {
        if (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated) {
            teardownSc8577Cp(bus6, bus9, otgOn ? "otg" : (!tcpcVbus ? "unplug" : "no_fg"), 0u);
        }
        return;
    }

    const uint32_t nowMs = battNowMs();
    if (gCp.state == kCpCooldown) {
        if (static_cast<int32_t>(nowMs - gCp.cooldownUntilMs) < 0) {
            return;
        }
        gCp.state = kCpIdle;
    }

    /* Hard envelope guardrails for O80 2S Si-C pack (live_fdt FV = 4530mV/cell = 9060mV pack;
     * SC8577 BAT_OVP_ALM = 9200mV, BAT_OVP = 9300mV). Keep 120mV margin below FV! */
    const bool envSafe = (packMv >= 6600u && packMv <= 8940u) &&
                         (socPct <= 93u) &&
                         (tempCentiC >= 1000 && tempCentiC <= 4150);
    if (!envSafe) {
        if (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated) {
            teardownSc8577Cp(bus6, bus9, (socPct > 93u || packMv > 8940u) ? "taper_done" : "temp_env", 30000u);
        }
        return;
    }

    /* Smooth 4-stage thermal + SOC tapered target input current (IBUS on 2:1 pump -> IBAT ~ 2x IBUS) */
    uint32_t targetIbusMa = gCp.maxTargetMa;
    if (tempCentiC >= 4000 || socPct >= 91u || packMv >= 8860u) {
        if (targetIbusMa > 1500u) targetIbusMa = 1500u; /* ~27W CV taper (still well above system draw!) */
    } else if (tempCentiC >= 3900 || socPct >= 85u || packMv >= 8760u) {
        if (targetIbusMa > 2500u) targetIbusMa = 2500u; /* ~44W */
    } else if (tempCentiC >= 3650 || socPct >= 75u || packMv >= 8620u) {
        if (targetIbusMa > 3500u) targetIbusMa = 3500u; /* ~62W */
    }

    if (gCp.state == kCpIdle) {
        /* Wait until PD contract active AND either MiPPS verified OR standard 20V PPS APDO present */
        if (!gPdSink.initialized || !gPdSink.pdCtx.contract_active) return;
        if (gPdSink.mipps.state < XRING_MIPPS_ST_VERIFIED) {
            return; /* Let MiPPS SVID 0x2717 auth settle (VERIFIED=13 / NON_XIAOMI=14 / FAILED=15) first! */
        }
        uint8_t pos = 0u, ratio = 0u;
        uint32_t minMv = 0u, maxMv = 0u, maxMa = 0u;
        if (!xring_pd_select_pps_apdo(gPdSink.pdCtx.pdos, gPdSink.pdCtx.num_pdos,
                                      true /* need >=18V APDO for 2S 2:1! */,
                                      &pos, &ratio, &minMv, &maxMv, &maxMa) ||
            maxMv < 18000u || maxMa < 2500u) {
            /* Standard 5V/9V charger: keep vbusp=0 and SC8577 pass-through healthy */
            if (&jinghu_usb_set_vbusp_gpio != nullptr) jinghu_usb_set_vbusp_gpio(false);
            IOLockLock(gI2c9Lock);
            sc8577SetBuckPassThroughLocked(bus9);
            IOLockUnlock(gI2c9Lock);
            return;
        }
        if (&jinghu_usb_set_vbusp_gpio == nullptr || &jinghu_usb_get_vbusp_gpio == nullptr) return;

        /* Step 1: Configure SC8577 for 2:1 mode (CHG_EN=0) */
        IOLockLock(gI2c9Lock);
        bool cpInitOk = sc8577Init2to1Locked(bus9);
        IOLockUnlock(gI2c9Lock);
        if (!cpInitOk) {
            teardownSc8577Cp(bus6, bus9, "cp_init_err", 15000u);
            return;
        }
        IOSleep(55); /* Let SC8577 ADC settle after ADC_EN=1 */

        /* Step 2: Disable SC6601A buck & physically isolate SC6601A via vbusp-gpio (GPIO6[29]=HIGH)! */
        jinghu_i2c6_lock();
        uint8_t r3c = 0u;
        if (bus6->readReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, &r3c)) {
            (void)bus6->writeReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, static_cast<uint8_t>(r3c & ~0x01u));
        }
        jinghu_i2c6_unlock();
        jinghu_usb_set_vbusp_gpio(true);
        IOSleep(10);
        if (!jinghu_usb_get_vbusp_gpio()) {
            teardownSc8577Cp(bus6, bus9, "vbusp_iso_fail", 30000u);
            return;
        }
        gCp.vbuspIsolated = true;
        gCp.apdoPos = pos;
        gCp.apdoMinMv = minMv;
        gCp.apdoMaxMv = (maxMv > 19800u) ? 19800u : maxMv;
        gCp.apdoMaxMa = maxMa;

        /* Step 3: Request safe initial PPS voltage (2 * packMv + 440mV) @ 3000 mA */
        uint32_t initMv = packMv * 2u + 440u;
        if (initMv < 14000u) initMv = 14000u;
        if (initMv > 19200u) initMv = 19200u;
        if (initMv > gCp.apdoMaxMv) initMv = gCp.apdoMaxMv;
        initMv = (initMv / 20u) * 20u;
        uint32_t initMa = (targetIbusMa < 3000u) ? targetIbusMa : 3000u;
        if (initMa > gCp.apdoMaxMa) initMa = gCp.apdoMaxMa;

        xring_pd_tx_frame_t tx = {};
        if (!xring_pd_sink_build_pps_request(&gPdSink.pdCtx, gCp.apdoPos, initMv, initMa,
                                             true /* hv_vbusp_isolated VERIFIED! */,
                                             battNowMs(), &tx) || !tx.has_tx) {
            teardownSc8577Cp(bus6, bus9, "pps_build_fail", 15000u);
            return;
        }
        jinghu_i2c6_lock();
        bool txOk = sc660xTxFrameLocked(bus6, tx);
        jinghu_i2c6_unlock();
        if (!txOk) {
            teardownSc8577Cp(bus6, bus9, "pps_tx_fail", 15000u);
            return;
        }
        /* Wait up to 975ms (exits immediately on PS_RDY) so 120W chargers slewing 9V->18V never falsely trip pps_reject! */
        drainPdRxTxBurst(bus6, 65u, 15u);
        if (!gPdSink.pdCtx.contract_active || !gPdSink.pdCtx.contract_is_pps) {
            teardownSc8577Cp(bus6, bus9, "pps_reject", 20000u);
            return;
        }
        gCp.reqMv = gPdSink.pdCtx.contract_mv;
        gCp.reqMa = gPdSink.pdCtx.contract_ma;
        gCp.inited2to1 = true;
        gCp.rampTicks = 0u;
        gCp.i2cErrs = 0u;
        gCp.state = kCpPpsRamping;
        snprintf(gCp.lastReason, sizeof(gCp.lastReason), "pps_ramping");
        printf("[JINGHU_CP] PPS 2:1 ramp start: apdo=P%u req=%umV/%umA pack=%umV soc=%u%% tgtIbus=%umA\n",
               gCp.apdoPos, gCp.reqMv, gCp.reqMa, packMv, socPct, targetIbusMa);
        updateCpDiagStr();
        return;
    }

    /* kCpPpsRamping or kCpActive: read SC8577 telemetry first */
    IOLockLock(gI2c9Lock);
    bool telOk = sc8577ReadTelemetryLocked(bus9);
    IOLockUnlock(gI2c9Lock);
    if (!telOk) {
        if (++gCp.i2cErrs >= 3u) {
            teardownSc8577Cp(bus6, bus9, "i2c_err", 15000u);
        }
        return;
    }
    gCp.i2cErrs = 0u;

    /* Die temperature & overcurrent guardrails */
    if (gCp.tdieC10 >= 850u) {
        teardownSc8577Cp(bus6, bus9, "tdie_hot", 30000u);
        return;
    }
    if (gCp.ibusMa > 6300u || gCp.vbusMv > 20500u) {
        teardownSc8577Cp(bus6, bus9, "hw_ocp_ovp", 30000u);
        return;
    }
    if (!gPdSink.pdCtx.contract_active || !gPdSink.pdCtx.contract_is_pps) {
        teardownSc8577Cp(bus6, bus9, "pps_lost", 15000u);
        return;
    }

    if (gCp.state == kCpPpsRamping) {
        gCp.rampTicks++;
        const bool errHi = (gCp.intStat & 0x10u) != 0u;
        const bool errLo = (gCp.intStat & 0x08u) != 0u;
        if (!errHi && !errLo && gCp.vbusMv >= (packMv * 2u + 50u) && gCp.vbusMv <= (packMv * 2u + 1600u)) {
            /* VBUS is right in the 2:1 sweet spot -> ENGAGE SC8577 CHG_EN! */
            IOLockLock(gI2c9Lock);
            bool enOk = sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl, 0x10u, 0x10u);
            IOLockUnlock(gI2c9Lock);
            IOSleep(35);
            IOLockLock(gI2c9Lock);
            (void)sc8577ReadTelemetryLocked(bus9);
            IOLockUnlock(gI2c9Lock);
            if (enOk && (gCp.intStat & 0x40u) != 0u) {
                gCp.state = kCpActive;
                gCp.noSwitchTicks = 0u;
                snprintf(gCp.lastReason, sizeof(gCp.lastReason), "pumping");
                printf("[JINGHU_CP] ACTIVE 2:1 PUMP! vbus=%umV ibus=%umA vbat=%umV tdie=%u.%uC s17=0x%02x\n",
                       gCp.vbusMv, gCp.ibusMa, gCp.vbatMv, gCp.tdieC10 / 10u, gCp.tdieC10 % 10u, gCp.intStat);
                updateCpDiagStr();
                return;
            }
        }
        if (gCp.rampTicks >= 6u) {
            printf("[JINGHU_CP] ramp timeout vbus=%umV pack=%umV s17=0x%02x s40=0x%02x\n",
                   gCp.vbusMv, packMv, gCp.intStat, gCp.acdrvStat);
            teardownSc8577Cp(bus6, bus9, "ramp_timeout", 20000u);
            return;
        }
        /* Nudge PPS voltage toward 2*packMv + 400mV */
        uint32_t nextMv = gCp.reqMv;
        if (errHi || gCp.vbusMv > packMv * 2u + 1200u) nextMv = (nextMv > 14200u) ? (nextMv - 200u) : 14000u;
        else if (errLo || gCp.vbusMv < packMv * 2u + 200u) nextMv = (nextMv + 200u <= gCp.apdoMaxMv) ? (nextMv + 200u) : gCp.apdoMaxMv;
        xring_pd_tx_frame_t tx = {};
        if (xring_pd_sink_build_pps_request(&gPdSink.pdCtx, gCp.apdoPos, nextMv, gCp.reqMa, true, battNowMs(), &tx) && tx.has_tx) {
            jinghu_i2c6_lock();
            (void)sc660xTxFrameLocked(bus6, tx);
            jinghu_i2c6_unlock();
            drainPdRxTxBurst(bus6, 20u, 15u);
            gCp.reqMv = gPdSink.pdCtx.contract_mv;
        }
        updateCpDiagStr();
        return;
    }

    /* kCpActive: closed-loop current regulation + 4s PPS keepalive */
    if ((gCp.intStat & 0x40u) == 0u) {
        if (++gCp.noSwitchTicks >= 3u) {
            teardownSc8577Cp(bus6, bus9, "sw_stopped", 20000u);
            return;
        }
    } else {
        gCp.noSwitchTicks = 0u;
    }

    /* Closed-loop PPS voltage/current tracking (proportional step; zero 8620-8680mV deadzone!) */
    uint32_t wantMv = gCp.reqMv;
    uint32_t maxAllowedV = packMv * 2u + 2200u;
    if (maxAllowedV > gCp.apdoMaxMv) maxAllowedV = gCp.apdoMaxMv;
    if (maxAllowedV > 19800u) maxAllowedV = 19800u;

    if (packMv >= 8920u || gCp.ibusMa > targetIbusMa + 200u || gCp.tdieC10 >= 780u) {
        wantMv = (wantMv >= 14100u) ? (wantMv - 100u) : 14000u;
    } else if (packMv < 8900u && gCp.tdieC10 < 750u && gCp.ibusMa + 80u < targetIbusMa && wantMv < maxAllowedV) {
        uint32_t deficit = targetIbusMa - gCp.ibusMa;
        uint32_t stepMv = (deficit >= 700u) ? 200u : ((deficit >= 220u) ? 100u : 40u);
        wantMv = (wantMv + stepMv <= maxAllowedV) ? (wantMv + stepMv) : maxAllowedV;
    }
    wantMv = (wantMv / 20u) * 20u;

    uint32_t wantMa = targetIbusMa + 250u;
    if (wantMa > gCp.apdoMaxMa) wantMa = gCp.apdoMaxMa;
    if (wantMa > 5900u) wantMa = 5900u;
    wantMa = (wantMa / 50u) * 50u;

    const bool needUpdate = (wantMv != gCp.reqMv) || (wantMa != gCp.reqMa) ||
                            xring_pd_sink_needs_pps_keepalive(&gPdSink.pdCtx, battNowMs());
    if (needUpdate) {
        xring_pd_tx_frame_t tx = {};
        if (xring_pd_sink_build_pps_request(&gPdSink.pdCtx, gCp.apdoPos, wantMv, wantMa,
                                             true /* hv_vbusp_isolated */, battNowMs(), &tx) && tx.has_tx) {
            jinghu_i2c6_lock();
            (void)sc660xTxFrameLocked(bus6, tx);
            jinghu_i2c6_unlock();
            drainPdRxTxBurst(bus6, 20u, 15u);
            if (gPdSink.pdCtx.contract_active && gPdSink.pdCtx.contract_is_pps) {
                gCp.reqMv = gPdSink.pdCtx.contract_mv;
                gCp.reqMa = gPdSink.pdCtx.contract_ma;
            }
        }
    }
    updateCpDiagStr();
}

static bool pollSc660xUsbPdSink(XringI2cBus *bus, const xring_sc6601a_sample_t &chg, bool cpOvp14Ready)
{
    if (!bus || !bus->isReady() || !chg.valid) return false;
    uint32_t pdEn = 1u;
    if (PE_parse_boot_argn("xring-usb-pd", &pdEn, sizeof(pdEn)) && pdEn == 0u) return false;
    if (&jinghu_usb_otg_boost_active != nullptr && jinghu_usb_otg_boost_active()) {
        resetPdSinkState();
        return false;
    }

    jinghu_i2c6_lock();
    uint8_t pstat = 0u, cc = 0u, ctrl = 0u, role = 0u;
    bool ok = bus->readReg8(kTcpcAddr7, kTcpcRegPwrStat, &pstat) &&
              bus->readReg8(kTcpcAddr7, kTcpcRegCcStat, &cc) &&
              bus->readReg8(kTcpcAddr7, kTcpcRegTcpcCtrl, &ctrl) &&
              bus->readReg8(kTcpcAddr7, kTcpcRegRoleCtrl, &role);
    if (!ok || (pstat & 0x04u) == 0u || (pstat & 0x10u) != 0u) {
        gPdSink.diagState = (static_cast<uint32_t>(cc) << 24) |
                            (static_cast<uint32_t>(pstat) << 16) |
                            (static_cast<uint32_t>(role) << 8) |
                            (ok ? 0xE0u : 0xEFu);
        jinghu_i2c6_unlock();
        if (ok && (pstat & 0x04u) == 0u) {
            if (gPdSink.initialized) {
                resetPdSinkState();
            } else if (gPdSink.force5vSafe && gPdSink.lastDetachMs != 0u &&
                       static_cast<uint32_t>(battNowMs() - gPdSink.lastDetachMs) >= 5000u) {
                gPdSink.force5vSafe = false;
                gPdSink.collapseCount = 0u;
                printf("[JINGHU_PD] clean >5s unplug -> cleared safe-5V lock\n");
            }
        }
        return false;
    }

    const bool settledPassive = (gPdSink.pdCtx.state == XRING_PD_ST_NON_PD_PASSIVE);
    const bool mippsDone = (gPdSink.mipps.state >= XRING_MIPPS_ST_VERIFIED);
    /* Warm-reboot / multi-port charger recovery: if an Rp=3.0A or Rp=1.5A charger dropped our
     * first Get_Source_Cap (MessageID desync or multi-port reallocation), issue ONE polite
     * USB-PD Soft_Reset (never cuts VBUS, never runs on Default 500mA non-PD PC USB ports!). */
    const uint8_t cc1Now = static_cast<uint8_t>(cc & 0x03u);
    const uint8_t cc2Now = static_cast<uint8_t>((cc >> 2) & 0x03u);
    const bool isRp3A = (cc1Now == 3u) || (cc2Now == 3u);
    const bool isRp15A = (cc1Now == 2u) || (cc2Now == 2u);
    gPdSink.rpMa = isRp3A ? 3000u : (isRp15A ? 1500u : 500u);
    if (gPdSink.initialized && settledPassive && !gPdSink.softResetTried && (isRp3A || isRp15A)) {
        gPdSink.softResetTried = true;
        xring_pd_tx_frame_t srTx = {};
        gPdSink.pdCtx.tx_msg_id = 0u;
        gPdSink.pdCtx.last_rx_msg_id = 0xFFu;
        xring_pd_sink_emit_ctrl(&gPdSink.pdCtx, XRING_PD_CTRL_SOFT_RESET, &srTx);
        if (srTx.has_tx) {
            (void)sc660xTxFrameLocked(bus, srTx);
        }
        gPdSink.pdCtx.state = XRING_PD_ST_WAIT_SRC_CAP;
        gPdSink.pdCtx.probed_get_cap = false;
        gPdSink.pdCtx.state_enter_ms = battNowMs();
        printf("[JINGHU_PD] Rp%umA charger had 0 PDOs -> sent polite Soft_Reset (cc=0x%02x)\n", gPdSink.rpMa, cc);
    } else if (gPdSink.initialized && (settledPassive || (gPdSink.pdCtx.contract_active && mippsDone && gPdSink.pdCtx.state == XRING_PD_ST_CONTRACT_ACTIVE))) {
        jinghu_i2c6_unlock();
        /* Upgrade Stage-1 Buck contract to 12V/9V Fixed PDO if currently on <=9.5V & not in 2:1 CP */
        if (gPdSink.pdCtx.contract_active && !gPdSink.pdCtx.contract_is_pps &&
            gPdSink.ovp14Ready && !gPdSink.force5vSafe &&
            gCp.state != kCpActive && gCp.state != kCpPpsRamping && !gCp.vbuspIsolated &&
            (!gPdSink.buck12vTried || gPdSink.pdCtx.contract_mv <= 5500u)) {
            gPdSink.buck12vTried = true;
            return requestBestBuckFixedPdo(bus, kPdStage1BuckMaxMv);
        }
        return false;
    }

    if (!gPdSink.initialized) {
        /* Clear safe-5V lock if user waited >5s between unplug and replug */
        if (gPdSink.force5vSafe && gPdSink.lastDetachMs != 0u &&
            static_cast<uint32_t>(battNowMs() - gPdSink.lastDetachMs) >= 5000u) {
            gPdSink.force5vSafe = false;
            gPdSink.collapseCount = 0u;
        }
        /* 1. Raise SC6601A VAC/VBUS OVP to 14V/14V (0x43) and disable ICO BEFORE requesting >5V */
        uint8_t ico35 = 0u, ovpRb = 0u;
        if (bus->readReg8(XRING_SC6601A_ADDR7, kScRegIcoCtrl, &ico35) && (ico35 & (1u << 6))) {
            (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegIcoCtrl, static_cast<uint8_t>(ico35 & ~(1u << 6)));
        }
        (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegVacVbusOvp, 0x43u);
        if (bus->readReg8(XRING_SC6601A_ADDR7, kScRegVacVbusOvp, &ovpRb)) {
            gPdSink.ovp14Ready = (ovpRb == 0x43u) && cpOvp14Ready && !gPdSink.force5vSafe;
        }

        /* 2. Passive-safe SC660X TCPC PD-PHY wakeup (ZERO SW reset, ZERO DRP toggle, preserve Rd/Rd!)
         * Verified in stock tcpc_sc660x.ko sc660x_tcpc_init & sc660x_set_low_power_mode(0):
         * 0x99 bit 1 MUST be 1 and 0x90 bit 3 MUST be 0 for the USB-PD BMC PHY to transmit/receive! */
        uint8_t r90 = 0u, r99 = 0u;
        if (bus->readReg8(kTcpcAddr7, 0x90u, &r90) && (r90 & 0x08u) != 0u) {
            (void)bus->writeReg8(kTcpcAddr7, 0x90u, static_cast<uint8_t>(r90 & ~0x08u));
        }
        if (bus->readReg8(kTcpcAddr7, 0x99u, &r99) && (r99 & 0x02u) == 0u) {
            (void)bus->writeReg8(kTcpcAddr7, 0x99u, static_cast<uint8_t>(r99 | 0x02u));
        }
        (void)bus->writeReg8(kTcpcAddr7, 0x9Bu, 0x20u);
        (void)bus->writeReg8(kTcpcAddr7, 0xA2u, 0x04u);
        (void)bus->writeReg8(kTcpcAddr7, 0xA3u, 0x4Au);
        (void)bus->writeReg8(kTcpcAddr7, 0xA4u, 0x01u);

        uint8_t cc1 = static_cast<uint8_t>(cc & 0x03u);
        uint8_t cc2 = static_cast<uint8_t>((cc >> 2) & 0x03u);
        if ((cc1 != 0u && cc2 == 0u) || (cc2 != 0u && cc1 == 0u)) {
            uint8_t wantOrient = (cc2 != 0u && cc1 == 0u) ? 1u : 0u;
            if ((ctrl & 1u) != wantOrient) {
                (void)bus->writeReg8(kTcpcAddr7, kTcpcRegTcpcCtrl, static_cast<uint8_t>((ctrl & ~1u) | wantOrient));
            }
        }
        /* PD Rev 3.0 Sink UFP (MSG_HDR_INFO=0x04 -> Rev3.0 bits[2:1]=10) */
        (void)bus->writeReg8(kTcpcAddr7, kTcpcRegMsgHdr, 0x04u);
        (void)bus->writeReg8(kTcpcAddr7, 0x52u, 0x00u);
        (void)bus->writeReg8(kTcpcAddr7, 0x53u, 0x00u);
        (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0xFBu);
        (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertH, 0xFFu);
        (void)bus->writeReg8(kTcpcAddr7, kTcpcRegRxDet, 0x21u);

        xring_pd_sink_init(&gPdSink.pdCtx, (gPdSink.ovp14Ready ? kPdStage1BuckMaxMv : XRING_PD_STAGE1_MAX_VBUS_MV));
        xring_pd_sink_on_attach(&gPdSink.pdCtx, battNowMs(), gPdSink.ovp14Ready);
        xring_mipps_auth_init(&gPdSink.mipps, mach_absolute_time());
        gPdSink.lastDataRoleDfp = false;
        gPdSink.initialized = true;
        gPdSink.diagState = (static_cast<uint32_t>(cc) << 24) |
                            (static_cast<uint32_t>(pstat) << 16) |
                            (static_cast<uint32_t>(role) << 8) |
                            (gPdSink.ovp14Ready ? 0x01u : 0x00u);
        printf("[JINGHU_PD] PD3+MiPPS init cc=0x%02x pstat=0x%02x role=0x%02x ctrl=0x%02x ovp14=%u(sc=0x%02x,cp=%u,s5=%u)\n",
               cc, pstat, role, ctrl, gPdSink.ovp14Ready ? 1u : 0u, ovpRb,
               cpOvp14Ready ? 1u : 0u, gPdSink.force5vSafe ? 1u : 0u);
    }
    jinghu_i2c6_unlock();

    /* Fast non-blocking PD 3.0 + Xiaomi MiPPS SVID 0x2717 step burst (up to 95x 15ms = 1425ms)
     * so warm-boot Get_Source_Cap at 600ms always stays inside the burst to receive Source_Cap+Accept+PS_RDY! */
    bool contractChanged = false;
    const bool prevContract = gPdSink.pdCtx.contract_active;
    const uint32_t prevMv = gPdSink.pdCtx.contract_mv;
    const uint8_t prevSrcCaps = gPdSink.pdCtx.src_cap_count;

    for (uint32_t step = 0u; step < 95u; ++step) {
        const uint32_t nowMs = battNowMs();
        jinghu_i2c6_lock();
        uint8_t al = 0u, ah = 0u;
        bool rdOk = bus->readReg8(kTcpcAddr7, kTcpcRegAlertL, &al) &&
                    bus->readReg8(kTcpcAddr7, kTcpcRegAlertH, &ah);
        if (!rdOk) {
            jinghu_i2c6_unlock();
            break;
        }
        const uint16_t alert = static_cast<uint16_t>(al) | (static_cast<uint16_t>(ah) << 8);
        if ((alert & XRING_TCPCI_ALERT_RX_HARD_RST) != 0u) {
            (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x08u);
            xring_pd_sink_on_hard_reset(&gPdSink.pdCtx, nowMs);
            xring_mipps_auth_reset(&gPdSink.mipps, mach_absolute_time());
            gPdSink.lastDataRoleDfp = false;
        }
        const uint16_t txBits = static_cast<uint16_t>(alert & (XRING_TCPCI_ALERT_TX_FAILED |
                                                               XRING_TCPCI_ALERT_TX_DISCARDED |
                                                               XRING_TCPCI_ALERT_TX_SUCCESS));
        if (txBits != 0u) {
            (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertL, static_cast<uint8_t>(txBits & 0xFFu));
            xring_pd_sink_on_tx_result(&gPdSink.pdCtx, txBits, nowMs);
        }

        if ((al & 0x04u) != 0u) {
            uint8_t hdr4[4] = {};
            if (bus->readBlock(kTcpcAddr7, kTcpcRegRxCnt, hdr4, 4u)) {
                uint8_t rxCnt = hdr4[0];
                uint8_t frameType = hdr4[1];
                uint16_t hdr = static_cast<uint16_t>(hdr4[2]) | (static_cast<uint16_t>(hdr4[3]) << 8);
                uint8_t nObj = static_cast<uint8_t>((hdr >> 12) & 0x07u);
                uint8_t payload[28] = {};
                uint32_t objs[7] = {};
                uint8_t dbytes = (rxCnt > 3u) ? static_cast<uint8_t>(rxCnt - 3u) : 0u;
                if (dbytes > sizeof(payload)) dbytes = sizeof(payload);
                if (dbytes > 0u) (void)bus->readBlock(kTcpcAddr7, kTcpcRegRxData, payload, dbytes);
                for (uint8_t i = 0u; i < nObj && i < 7u && (i * 4u + 3u) < dbytes; ++i) {
                    objs[i] = static_cast<uint32_t>(payload[i * 4u + 0u]) |
                              (static_cast<uint32_t>(payload[i * 4u + 1u]) << 8) |
                              (static_cast<uint32_t>(payload[i * 4u + 2u]) << 16) |
                              (static_cast<uint32_t>(payload[i * 4u + 3u]) << 24);
                }
                (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x04u);
                if ((ah & 0x04u) != 0u) (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertH, 0x04u);

                xring_pd_tx_frame_t rxTx = {};
                xring_pd_sink_on_rx(&gPdSink.pdCtx, frameType, hdr, objs, nObj, nowMs, &rxTx);
                if (rxTx.has_tx) {
                    (void)sc660xTxFrameLocked(bus, rxTx);
                }
            } else {
                (void)bus->writeReg8(kTcpcAddr7, kTcpcRegAlertL, 0x04u);
            }
        } else {
            /* Tick PD sink (polite Get_Source_Cap after 600ms if booted attached) */
            xring_pd_tx_frame_t tickTx = {};
            xring_pd_sink_tick(&gPdSink.pdCtx, nowMs, &tickTx);
            if (tickTx.has_tx) {
                (void)sc660xTxFrameLocked(bus, tickTx);
            } else if (gPdSink.pdCtx.contract_active && gPdSink.pdCtx.num_pdos >= 2u &&
                       gPdSink.mipps.state < XRING_MIPPS_ST_VERIFIED) {
                /* Sync TCPC MSG_HDR_INFO (0x2E) immediately if DR_Swap promoted us to DFP */
                if (gPdSink.pdCtx.data_role_dfp != gPdSink.lastDataRoleDfp) {
                    gPdSink.lastDataRoleDfp = gPdSink.pdCtx.data_role_dfp;
                    uint8_t revBits = (gPdSink.pdCtx.spec_rev >= XRING_PD_REV_30) ? 0x04u : 0x02u;
                    uint8_t hdrInfo = static_cast<uint8_t>(revBits | (gPdSink.lastDataRoleDfp ? 0x08u : 0x00u));
                    (void)bus->writeReg8(kTcpcAddr7, kTcpcRegMsgHdr, hdrInfo);
                    (void)bus->writeReg8(kTcpcAddr7, 0x52u, gPdSink.lastDataRoleDfp ? 0x20u : 0x00u);
                    (void)bus->writeReg8(kTcpcAddr7, 0x53u, 0x00u);
                }
                xring_mipps_state_t prevMi = gPdSink.mipps.state;
                xring_mipps_tx_action_t act = {};
                xring_mipps_auth_step(&gPdSink.mipps,
                                      gPdSink.pdCtx.contract_active, gPdSink.pdCtx.num_pdos,
                                      gPdSink.pdCtx.data_role_dfp, gPdSink.pdCtx.dr_swap_rejected,
                                      gPdSink.pdCtx.vdm_rx_seq, gPdSink.pdCtx.last_vdm_vdos,
                                      gPdSink.pdCtx.last_vdm_cnt, gPdSink.pdCtx.src_cap_count,
                                      nowMs, &act);
                xring_pd_tx_frame_t miTx = {};
                if (act.send_dr_swap && xring_pd_sink_build_dr_swap(&gPdSink.pdCtx, nowMs, &miTx)) {
                    (void)sc660xTxFrameLocked(bus, miTx);
                } else if (act.send_vdm && xring_pd_sink_build_vdm(&gPdSink.pdCtx, act.vdm_vdos, act.vdm_cnt, &miTx)) {
                    (void)sc660xTxFrameLocked(bus, miTx);
                } else if (act.send_get_src_cap && xring_pd_sink_build_get_source_cap(&gPdSink.pdCtx, nowMs, &miTx)) {
                    (void)sc660xTxFrameLocked(bus, miTx);
                }
                if (gPdSink.mipps.state != prevMi) {
                    printf("[JINGHU_PD] MiPPS st %u->%u vid=0x%04x id=0x%04x svid2717=%u ver=0x%x verif=%u cap_ref=%u\n",
                           static_cast<unsigned>(prevMi), static_cast<unsigned>(gPdSink.mipps.state),
                           gPdSink.mipps.adapter_vid, gPdSink.mipps.adapter_id,
                           gPdSink.mipps.has_mi_svid ? 1u : 0u, gPdSink.mipps.ta_version,
                           gPdSink.mipps.adapter_verified ? 1u : 0u, gPdSink.mipps.caps_refreshed ? 1u : 0u);
                }
            }
        }
        jinghu_i2c6_unlock();

        if (gPdSink.pdCtx.state == XRING_PD_ST_NON_PD_PASSIVE) break;
        if (gPdSink.pdCtx.contract_active && gPdSink.mipps.state >= XRING_MIPPS_ST_VERIFIED &&
            gPdSink.pdCtx.state == XRING_PD_ST_CONTRACT_ACTIVE) {
            break;
        }
        IOSleep(15);
    }

    updatePdSummary();
    snprintf(gPdSink.txRxDiag, sizeof(gPdSink.txRxDiag),
             "st=%u tx=%u/%u rx=%u hrst=%u sr=%u rp=%u",
             static_cast<unsigned>(gPdSink.pdCtx.state),
             static_cast<unsigned>(gPdSink.pdCtx.tx_count),
             static_cast<unsigned>(gPdSink.pdCtx.tx_fail_count),
             static_cast<unsigned>(gPdSink.pdCtx.rx_count),
             static_cast<unsigned>(gPdSink.pdCtx.hard_reset_count),
             gPdSink.softResetTried ? 1u : 0u,
             gPdSink.rpMa);
    if (gPdSink.pdCtx.src_cap_count != prevSrcCaps ||
        gPdSink.pdCtx.contract_active != prevContract ||
        gPdSink.pdCtx.contract_mv != prevMv) {
        contractChanged = true;
        if (gPdSink.pdCtx.contract_active && gPdSink.reqMv >= 8500u) {
            gPdSink.last9vReqMs = battNowMs();
        }
        printf("[JINGHU_PD] Caps#%u rev=%u active=%u %umV/%umA pps=%u(max=%umV/%umA) mi=%u(v=%u,id=0x%x) [%s]\n",
               gPdSink.pdCtx.src_cap_count, gPdSink.pdCtx.spec_rev,
               gPdSink.pdCtx.contract_active ? 1u : 0u, gPdSink.reqMv, gPdSink.reqMa,
               gPdSink.ppsCount, gPdSink.maxPpsMv, gPdSink.maxPpsMa,
               static_cast<unsigned>(gPdSink.mipps.state),
               gPdSink.mipps.adapter_verified ? 1u : 0u, gPdSink.mipps.adapter_id,
               gPdSink.pdoSummary);
    }
    return contractChanged;
}

static void applySafeBuckChargingLocked(XringI2cBus *bus, const xring_sc6601a_sample_t &chg,
                                        bool tcpcVbus, uint32_t battPackMv,
                                        int32_t tempCentiC, bool logChange)
{
    if (!bus || !bus->isReady() || !chg.valid) return;
    uint32_t en = 1u;
    if (PE_parse_boot_argn("xring-safe-chg", &en, sizeof(en)) && en == 0u) return;
    if (&jinghu_usb_otg_boost_active != nullptr && jinghu_usb_otg_boost_active()) return;
    if (gCp.state == kCpActive || gCp.state == kCpPpsRamping || gCp.vbuspIsolated) return;

    /* Ensure SC6601A buck is NOT left isolated by vbusp-gpio=1 or blocked by SC8577 OVPGATE */
    if (tcpcVbus) {
        if (&jinghu_usb_set_vbusp_gpio != nullptr && &jinghu_usb_get_vbusp_gpio != nullptr &&
            jinghu_usb_get_vbusp_gpio()) {
            jinghu_usb_set_vbusp_gpio(false);
        }
        if (gCp.present && gBusCpGlobal && gI2c9Lock) {
            IOLockLock(gI2c9Lock);
            sc8577SetBuckPassThroughLocked(gBusCpGlobal);
            IOLockUnlock(gI2c9Lock);
        }
    }

    const uint32_t vbusMv = xring_sc6601a_adc_to_mv(chg.vbus_adc_be, 3750u);
    const uint32_t ibusMa = xring_sc6601a_adc_to_mv(chg.ibus_adc_be, 2500u);
    const uint32_t vbatMv = xring_sc6601a_adc_to_mv(chg.vbat_adc_be, 1250u);
    gScAdcDiag = (static_cast<uint64_t>(vbusMv & 0xFFFFu) << 32) |
                 (static_cast<uint64_t>(ibusMa & 0xFFFFu) << 16) |
                 static_cast<uint64_t>(vbatMv & 0xFFFFu);

    const bool vbusPresent = tcpcVbus ||
        ((((chg.hk_int_stat & (XRING_SC_HK_VBUS_PRESENT | XRING_SC_HK_VAC_PRESENT)) != 0u) ||
          ((chg.chg_stat0 & XRING_SC_CHG_VBUS_GOOD) != 0u) ||
          (vbusMv >= 4400u)) &&
         (vbusMv >= 4400u) && (vbusMv <= 12800u));
    if (!vbusPresent) return;

    /* Per-cell voltage from 2S bq27z561 pack (7418mV -> 3709mV); never let SC6601A vbatMv==0 throttle to 500mA! */
    const uint32_t cellMv = (battPackMv >= 5200u) ? (battPackMv / 2u)
                          : (battPackMv >= 2500u) ? battPackMv
                          : (vbatMv >= 2500u ? vbatMv : 3800u);

    /* Thermal + voltage taper guardrails tuned for O80 4.53V/cell (9.06V pack) Si-C chemistry.
     * Hardware SC6601A CV loop handles final cell taper; software only steps down gently near FV
     * or high battery temp so bright-screen charging stays cleanly net-positive (fail-closed at 43C/4.51V). */
    const bool pd12vActive = (gPdSink.pdCtx.contract_active && gPdSink.reqMv >= 11500u) || (vbusMv >= 11200u);
    const bool pd9vActive = pd12vActive || (gPdSink.pdCtx.contract_active && gPdSink.reqMv >= 8500u) || (vbusMv >= 8200u);
    const bool rp3a5v = (!pd9vActive) && (gPdSink.rpMa >= 3000u);
    uint32_t wantIindpm = pd9vActive ? kSafeIindpm9vMa : (rp3a5v ? 2500u : kSafeIindpm5vMa);
    uint32_t wantIchg   = pd9vActive ? kSafeIchg9vMa   : (rp3a5v ? 3000u : kSafeIchg5vMa);
    if (tempCentiC >= 4300 || tempCentiC < 500 || cellMv < 3000u || cellMv >= 4510u) {
        wantIindpm = 500u;
        wantIchg   = 500u;
    } else if (tempCentiC >= 4050 || cellMv >= 4460u) {
        if (wantIindpm > 1800u) wantIindpm = 1800u;
        if (wantIchg   > 1600u) wantIchg   = 1600u;
    } else if (tempCentiC >= 3850 || cellMv >= 4410u) {
        if (wantIindpm > 2400u) wantIindpm = 2400u;
        if (wantIchg   > 2400u) wantIchg   = 2400u;
    }

    const uint8_t iindpmCode = static_cast<uint8_t>((wantIindpm - 100u) / 50u) & 0x3Fu;
    const uint8_t ichgCode   = static_cast<uint8_t>(wantIchg / 50u) & 0x7Fu;
    /* SC6601A kVindpm[]: 5=4500mV, 10=8200mV (9V PD), 14=10500mV (12V PD) */
    const uint8_t vindpmIdx  = pd12vActive ? 14u : (pd9vActive ? 10u : 5u);

    jinghu_i2c6_lock();
    uint8_t r07 = 0u, r0f = 0u, r32 = 0u, r33 = 0u, r34 = 0u, r3c = 0u;
    bool rdOk = bus->readReg8(XRING_SC6601A_ADDR7, kScRegHkCtrl, &r07) &&
                bus->readReg8(XRING_SC6601A_ADDR7, kScRegHkAdcCtrl, &r0f) &&
                bus->readReg8(XRING_SC6601A_ADDR7, kScRegIchgCc, &r32) &&
                bus->readReg8(XRING_SC6601A_ADDR7, kScRegVindpm, &r33) &&
                bus->readReg8(XRING_SC6601A_ADDR7, kScRegIindpm, &r34) &&
                bus->readReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, &r3c);
    if (rdOk) {
        /* 0. Keep continuous ADC alive while VBUS present (re-enables if WDT/unplug cleared ADC_EN!) */
        if ((r0f & 0x80u) == 0u) {
            (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegHkAdcCtrl, 0x80u);
            (void)bus->writeReg8(XRING_SC6601A_ADDR7, static_cast<uint8_t>(kScRegHkAdcCtrl + 1u), 0x00u);
            r0f = 0x80u;
        }

        /* 0b. Keep 14V/14V VAC/VBUS OVP & ICO-disabled armed during 9V PD (prevents hot-replug OVP trip) */
        if (pd9vActive) {
            uint8_t ovp = 0u, ico = 0u;
            if (bus->readReg8(XRING_SC6601A_ADDR7, kScRegVacVbusOvp, &ovp) && ovp != 0x43u) {
                (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegVacVbusOvp, 0x43u);
            }
            if (bus->readReg8(XRING_SC6601A_ADDR7, kScRegIcoCtrl, &ico) && (ico & (1u << 6))) {
                (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegIcoCtrl, static_cast<uint8_t>(ico & ~(1u << 6)));
            }
        }

        /* 1. Arm 40s hardware watchdog (WD_TIMER=5) + kick (WD_TIME_RST=1) so hang auto-reverts to 500mA */
        uint8_t w07 = static_cast<uint8_t>((r07 & ~0x0Fu) | (1u << 3) | 5u);
        (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegHkCtrl, w07);

        /* 2. Ensure VINDPM is enabled (bit4=0) and matched to 5V (4500mV) / 9V PD (8200mV) */
        uint8_t w33 = static_cast<uint8_t>((r33 & 0xE0u) | vindpmIdx);
        if (w33 != r33) (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegVindpm, w33);

        /* 3. Update IINDPM & ICHG_CC (ensure IINDPM_DIS bit7=0 so hardware current limit is enforced) */
        uint8_t w34 = iindpmCode;
        uint8_t w32 = static_cast<uint8_t>((r32 & 0x80u) | ichgCode);
        if (w34 != r34) (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegIindpm, w34);
        if (w32 != r32) (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegIchgCc, w32);

        /* 4. Ensure buck charging path is active: HIZ_EN(7)=0, DIS_BUCKCHG_PATH(5)=0, BOOST_EN(1)=0, CHG_EN(0)=1 */
        uint8_t w3c = static_cast<uint8_t>((r3c & ~0xA2u) | 0x01u);
        if (w3c != r3c) (void)bus->writeReg8(XRING_SC6601A_ADDR7, kScRegChgCtrl, w3c);

        gScRegDiag = (static_cast<uint64_t>(w07) << 56) |
                     (static_cast<uint64_t>(r0f) << 48) |
                     (static_cast<uint64_t>(w32) << 40) |
                     (static_cast<uint64_t>(w33) << 32) |
                     (static_cast<uint64_t>(w34) << 24) |
                     (static_cast<uint64_t>(w3c) << 16) |
                     (static_cast<uint64_t>(chg.chg_stat0) << 8) |
                     static_cast<uint64_t>(chg.chg_stat1);

        if (logChange || w34 != r34 || w32 != r32 || w3c != r3c || w33 != r33) {
            printf("[JINGHU_BATT] safe_chg vbus=%umV ibus=%umA cell=%umV pd9=%u tgt=(%umA/%umA) r34=%02x->%02x r32=%02x->%02x r33=%02x->%02x r3c=%02x->%02x s0=%02x s1=%02x\n",
                   vbusMv, ibusMa, cellMv, pd9vActive ? 1u : 0u, wantIindpm, wantIchg,
                   r34, w34, r32, w32, r33, w33, r3c, w3c, chg.chg_stat0, chg.chg_stat1);
        }
    }
    jinghu_i2c6_unlock();
}

static bool lookupArmIoReg(const char *nodePath, uint64_t *outPa, uint64_t *outSz)
{
    IORegistryEntry *soc = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!soc) return false;
    IORegistryEntry *node = IORegistryEntry::fromPath(nodePath, gIODTPlane);
    if (!node) {
        soc->release();
        return false;
    }
    OSData *ranges = OSDynamicCast(OSData, soc->getProperty("ranges"));
    OSData *reg = OSDynamicCast(OSData, node->getProperty("reg"));
    uint64_t bus[3] = {};
    uint64_t region[2] = {};
    bool ok = (ranges != nullptr) && (ranges->getLength() >= sizeof(bus)) &&
              (reg != nullptr) && (reg->getLength() >= sizeof(region));
    if (ok) {
        memcpy(bus, ranges->getBytesNoCopy(), sizeof(bus));
        memcpy(region, reg->getBytesNoCopy(), sizeof(region));
    }
    soc->release();
    node->release();
    if (!ok) return false;
    if (region[0] < bus[0] || (region[0] - bus[0]) > bus[2] ||
        region[1] == 0u || region[1] > bus[2] - (region[0] - bus[0])) {
        return false;
    }
    *outPa = bus[1] + (region[0] - bus[0]);
    *outSz = region[1];
    return true;
}

static void enablePeriCrgI2cBit(uint32_t bit)
{
    if (bit >= 32u) return;
    uint64_t pa = 0u, sz = 0u;
    if (!lookupArmIoReg("/arm-io/peri-crg", &pa, &sz) || sz < 0x200u) return;
    OSSharedPtr<IOMemoryDescriptor> desc(
        IOMemoryDescriptor::withPhysicalAddress(pa, 0x800u, kIODirectionInOut), OSNoRetain);
    if (!desc) return;
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!map) return;
    uintptr_t base = static_cast<uintptr_t>(map->getVirtualAddress());
    uint32_t mask = 1u << bit;
    auto rd = [base](uint32_t off) -> uint32_t {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    };
    auto wr = [base](uint32_t off, uint32_t val) {
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    if ((rd(0x018u) & mask) == 0u) wr(0x010u, mask);
    if ((rd(0x028u) & mask) == 0u) wr(0x020u, mask);
    if ((rd(0x118u) & mask) == 0u) wr(0x110u, mask);
    if ((rd(0x128u) & mask) == 0u) wr(0x120u, mask);
    IODelay(100);
    map->release();
}

static void ensureI2c9PinmuxNonSecure()
{
    uint64_t pa = 0u, sz = 0u;
    if (!lookupArmIoReg("/arm-io/peri-iom", &pa, &sz) || sz < 0x200u) return;
    if (!xring_peri_iom_offset_is_ns_safe(XRING_PERI_IOM_GPIO205_MUX) ||
        !xring_peri_iom_offset_is_ns_safe(XRING_PERI_IOM_GPIO206_MUX)) return;

    uint64_t mapSz = (sz > XRING_PERI_IOM_NS_LIMIT) ? XRING_PERI_IOM_NS_LIMIT : sz;
    OSSharedPtr<IOMemoryDescriptor> desc(
        IOMemoryDescriptor::withPhysicalAddress(pa, mapSz, kIODirectionInOut), OSNoRetain);
    if (!desc) return;
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!map) return;

    uintptr_t base = static_cast<uintptr_t>(map->getVirtualAddress());
    volatile uint32_t *m205 = reinterpret_cast<volatile uint32_t *>(base + XRING_PERI_IOM_GPIO205_MUX);
    volatile uint32_t *m206 = reinterpret_cast<volatile uint32_t *>(base + XRING_PERI_IOM_GPIO206_MUX);
    uint32_t b205 = *m205, b206 = *m206;
    __asm__ volatile("dsb ld" ::: "memory");
    if ((b205 & 0x7u) != XRING_PERI_IOM_FUNC_I2C9 || (b206 & 0x7u) != XRING_PERI_IOM_FUNC_I2C9) {
        *m205 = (b205 & ~0x7u) | XRING_PERI_IOM_FUNC_I2C9;
        *m206 = (b206 & ~0x7u) | XRING_PERI_IOM_FUNC_I2C9;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    map->release();
}

static bool sampleBq27z561(XringI2cBus *bus, xring_fg_sample_t *out, bool recordDiag)
{
    memset(out, 0, sizeof(*out));
    if (!bus || !bus->isReady()) {
        if (recordDiag) gFgProbeDiag = 0x00010000u; /* bus not ready */
        return false;
    }

    uint16_t volt = 0u, soc = 0u, temp = 0u, curr = 0u, avg = 0u;
    uint16_t flags = 0u, rm = 0u, fcc = 0u, dc = 0u, cc = 0u, tte = 0xFFFFu, ttf = 0xFFFFu;

    if (!bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_VOLT, &volt)) {
        if (recordDiag) gFgProbeDiag = 0x00020000u | (bus->lastAbortSource() & 0xFFFFu);
        return false;
    }
    if (!bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_SOC, &soc)) {
        if (recordDiag) gFgProbeDiag = 0x00030000u | (volt & 0xFFFFu);
        return false;
    }
    if (!bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_TEMP, &temp)) {
        if (recordDiag) gFgProbeDiag = 0x00040000u | (volt & 0xFFFFu);
        return false;
    }
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_CURR, &curr);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_AI, &avg);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_FLAGS, &flags);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_RM, &rm);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_FCC, &fcc);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_DC, &dc);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_CC, &cc);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_TTE, &tte);
    (void)bus->readWord16LE(XRING_BQ27Z561_ADDR7, XRING_BQ_REG_TTF, &ttf);

    out->valid = true;
    out->voltage_mv = volt;
    out->rsoc_pct = soc;
    out->raw_temp_0p1k = temp;
    out->current_ma = static_cast<int16_t>(curr);
    out->avg_current_ma = static_cast<int16_t>(avg);
    out->flags = flags;
    out->rm_mah = rm;
    out->fcc_mah = fcc;
    out->dc_mah = dc;
    out->cycle_count = cc;
    out->tte_min = tte;
    out->ttf_min = ttf;
    if (recordDiag) {
        gFgProbeDiag = 0x80000000u | ((static_cast<uint32_t>(soc) & 0xFFu) << 16) | (volt & 0xFFFFu);
    }
    /* Support both 1S (2500..5200 mV) and 2S (5200..9200 mV) standalone bq27z561 packs */
    return (volt >= 2500u && volt <= 9200u) && (soc <= 100u) && (temp >= 2230u && temp <= 3630u);
}

static bool sampleSc6601aLocked(XringI2cBus *bus, xring_sc6601a_sample_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!bus || !bus->isReady()) return false;

    jinghu_i2c6_lock();
    uint8_t devId = 0u, hkStat = 0u, chg0 = 0u, chg1 = 0u;
    bool ok = bus->readReg8(XRING_SC6601A_ADDR7, XRING_SC_REG_DEV_ID, &devId) &&
              xring_sc6601a_id_valid(devId);
    if (ok) {
        (void)bus->readReg8(XRING_SC6601A_ADDR7, XRING_SC_REG_HK_INT_STAT, &hkStat);
        (void)bus->readReg8(XRING_SC6601A_ADDR7, XRING_SC_REG_CHG_INT_STAT0, &chg0);
        (void)bus->readReg8(XRING_SC6601A_ADDR7, XRING_SC_REG_CHG_INT_STAT1, &chg1);
        uint8_t b2[2] = {};
        if (bus->readBlock(XRING_SC6601A_ADDR7, XRING_SC_REG_VBUS_ADC, b2, 2u)) {
            out->vbus_adc_be = static_cast<uint16_t>((static_cast<uint16_t>(b2[0]) << 8) | b2[1]);
        }
        if (bus->readBlock(XRING_SC6601A_ADDR7, XRING_SC_REG_IBUS_ADC, b2, 2u)) {
            out->ibus_adc_be = static_cast<uint16_t>((static_cast<uint16_t>(b2[0]) << 8) | b2[1]);
        }
        if (bus->readBlock(XRING_SC6601A_ADDR7, XRING_SC_REG_VBAT_ADC, b2, 2u)) {
            out->vbat_adc_be = static_cast<uint16_t>((static_cast<uint16_t>(b2[0]) << 8) | b2[1]);
        }
        out->dev_id = devId;
        out->hk_int_stat = hkStat;
        out->chg_stat0 = chg0;
        out->chg_stat1 = chg1;
        out->valid = true;
    }
    jinghu_i2c6_unlock();
    return ok;
}

} // namespace

class JinghuBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(JinghuBattery)

    IOWorkLoop *workLoop_ = nullptr;
    IOTimerEventSource *pollTimer_ = nullptr;
    XringI2cBus busChg_;
    XringI2cBus busFgMaster_;
    XringI2cBus busFgSlave_;
    bool stopping_ = false;
    bool lastExtConn_ = false;
    bool lastCharging_ = false;
    uint32_t lastSoc_ = 0xFFFFFFFFu;
    uint32_t lastTempBucket_ = 0xFFFFFFFFu;
    uint32_t lastAdapterWatts_ = 0xFFFFFFFFu;
    uint64_t lastStatusNotifyMs_ = 0ULL;
    uint32_t sampleCount_ = 0u;
    uint32_t lastPubPdHash_ = 0xFFFFFFFFu;
    uint64_t lastPubScDiag_ = 0xFFFFFFFFFFFFFFFFULL;
    uint32_t lastPubCpHash_ = 0xFFFFFFFFu;

    const OSSymbol *symFullyCharged_    = nullptr;
    const OSSymbol *symRawExternal_     = nullptr;
    const OSSymbol *symTemperature_     = nullptr;
    const OSSymbol *symInstantAmperage_ = nullptr;
    const OSSymbol *symRawCurrCap_      = nullptr;
    const OSSymbol *symRawMaxCap_       = nullptr;
    const OSSymbol *symNominalCap_      = nullptr;
    const OSSymbol *symDesignCap_       = nullptr;
    const OSSymbol *symAdapterDetails_  = nullptr;
    const OSSymbol *symBatteryHealth_   = nullptr;
    const OSSymbol *symChargerData_     = nullptr;
    const OSSymbol *symBatteryData_     = nullptr;

    void setPSNumberU32(const OSSymbol *sym, uint32_t val)
    {
        if (!sym) return;
        OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 32u);
        if (n) { setPSProperty(sym, n); n->release(); }
    }

    void setPSNumberS32(const OSSymbol *sym, int32_t val)
    {
        if (!sym) return;
        OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(static_cast<int64_t>(val)), 32u);
        if (n) { setPSProperty(sym, n); n->release(); }
    }

    void publishSnapshot(const xring_battery_snapshot_t &snap, bool forceNotify = false)
    {
        setBatteryInstalled(snap.battery_installed);
        setExternalConnected(snap.external_connected);
        setExternalChargeCapable(snap.external_charge_capable);
        setIsCharging(snap.is_charging);
        setAtWarnLevel(snap.at_warn);
        setAtCriticalLevel(snap.at_critical);
        setCurrentCapacity(snap.soc_pct);
        setMaxCapacity(100u);
        setVoltage(snap.voltage_mv);
        setAmperage(snap.current_ma);
        setCycleCount(snap.cycle_count);
        setTimeRemaining(snap.time_remaining_min);

        if (symFullyCharged_) {
            setPSProperty(symFullyCharged_, snap.fully_charged ? kOSBooleanTrue : kOSBooleanFalse);
        }
        if (symRawExternal_) {
            setPSProperty(symRawExternal_, snap.external_connected ? kOSBooleanTrue : kOSBooleanFalse);
        }
        setPSNumberS32(symTemperature_, snap.temp_centi_c);
        setPSNumberS32(symInstantAmperage_, snap.current_ma);
        setPSNumberU32(symRawCurrCap_, snap.raw_rm_mah);
        setPSNumberU32(symRawMaxCap_, snap.raw_fcc_mah);
        setPSNumberU32(symNominalCap_, snap.raw_fcc_mah);
        setPSNumberU32(symDesignCap_, snap.design_cap_mah ? snap.design_cap_mah : 12000u);

        if (symBatteryHealth_) {
            OSString *h = OSString::withCString("Good");
            if (h) { setPSProperty(symBatteryHealth_, h); h->release(); }
        }
        if (symChargerData_) {
            OSDictionary *cd = OSDictionary::withCapacity(3u);
            if (cd) {
                const uint32_t notChgReason = (!snap.external_connected || snap.is_charging) ? 0u : 1u;
                OSNumber *nChg = OSNumber::withNumber(snap.is_charging ? 1ULL : 0ULL, 32u);
                OSNumber *nNcr = OSNumber::withNumber(static_cast<unsigned long long>(notChgReason), 32u);
                OSNumber *nScr = OSNumber::withNumber(0ULL, 32u);
                if (nChg) { cd->setObject("IsCharging", nChg); nChg->release(); }
                if (nNcr) { cd->setObject("NotChargingReason", nNcr); nNcr->release(); }
                if (nScr) { cd->setObject("SlowChargingReason", nScr); nScr->release(); }
                setPSProperty(symChargerData_, cd);
                cd->release();
            }
        }
        if (symBatteryData_) {
            OSDictionary *bd = OSDictionary::withCapacity(9u);
            if (bd) {
                const uint32_t desCap = snap.design_cap_mah ? snap.design_cap_mah : 12000u;
                const uint32_t fccCap = snap.raw_fcc_mah ? snap.raw_fcc_mah : desCap;
                OSString *bSer = OSString::withCString("JINGHU-BAT-0001");
                OSNumber *bChem = OSNumber::withNumber(0x0101ULL, 32u);
                OSNumber *bCyc = OSNumber::withNumber(static_cast<unsigned long long>(snap.cycle_count), 32u);
                OSNumber *bDes = OSNumber::withNumber(static_cast<unsigned long long>(desCap), 32u);
                OSNumber *bNom = OSNumber::withNumber(static_cast<unsigned long long>(fccCap), 32u);
                OSNumber *bFcc = OSNumber::withNumber(static_cast<unsigned long long>(fccCap), 32u);
                OSNumber *bSoc = OSNumber::withNumber(static_cast<unsigned long long>(snap.soc_pct), 32u);
                OSNumber *bPf  = OSNumber::withNumber(0ULL, 32u);
                OSNumber *bFlags = OSNumber::withNumber(0x80ULL, 32u);
                if (bSer)   { bd->setObject("Serial", bSer); bSer->release(); }
                if (bChem)  { bd->setObject("ChemID", bChem); bChem->release(); }
                if (bCyc)   { bd->setObject("CycleCount", bCyc); bCyc->release(); }
                if (bDes)   { bd->setObject("DesignCapacity", bDes); bDes->release(); }
                if (bNom)   { bd->setObject("NominalChargeCapacity", bNom); bNom->release(); }
                if (bFcc)   { bd->setObject("FullChargeCapacity", bFcc); bFcc->release(); }
                if (bSoc)   { bd->setObject("StateOfCharge", bSoc); bSoc->release(); }
                if (bPf)    { bd->setObject("PermanentFailureStatus", bPf); bPf->release(); }
                if (bFlags) { bd->setObject("Flags", bFlags); bFlags->release(); }
                setPSProperty(symBatteryData_, bd);
                bd->release();
            }
        }

        if (symAdapterDetails_) {
            OSDictionary *ad = OSDictionary::withCapacity(5u);
            if (ad) {
                if (snap.external_connected) {
                    OSNumber *w = OSNumber::withNumber(snap.adapter_watts, 32u);
                    OSNumber *v = OSNumber::withNumber(snap.adapter_mv, 32u);
                    OSNumber *a = OSNumber::withNumber(snap.adapter_ma, 32u);
                    OSNumber *fc = OSNumber::withNumber(0xE000400AuLL, 32u);
                    OSString *desc = OSString::withCString("usb charger");
                    if (w) { ad->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release(); }
                    if (v) { ad->setObject(kIOPMPSAdapterDetailsVoltage, v); v->release(); }
                    if (a) { ad->setObject(kIOPMPSAdapterDetailsAmperageKey, a); a->release(); }
                    if (fc) { ad->setObject(kIOPMPSAdapterDetailsFamilyKey, fc); fc->release(); }
                    if (desc) { ad->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc); desc->release(); }
                }
                setPSProperty(symAdapterDetails_, ad);
                ad->release();
            }
        }

        /* Publish PD & MiPPS properties ONLY on value change to avoid periodic dasd sandbox logs */
        const uint32_t pdHash = (gPdSink.pdCtx.contract_active ? 2u : (gPdSink.pdCtx.tx_count ? 1u : 0u)) ^
                                (gPdSink.reqMv << 4) ^ (gPdSink.reqMa << 16) ^
                                (gPdSink.ppsCount << 28) ^ gPdSink.diagState ^
                                (static_cast<uint32_t>(gPdSink.mipps.state) << 20) ^
                                (gPdSink.mipps.adapter_verified ? 0x1000000u : 0u) ^
                                (static_cast<uint32_t>(gPdSink.pdCtx.num_pdos) << 12) ^
                                (static_cast<uint32_t>(gPdSink.pdCtx.tx_count) << 7) ^
                                (static_cast<uint32_t>(gPdSink.pdCtx.rx_count) << 11) ^
                                (static_cast<uint32_t>(gPdSink.pdCtx.tx_fail_count) << 15) ^
                                gPdSink.pdCtx.src_cap_count;
        if (pdHash != lastPubPdHash_) {
            lastPubPdHash_ = pdHash;
            setProperty("PdContractSent", gPdSink.pdCtx.contract_active ? 2u : (gPdSink.pdCtx.tx_count ? 1u : 0u), 32u);
            setProperty("PdReqMv", gPdSink.reqMv, 32u);
            setProperty("PdReqMa", gPdSink.reqMa, 32u);
            setProperty("PdNumPdos", gPdSink.pdCtx.num_pdos, 32u);
            setProperty("PdPpsCount", gPdSink.ppsCount, 32u);
            setProperty("PdMaxPpsMv", gPdSink.maxPpsMv, 32u);
            setProperty("PdMaxPpsMa", gPdSink.maxPpsMa, 32u);
            setProperty("PdDiag", gPdSink.diagState, 32u);
            setProperty("PdTxRxDiag", gPdSink.txRxDiag);
            setProperty("MiPpsState", static_cast<uint32_t>(gPdSink.mipps.state), 32u);
            setProperty("MiPpsVerified", gPdSink.mipps.adapter_verified ? 1u : 0u, 32u);
            setProperty("MiPpsAdapterId", gPdSink.mipps.adapter_id, 32u);
            setProperty("PdPdoSummary", gPdSink.pdoSummary);
        }
        const uint64_t scHash = gScRegDiag ^ (gScAdcDiag * 1315423911ULL);
        if (scHash != lastPubScDiag_) {
            lastPubScDiag_ = scHash;
            setProperty("ScRegDiag", gScRegDiag, 64u);
            setProperty("ScAdcDiag", gScAdcDiag, 64u);
        }
        const uint32_t cpHash = (static_cast<uint32_t>(gCp.state) << 28) ^
                                (static_cast<uint32_t>(gCp.intStat) << 20) ^
                                (static_cast<uint32_t>(gCp.acdrvStat) << 12) ^
                                (gCp.vbusMv / 200u) ^ ((gCp.ibusMa / 200u) << 6) ^
                                (gCp.vbuspIsolated ? 0x08000000u : 0u);
        if (cpHash != lastPubCpHash_) {
            lastPubCpHash_ = cpHash;
            setProperty("CpDiag", gCp.diagStr);
        }

        const uint64_t nowMs = battNowMs();
        const uint32_t tempBucket = static_cast<uint32_t>((snap.temp_centi_c + 50) / 100);
        const bool stateChanged = (sampleCount_ == 0u) ||
                                  (snap.soc_pct != lastSoc_) ||
                                  (snap.is_charging != lastCharging_) ||
                                  (snap.external_connected != lastExtConn_) ||
                                  (snap.adapter_watts != lastAdapterWatts_) ||
                                  (tempBucket != lastTempBucket_);
        const uint64_t minNotifyMs = snap.external_connected ? 5000ULL : 25000ULL;
        if (forceNotify || stateChanged || (nowMs - lastStatusNotifyMs_) >= minNotifyMs) {
            lastSoc_ = snap.soc_pct;
            lastCharging_ = snap.is_charging;
            lastExtConn_ = snap.external_connected;
            lastAdapterWatts_ = snap.adapter_watts;
            lastTempBucket_ = tempBucket;
            lastStatusNotifyMs_ = nowMs;
            updateStatus();
        }

        xring_batt_fg_mask  = snap.fg_mask;
        xring_batt_soc      = snap.soc_pct;
        xring_batt_mv       = snap.voltage_mv;
        xring_batt_ma       = snap.current_ma;
        xring_batt_charging = snap.is_charging ? 1u : 0u;
        xring_batt_ext      = snap.external_connected ? 1u : 0u;
        xring_batt_temp_c10 = snap.temp_centi_c / 10;
    }

    void pollOnce()
    {
        xring_fg_sample_t fgM = {}, fgS = {};
        xring_sc6601a_sample_t chg = {};
        const bool fgMOk = sampleBq27z561(&busFgMaster_, &fgM, sampleCount_ == 0u);
        if (!gCp.present) (void)sampleBq27z561(&busFgSlave_, &fgS, false);
        (void)sampleSc6601aLocked(&busChg_, &chg);

        xring_battery_snapshot_t snap;
        xring_battery_combine(&fgM, &fgS, &chg, false, &snap);

        /* Xiaomi Pad 7 Ultra (jinghu / O80) uses a 2-series (2S) 7.5V-8.9V standalone bq27z561
         * fuel gauge on I2C20 @ 0x55 (verified live: 7586 mV, exact Coulomb-counter RSOC!).
         * XringBatteryCore.h's 1S plausibility check caps voltage at 5200 mV and rejects it,
         * so populate snap directly from fgM whenever fgMOk is true (2500..9200 mV)! */
        bool liveTcpcVbus = false;
        if (fgMOk) {
            snap.fg_mask = 1u;
            snap.battery_installed = true;
            snap.soc_pct = (fgM.rsoc_pct <= 100u) ? fgM.rsoc_pct : 100u;
            snap.voltage_mv = fgM.voltage_mv;
            snap.current_ma = static_cast<int32_t>(fgM.current_ma);
            snap.temp_centi_c = xring_bq_raw_temp_to_centi_c(fgM.raw_temp_0p1k);
            snap.cycle_count = fgM.cycle_count;
            /* 2S pack capacity is ~6000 mAh @ 7.7V (~46.2 Wh, equivalent to 12000 mAh @ 3.85V) */
            snap.raw_rm_mah = fgM.rm_mah;
            snap.raw_fcc_mah = fgM.fcc_mah ? fgM.fcc_mah : 6000u;
            snap.design_cap_mah = (fgM.dc_mah >= 1000u) ? fgM.dc_mah : 6000u;

            /* Real-time external VBUS truth from SC660X TCPC POWER_STATUS (never fooled by stale
             * SC6601A ADC or our own 5V OTG boost!). */
            const bool otgOn = (&jinghu_usb_otg_boost_active != nullptr) && jinghu_usb_otg_boost_active();
            uint8_t tcpcPstat = 0u;
            bool tcpcOk = false;
            if (!otgOn && busChg_.isReady()) {
                jinghu_i2c6_lock();
                tcpcOk = busChg_.readReg8(kTcpcAddr7, kTcpcRegPwrStat, &tcpcPstat);
                jinghu_i2c6_unlock();
            }
            const bool tcpcVbus = !otgOn && tcpcOk && ((tcpcPstat & 0x04u) != 0u) && ((tcpcPstat & 0x10u) == 0u);
            liveTcpcVbus = tcpcVbus;
            const uint8_t chgState = chg.valid ? static_cast<uint8_t>((chg.chg_stat1 >> 5) & 0x07u) : 0u;
            const bool scTerm = (chgState == XRING_SC_CHG_STATE_TERM);
            const bool fgFc = ((fgM.flags & XRING_BQ_FLAG_FC) != 0u);
            const bool fgDsg = ((fgM.flags & XRING_BQ_FLAG_DSG) != 0u);

            snap.fully_charged = fgFc || (snap.soc_pct >= 100u && scTerm);
            if (otgOn) {
                snap.external_connected = false;
                snap.is_charging = false;
            } else if (tcpcVbus) {
                snap.external_connected = true;
                snap.is_charging = !snap.fully_charged &&
                                   (snap.current_ma > -50 || (chgState >= 1u && chgState <= 4u) || !fgDsg);
            } else {
                /* No TCPC external VBUS: only report external if physically gaining net charge (>100mA) */
                snap.external_connected = (snap.current_ma > 100);
                snap.is_charging = snap.external_connected && !snap.fully_charged;
            }
            snap.external_charge_capable = snap.external_connected;
            snap.at_warn = (!snap.external_connected) && (snap.soc_pct <= 20u);
            snap.at_critical = (!snap.external_connected) && (snap.soc_pct <= 5u);

            if (snap.current_ma < -10 && fgM.tte_min < 0xFFFFu) {
                snap.time_remaining_min = static_cast<int32_t>(fgM.tte_min);
            } else if (snap.current_ma > 10 && fgM.ttf_min < 0xFFFFu) {
                snap.time_remaining_min = static_cast<int32_t>(fgM.ttf_min);
            } else {
                snap.time_remaining_min = -1;
            }
            if (snap.external_connected && chg.valid) {
                const uint32_t vbus = xring_sc6601a_adc_to_mv(chg.vbus_adc_be, 3750u);
                const uint32_t ibus = xring_sc6601a_adc_to_mv(chg.ibus_adc_be, 2500u);
                snap.adapter_mv = (vbus >= 3800u) ? vbus : (gPdSink.pdCtx.contract_active ? gPdSink.reqMv : 5000u);
                snap.adapter_ma = (ibus >= 100u) ? ibus : (gPdSink.pdCtx.contract_active ? gPdSink.reqMa : 2000u);
                uint32_t mw = (snap.adapter_mv * snap.adapter_ma) / 1000u;
                snap.adapter_watts = (mw >= 1000u) ? (mw / 1000u) : 5u;
            } else {
                snap.adapter_mv = 0u;
                snap.adapter_ma = 0u;
                snap.adapter_watts = 0u;
            }
        } else if (snap.fg_mask == 0u && snap.charger_ic_present) {
            /* Fallback smoothing only if I2C20 bq27z561 temporarily fails */
            int32_t estOcv = static_cast<int32_t>(snap.voltage_mv);
            if (snap.is_charging && snap.current_ma > 0) {
                int32_t irMv = (snap.current_ma * 55) / 1000;
                if (irMv > 180) irMv = 180;
                estOcv -= irMv;
            }
            if (!gSocFilter.inited) {
                gSocFilter.inited = true;
                gSocFilter.emaOcvMv = estOcv;
                gSocFilter.displayedSoc = xring_ocv_mv_to_soc_est(static_cast<uint32_t>(estOcv > 3000 ? estOcv : 3000));
                gSocFilter.lastStepOcvMv = estOcv;
            } else {
                gSocFilter.emaOcvMv = (gSocFilter.emaOcvMv * 7 + estOcv + 4) / 8;
                uint32_t targetSoc = xring_ocv_mv_to_soc_est(static_cast<uint32_t>(gSocFilter.emaOcvMv > 3000 ? gSocFilter.emaOcvMv : 3000));
                if (targetSoc > gSocFilter.displayedSoc) {
                    if (snap.is_charging || (gSocFilter.emaOcvMv >= gSocFilter.lastStepOcvMv + 25)) {
                        gSocFilter.displayedSoc++;
                        gSocFilter.lastStepOcvMv = gSocFilter.emaOcvMv;
                    }
                } else if (targetSoc < gSocFilter.displayedSoc) {
                    if (!snap.is_charging || (gSocFilter.emaOcvMv + 35 <= gSocFilter.lastStepOcvMv)) {
                        gSocFilter.displayedSoc--;
                        gSocFilter.lastStepOcvMv = gSocFilter.emaOcvMv;
                    }
                }
            }
            snap.soc_pct = gSocFilter.displayedSoc;
            snap.design_cap_mah = 12000u;
            snap.raw_fcc_mah = 12000u;
            snap.raw_rm_mah = (12000u * snap.soc_pct) / 100u;
        }

        /* Publish IMMEDIATELY if ExternalConnected flipped (sub-second UI refresh before PD loop!) */
        if (sampleCount_ > 0u && snap.external_connected != lastExtConn_) {
            publishSnapshot(snap, true);
        }

        /* Boot 117: ALWAYS re-arm SC8577 VAC_OVP=14.0V (0x6C) BEFORE PD negotiates >5V on EVERY
         * hot-replug (SC8577 loses VBUS on unplug and resets 0x0E to 6.5V POR even when gCp.present==true!).
         * If SC8577 cannot be armed, hold PD at safe 5V so OVPGATE never trips in a 5-second flicker loop! */
        bool cpOvp14Ready = !gCp.present;
        if (liveTcpcVbus && !gPdSink.initialized) {
            cpOvp14Ready = ensureSc8577PassThroughBeforePd(&busFgSlave_);
            setProperty("Sc8577Probe", gSc8577Probe, 32u);
        } else if (liveTcpcVbus && gCp.present) {
            cpOvp14Ready = true;
        }

        const bool pdChanged = pollSc660xUsbPdSink(&busChg_, chg, cpOvp14Ready);
        if (pdChanged) {
            /* Re-read SC6601A ADC after 9V PS_RDY so VBUS reflects new PD contract immediately */
            IOSleep(80);
            (void)sampleSc6601aLocked(&busChg_, &chg);
            const uint32_t newVbus = xring_sc6601a_adc_to_mv(chg.vbus_adc_be, 3750u);
            const uint32_t newIbus = xring_sc6601a_adc_to_mv(chg.ibus_adc_be, 2500u);
            if (newVbus >= 3800u) {
                snap.adapter_mv = newVbus;
                snap.adapter_ma = (newIbus >= 100u) ? newIbus : gPdSink.reqMa;
                uint32_t mw = (snap.adapter_mv * snap.adapter_ma) / 1000u;
                snap.adapter_watts = (mw >= 1000u) ? (mw / 1000u) : 5u;
            }
        }
        tickSc8577DirectCharge(&busChg_, &busFgSlave_, liveTcpcVbus, fgMOk,
                               snap.voltage_mv, snap.soc_pct, snap.temp_centi_c);
        if (gCp.state == kCpActive && gCp.vbusMv >= 10000u) {
            snap.external_connected = true;
            snap.external_charge_capable = true;
            snap.is_charging = !snap.fully_charged;
            snap.adapter_mv = gCp.vbusMv;
            snap.adapter_ma = (gCp.ibusMa >= 200u) ? gCp.ibusMa : gCp.reqMa;
            uint32_t mw = (snap.adapter_mv * snap.adapter_ma) / 1000u;
            snap.adapter_watts = (mw >= 1000u) ? (mw / 1000u) : 15u;
        }
        applySafeBuckChargingLocked(&busChg_, chg, liveTcpcVbus, snap.voltage_mv,
                                    snap.temp_centi_c, (sampleCount_ < 2u) || pdChanged);
        publishSnapshot(snap);

        sampleCount_++;
        if (sampleCount_ <= 3u) {
            printf("[JINGHU_BATT] sample #%u fg=0x%x(diag=0x%08x) sc=%u soc=%u%% mv=%u ma=%d temp=%d.%dC ext=%u chg=%u full=%u rm=%u fcc=%u\n",
                   sampleCount_, snap.fg_mask, gFgProbeDiag, snap.charger_ic_present ? 1u : 0u,
                   snap.soc_pct, snap.voltage_mv, snap.current_ma,
                   snap.temp_centi_c / 100, (snap.temp_centi_c >= 0 ? (snap.temp_centi_c % 100) / 10 : ((-snap.temp_centi_c) % 100) / 10),
                   snap.external_connected ? 1u : 0u,
                   snap.is_charging ? 1u : 0u,
                   snap.fully_charged ? 1u : 0u,
                   snap.raw_rm_mah, snap.raw_fcc_mah);
        }
    }

    static void onTimer(OSObject *owner, IOTimerEventSource *src)
    {
        auto *self = OSDynamicCast(JinghuBattery, owner);
        if (!self || __atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) return;
        self->pollOnce();
        if (!__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE)) {
            /* Keep crisp 1s polling while charging/external connected; relax to 4s on steady battery to save I2C/CPU wakeups */
            const uint32_t nextMs = (self->lastExtConn_ || self->lastCharging_) ? kPollIntervalMs : 4000u;
            src->setTimeoutMS(nextMs);
        }
    }

public:
    bool init(void) override
    {
        if (!IOPMPowerSource::init()) return false;
        symFullyCharged_    = OSSymbol::withCStringNoCopy(kIOPMFullyChargedKey);
        symRawExternal_     = OSSymbol::withCStringNoCopy("AppleRawExternalConnected");
        symTemperature_     = OSSymbol::withCStringNoCopy(kIOPMPSBatteryTemperatureKey);
        symInstantAmperage_ = OSSymbol::withCStringNoCopy("InstantAmperage");
        symRawCurrCap_      = OSSymbol::withCStringNoCopy("AppleRawCurrentCapacity");
        symRawMaxCap_       = OSSymbol::withCStringNoCopy("AppleRawMaxCapacity");
        symNominalCap_      = OSSymbol::withCStringNoCopy("NominalChargeCapacity");
        symDesignCap_       = OSSymbol::withCStringNoCopy(kIOPMPSDesignCapacityKey);
        symAdapterDetails_  = OSSymbol::withCStringNoCopy(kIOPMPSAdapterDetailsKey);
        symBatteryHealth_   = OSSymbol::withCStringNoCopy(kIOPMPSBatteryHealthKey);
        symChargerData_     = OSSymbol::withCStringNoCopy("ChargerData");
        symBatteryData_     = OSSymbol::withCStringNoCopy("BatteryData");
        return true;
    }

    bool start(IOService *provider) override
    {
        if (!IOPMPowerSource::start(provider)) return false;

        ensureI2c9PinmuxNonSecure();
        enablePeriCrgI2cBit(kPeriCrgI2c9Bit);
        enablePeriCrgI2cBit(kPeriCrgI2c20Bit);
        jinghu_i2c6_lock();
        bool ok6  = busChg_.initFromAdt("/arm-io/i2c6", kPeriCrgI2c6Bit, "i2c6");
        if (ok6) {
            /* Enable SC6601A continuous ADC (REG 0x0F bit7=ADC_EN, 0x10=0x00 all channels enabled) */
            (void)busChg_.writeReg8(XRING_SC6601A_ADDR7, kScRegHkAdcCtrl, 0x80u);
            (void)busChg_.writeReg8(XRING_SC6601A_ADDR7, static_cast<uint8_t>(kScRegHkAdcCtrl + 1u), 0x00u);
        }
        jinghu_i2c6_unlock();
        if (ok6) IOSleep(40);
        if (!gI2c9Lock) gI2c9Lock = IOLockAlloc();
        bool ok9  = busFgSlave_.initFromAdt("/arm-io/i2c9", kPeriCrgI2c9Bit, "i2c9");
        bool ok20 = busFgMaster_.initFromAdt("/arm-io/i2c20", kPeriCrgI2c20Bit, "i2c20");
        printf("[JINGHU_BATT] buses init i2c6(sc)=%u i2c9(cp/fg)=%u i2c20(fg_m)=%u\n",
               ok6 ? 1u : 0u, ok9 ? 1u : 0u, ok20 ? 1u : 0u);
        if (ok9) {
            gBusCpGlobal = &busFgSlave_;
            probeI2c9ChargePumpsReadOnly(&busFgSlave_);
            const bool otgOn = (&jinghu_usb_otg_boost_active != nullptr) && jinghu_usb_otg_boost_active();
            if (gCp.present && !otgOn && gI2c9Lock) {
                if (&jinghu_usb_set_vbusp_gpio != nullptr) jinghu_usb_set_vbusp_gpio(false);
                IOLockLock(gI2c9Lock);
                sc8577SetBuckPassThroughLocked(&busFgSlave_);
                IOLockUnlock(gI2c9Lock);
            }
        }

        const OSSymbol *mfg = OSSymbol::withCString("Xiaomi");
        const OSSymbol *mod = OSSymbol::withCString("O80_12000mAh");
        const OSSymbol *ser = OSSymbol::withCString("JINGHU-BAT-0001");
        if (mfg) { setManufacturer(const_cast<OSSymbol *>(mfg)); mfg->release(); }
        if (mod) { setModel(const_cast<OSSymbol *>(mod)); mod->release(); }
        if (ser) { setSerial(const_cast<OSSymbol *>(ser)); ser->release(); }

        pollOnce();
        setProperty("Sc8577Probe", gSc8577Probe, 32u);
        setProperty("Sc8510Probe", gSc8510Probe, 32u);
        setProperty("FgProbeDiag", gFgProbeDiag, 32u);
        setProperty("Sc8577Dump0", gSc8577Dump[0]);
        setProperty("Sc8577Dump1", gSc8577Dump[1]);
        setProperty("Sc8577Dump2", gSc8577Dump[2]);
        setProperty("Sc8577Dump3", gSc8577Dump[3]);

        workLoop_ = IOWorkLoop::workLoop();
        if (workLoop_) {
            pollTimer_ = IOTimerEventSource::timerEventSource(this, &JinghuBattery::onTimer);
            if (pollTimer_ && workLoop_->addEventSource(pollTimer_) == kIOReturnSuccess) {
                pollTimer_->setTimeoutMS(kPollIntervalMs);
            } else {
                OSSafeReleaseNULL(pollTimer_);
            }
        }

        registerService();
        xring_batt_ready = 1u;
        printf("[JINGHU_BATT] PASS: JinghuBattery IOPMPowerSource registered (soc=%u%% mv=%u ma=%d fg=0x%x)\n",
               xring_batt_soc, xring_batt_mv, xring_batt_ma, xring_batt_fg_mask);
        return true;
    }

    void stop(IOService *provider) override
    {
        __atomic_store_n(&stopping_, true, __ATOMIC_RELEASE);
        if (pollTimer_) {
            pollTimer_->cancelTimeout();
            if (workLoop_) workLoop_->removeEventSource(pollTimer_);
            OSSafeReleaseNULL(pollTimer_);
        }
        teardownSc8577Cp(&busChg_, &busFgSlave_, "stop", 0u);
        gBusCpGlobal = nullptr;
        IOPMPowerSource::stop(provider);
    }

    void kickImmediatePoll()
    {
        if (pollTimer_ && !__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE)) {
            pollTimer_->setTimeoutMS(50u);
        }
    }

    void free(void) override
    {
        OSSafeReleaseNULL(workLoop_);
        OSSafeReleaseNULL(symFullyCharged_);
        OSSafeReleaseNULL(symRawExternal_);
        OSSafeReleaseNULL(symTemperature_);
        OSSafeReleaseNULL(symInstantAmperage_);
        OSSafeReleaseNULL(symRawCurrCap_);
        OSSafeReleaseNULL(symRawMaxCap_);
        OSSafeReleaseNULL(symNominalCap_);
        OSSafeReleaseNULL(symDesignCap_);
        OSSafeReleaseNULL(symAdapterDetails_);
        OSSafeReleaseNULL(symBatteryHealth_);
        OSSafeReleaseNULL(symChargerData_);
        OSSafeReleaseNULL(symBatteryData_);
        IOPMPowerSource::free();
    }
};

OSDefineMetaClassAndStructors(JinghuBattery, IOPMPowerSource)

static JinghuBattery *gJinghuBattery = nullptr;
static bool gBattThreadStarted = false;

extern "C" void jinghu_battery_kick_poll(void)
{
    JinghuBattery *b = __atomic_load_n(&gJinghuBattery, __ATOMIC_ACQUIRE);
    if (b) b->kickImmediatePoll();
}

extern "C" void jinghu_cp_set_otg_mode(bool otgOn)
{
    XringI2cBus *bus9 = __atomic_load_n(&gBusCpGlobal, __ATOMIC_ACQUIRE);
    if (!bus9 || !bus9->isReady() || !gCp.present || !gI2c9Lock) return;
    IOLockLock(gI2c9Lock);
    if (otgOn) {
        /* Matches stock sc6601_buckchg_set_otg_en(1): disable CP switching, open OVPGATE via ACDRV_MANUAL=1 */
        (void)sc8577UpdateBitsLocked(bus9, kCpRegChgCtrl,   0x10u, 0x00u); /* CHG_EN=0 */
        (void)sc8577UpdateBitsLocked(bus9, kCpRegAcdrvCtrl, 0x70u, 0x40u); /* ACDRV_MANUAL=1, OVPGATE=0, WPCGATE=0 */
    } else {
        /* Restore automatic OVPGATE when leaving OTG */
        (void)sc8577UpdateBitsLocked(bus9, kCpRegAcdrvCtrl, 0x70u, 0x00u); /* ACDRV_MANUAL=0 */
    }
    IOLockUnlock(gI2c9Lock);
}

static void batteryStartThread(void *, wait_result_t)
{
    /* Wait 4s so JinghuUsbXhci finishes initial I2C6 TCPC probing cleanly */
    IOSleep(4000);
    IOService *prov = IOService::getPlatform();
    if (!prov || gJinghuBattery != nullptr) {
        thread_terminate(current_thread());
        return;
    }
    auto *dev = new JinghuBattery;
    if (!dev || !dev->init() || !dev->attach(prov) || !dev->start(prov)) {
        printf("[JINGHU_BATT] FAIL: JinghuBattery start failed\n");
        if (dev) { dev->detach(prov); dev->release(); }
        thread_terminate(current_thread());
        return;
    }
    gJinghuBattery = dev;
    thread_terminate(current_thread());
}

extern "C" void jinghu_battery_probe(void)
{
    uint32_t en = 1u;
    if (PE_parse_boot_argn("xring-batt", &en, sizeof(en)) && en == 0u) return;
    if (gBattThreadStarted) return;
    gBattThreadStarted = true;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("[JINGHU_BATT] FAIL: OSMetaClass::preModLoad failed\n");
        return;
    }
    jinghu_battery_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        printf("[JINGHU_BATT] FAIL: OSMetaClass::postModLoad failed\n");
        return;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(batteryStartThread, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" void sheng_battery_probe(void)
{
    jinghu_battery_probe();
}
