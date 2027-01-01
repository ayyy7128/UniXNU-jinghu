// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuPogo.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * Nanosic WN8030 Magnetic Keyboard & Trackpad Cover Driver (I2C10 @ 0xEC10A000, addr 0x4C)
 *
 * Verified 1:1 against live_fdt.dts (O80) and XringKbdPogoCore.h (XRING O1):
 *   - I2C10: 0xEC10A000 (PERI_CRG bit 10, PERI_IOM G136=0x024 func 1, G137=0x028 func 1)
 *   - GPIOs:
 *       irq_pin    = GPIO_050 (dw_gpio1 bit 18, input ONLY; NEVER touch LPIS_IOM 0x834!)
 *       sleep_pin  = GPIO_051 (dw_gpio1 bit 19, LPIS_IOM 0x0E0 func 0)
 *       reset_pin  = GPIO_056 (dw_gpio1 bit 24, LPIS_IOM 0x0F0 func 0)
 *       status_pin = GPIO_057 (dw_gpio1 bit 25, LPIS_IOM 0x0F4 func 0)
 *       i2c_ls_en  = GPIO_088 (dw_gpio3 bit 7,  PERI_IOM 0x084 func 0)
 *   - Power rails:
 *       HLDO3 (3.30V): SPMI Ch1 (0x0A28 PWR, 0x0A2B SW_VSET < 0x2000 NS fence)
 *       MLDO5 (1.80V): ARM FF-A v1.0 xsp1 (0x8001) 0xC3001C00..04 (id=25; NEVER touch 0x246B!)
 *   - Firmware: embedded official XM_O80_V211-0319 (MCU_Upgrade.bin, 83260 B)
 */

#include "XringKbdPogoCore.h"

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);
uint32_t jinghu_backlight_is_display_blank(void) __attribute__((weak_import));

/* Embedded official Xiaomi Pad 7 Ultra (O80) Nanosic WN8030 firmware (XM_O80_V211-0319) */
extern const uint8_t  jinghu_fw_nanosic_mcu[];
extern const uint32_t jinghu_fw_nanosic_mcu_sz;

/* NativeHidInput Pogo sink (Report 1 keyboard, Report 2 consumer, Report 5 pointer) */
void native_pogo_publish_keyboard(uint8_t modifiers, const uint8_t keys6[6]) __attribute__((weak_import));
void native_pogo_publish_consumer(uint16_t usage) __attribute__((weak_import));
void native_pogo_publish_pointer(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel_v, int8_t wheel_h) __attribute__((weak_import));

volatile uint32_t jinghu_pogo_stage    = 0u; /* 0=off,1=mapped,2=rails,3=i2c,4=rom,5=fw_ok,6=running */
volatile uint32_t jinghu_pogo_attached = 0u;
volatile uint32_t jinghu_pogo_frames   = 0u;
volatile uint32_t jinghu_pogo_boot_id  = 0u;
}

namespace {

constexpr uint32_t kCrgClkgt1W1s = 0x010u;
constexpr uint32_t kCrgClkgt2W1s = 0x020u;
constexpr uint32_t kCrgRst1W1s   = 0x110u;
constexpr uint32_t kCrgRst2W1s   = 0x120u;

constexpr uint32_t kGpioDdr           = 0x04u;
constexpr uint32_t kGpioDr0           = 0x08u;
constexpr uint32_t kGpioDr1           = 0x0Cu;
constexpr uint32_t kGpioIntEn         = 0x30u;
constexpr uint32_t kGpioIntMask       = 0x34u;
constexpr uint32_t kGpioIntTypeLevel  = 0x38u;
constexpr uint32_t kGpioIntPolarity   = 0x3Cu;
constexpr uint32_t kGpioRawIntStatus  = 0x44u;
constexpr uint32_t kGpioPortAEoi      = 0x4Cu;
constexpr uint32_t kGpioExt           = 0x50u;
constexpr uint32_t kPogoIrqMask       = (1u << 18); /* GPIO_050 on dw_gpio1 */

constexpr uint32_t kI2cCon       = 0x00u;
constexpr uint32_t kI2cTar       = 0x04u;
constexpr uint32_t kI2cDataCmd   = 0x10u;
constexpr uint32_t kI2cFsHcnt    = 0x1Cu;
constexpr uint32_t kI2cFsLcnt    = 0x20u;
constexpr uint32_t kI2cIntrMask  = 0x30u;
constexpr uint32_t kI2cRawIntr   = 0x34u;
constexpr uint32_t kI2cClrIntr   = 0x40u;
constexpr uint32_t kI2cClrTxAbrt = 0x54u;
constexpr uint32_t kI2cEnable    = 0x6Cu;
constexpr uint32_t kI2cStatus    = 0x70u;
constexpr uint32_t kI2cTxAbrtSrc = 0x80u;
constexpr uint32_t kI2cEnStatus  = 0x9Cu;
constexpr uint32_t kI2cCompType  = 0xFCu;

constexpr uint32_t kI2cConFastMst = 0x65u;
constexpr uint32_t kI2cStatMstAct = (1u << 5);
constexpr uint32_t kI2cStatTfnf   = (1u << 1);
constexpr uint32_t kI2cStatRfne   = (1u << 3);
constexpr uint32_t kI2cIntrTxAbrt = (1u << 6);
constexpr uint32_t kI2cCmdRead    = 0x100u;
constexpr uint32_t kI2cCmdStop    = 0x200u;
constexpr uint32_t kI2cCmdRestart = 0x400u;
constexpr uint32_t kI2cCompTypeVal = 0x44570140u;

struct PogoState {
    volatile uint8_t *periCrg  = nullptr;
    volatile uint8_t *periIom  = nullptr;
    volatile uint8_t *lpisIom  = nullptr;
    volatile uint8_t *gpio1    = nullptr;
    volatile uint8_t *gpio3    = nullptr;
    volatile uint8_t *i2c10    = nullptr;

    xring_kbd_ffa_t   ffa{};
    xring_kbd_cfg_t   cfg{};
    xring_kbd_state_t kbd{};
    bool ffaReady      = false;
    bool i2cReady      = false;
    bool railsOn       = false;
    bool started       = false;

    uint8_t  hldo3Pwr  = 0u;
    uint32_t hldo3Mv   = 0u;
    uint32_t mldo5En   = 0u;
    uint32_t mldo5Mv   = 0u;
    int      hldo3Rc   = -99;
    int      mldo5Rc   = -99;
    uint32_t fwVer     = 0u;
    uint32_t kbdPkts   = 0u;
    uint32_t consPkts  = 0u;
    uint32_t tpPkts    = 0u;
    uint32_t irqPolls  = 0u;
    uint32_t lastCtrl  = 0u;

    uint8_t  txCmd[XRING_KBD_CMD_WIRE_BYTES];
    uint8_t  fwHdr[1u + XRING_KBD_FW_HDR_CMD_BYTES];
    uint8_t  fwChunk[1u + XRING_KBD_FW_DATA_CMD_BYTES];
    uint8_t  rxBuf[XRING_KBD_FRAME_BYTES];

    volatile uint32_t pendingCtrl = 0u;
    char lastMsg[128] = "init";
};

static PogoState gPogo;

static inline uint32_t rd32(volatile uint8_t *b, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(b + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t pogoNowMs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void pogoSmcCall(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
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

static void gpioSetOut(volatile uint8_t *bank, uint32_t bit, bool high)
{
    if (!bank || bit >= 32u) return;
    uint32_t ddr = rd32(bank, kGpioDdr);
    if ((ddr & (1u << bit)) == 0u) {
        wr32(bank, kGpioDdr, ddr | (1u << bit));
    }
    const uint32_t regOff = (bit < 16u) ? kGpioDr0 : kGpioDr1;
    const uint32_t b = bit & 15u;
    const uint32_t val = (1u << (b + 16u)) | (high ? (1u << b) : 0u);
    wr32(bank, regOff, val);
}

static void gpioSetIn(volatile uint8_t *bank, uint32_t bit)
{
    if (!bank || bit >= 32u) return;
    uint32_t ddr = rd32(bank, kGpioDdr);
    if ((ddr & (1u << bit)) != 0u) {
        wr32(bank, kGpioDdr, ddr & ~(1u << bit));
    }
}

static int gpioRead(volatile uint8_t *bank, uint32_t bit)
{
    if (!bank || bit >= 32u) return -1;
    return static_cast<int>((rd32(bank, kGpioExt) >> bit) & 1u);
}

static void setNsIomux(volatile uint8_t *iom, uint32_t off, uint32_t func)
{
    if (!iom || off >= XRING_KBD_IOC_NS_LIMIT || (off & 3u) != 0u) return;
    uint32_t v = rd32(iom, off);
    uint32_t nv = (v & ~7u) | (func & 7u);
    if (nv != v) wr32(iom, off, nv);
}

static void setupIrqLatch()
{
    if (!gPogo.gpio1) return;
    /* Mask from GIC first, then latch rising-edge / active-HIGH pulses on GPIO_050. */
    wr32(gPogo.gpio1, kGpioIntMask,      rd32(gPogo.gpio1, kGpioIntMask)      | kPogoIrqMask);
    wr32(gPogo.gpio1, kGpioIntTypeLevel, rd32(gPogo.gpio1, kGpioIntTypeLevel) | kPogoIrqMask);
    wr32(gPogo.gpio1, kGpioIntPolarity,  rd32(gPogo.gpio1, kGpioIntPolarity)  | kPogoIrqMask);
    wr32(gPogo.gpio1, kGpioPortAEoi,     kPogoIrqMask);
    wr32(gPogo.gpio1, kGpioIntEn,        rd32(gPogo.gpio1, kGpioIntEn)        | kPogoIrqMask);
}

static bool pogoIrqPending()
{
    if (!gPogo.gpio1) return false;
    if ((rd32(gPogo.gpio1, kGpioRawIntStatus) & kPogoIrqMask) != 0u) {
        wr32(gPogo.gpio1, kGpioPortAEoi, kPogoIrqMask);
        return true;
    }
    return (rd32(gPogo.gpio1, kGpioExt) & kPogoIrqMask) != 0u;
}

static void setupPinsNs()
{
    setNsIomux(gPogo.periIom, XRING_KBD_PERI_MUX_G136, XRING_KBD_MUX_FUNC_I2C10);
    setNsIomux(gPogo.periIom, XRING_KBD_PERI_MUX_G137, XRING_KBD_MUX_FUNC_I2C10);
    setNsIomux(gPogo.periIom, XRING_KBD_PERI_MUX_G088, XRING_KBD_MUX_FUNC_GPIO);
    setNsIomux(gPogo.lpisIom, XRING_KBD_LPIS_MUX_G051, XRING_KBD_MUX_FUNC_GPIO);
    setNsIomux(gPogo.lpisIom, XRING_KBD_LPIS_MUX_G056, XRING_KBD_MUX_FUNC_GPIO);
    setNsIomux(gPogo.lpisIom, XRING_KBD_LPIS_MUX_G057, XRING_KBD_MUX_FUNC_GPIO);
    /* PAD_GPIO_050 (dw_gpio1 bit 18) & PAD_GPIO_057 (bit 25) = inputs; NEVER touch LPIS 0x834! */
    gpioSetIn(gPogo.gpio1, 18u);
    gpioSetIn(gPogo.gpio1, 25u);
    setupIrqLatch();
}

static void inspectRails()
{
    uint8_t pwr = 0u, vset = 0u;
    if (jinghu_spmi_ch1_read8(XRING_KBD_HLDO3_PWR_REG, &pwr) == 0 &&
        jinghu_spmi_ch1_read8(XRING_KBD_HLDO3_SW_VSET_REG, &vset) == 0) {
        gPogo.hldo3Pwr = pwr;
        gPogo.hldo3Mv = XRING_KBD_HLDO3_MIN_MV + static_cast<uint32_t>(vset & XRING_KBD_HLDO3_VSET_MASK) * XRING_KBD_HLDO3_STEP_MV;
    }
    if (gPogo.ffaReady) {
        uint32_t en = 0u, mv = 0u;
        if (xring_kbd_ffa_mldo5_call(&gPogo.ffa, XRING_KBD_MLDO5_ID, XRING_KBD_FID_PMIC_IS_EN, 0u, &en) == 0) {
            gPogo.mldo5En = en;
        }
        if (xring_kbd_ffa_mldo5_call(&gPogo.ffa, XRING_KBD_MLDO5_ID, XRING_KBD_FID_PMIC_GET_MV, 0u, &mv) == 0) {
            gPogo.mldo5Mv = mv;
        }
    }
}

static int enableHldo3_3v3()
{
    uint8_t pwr = 0u, vset = 0u;
    if (jinghu_spmi_ch1_read8(XRING_KBD_HLDO3_PWR_REG, &pwr) != 0 ||
        jinghu_spmi_ch1_read8(XRING_KBD_HLDO3_SW_VSET_REG, &vset) != 0) {
        return -1;
    }
    const uint8_t targetCode = static_cast<uint8_t>((XRING_KBD_HLDO3_TARGET_MV - XRING_KBD_HLDO3_MIN_MV) / XRING_KBD_HLDO3_STEP_MV);
    const uint8_t wantVset = static_cast<uint8_t>((vset & ~XRING_KBD_HLDO3_VSET_MASK) | (targetCode & XRING_KBD_HLDO3_VSET_MASK));
    if (wantVset != vset) {
        if (jinghu_spmi_ch1_write8(XRING_KBD_HLDO3_SW_VSET_REG, wantVset) != 0) return -2;
    }
    const uint8_t both = static_cast<uint8_t>(XRING_KBD_HLDO3_SW_EN_BIT | XRING_KBD_HLDO3_VR_EN_BIT);
    if ((pwr & both) != both) {
        if (jinghu_spmi_ch1_write8(XRING_KBD_HLDO3_PWR_REG, static_cast<uint8_t>(pwr | XRING_KBD_HLDO3_SW_EN_BIT)) != 0) {
            return -3;
        }
        IODelay(XRING_KBD_HLDO3_SETTLE_US);
    }
    return 0;
}

static void powerOffRails()
{
    gpioSetOut(gPogo.gpio1, 24u, false); /* reset */
    gpioSetOut(gPogo.gpio1, 19u, false); /* sleep */
    gpioSetOut(gPogo.gpio3, 7u,  false); /* i2c_ls_en */
    if (gPogo.ffaReady) {
        (void)xring_kbd_ffa_mldo5_call(&gPogo.ffa, XRING_KBD_MLDO5_ID, XRING_KBD_FID_PMIC_DISABLE, 0u, nullptr);
    }
    uint8_t pwr = 0u;
    if (jinghu_spmi_ch1_read8(XRING_KBD_HLDO3_PWR_REG, &pwr) == 0 && (pwr & XRING_KBD_HLDO3_SW_EN_BIT)) {
        (void)jinghu_spmi_ch1_write8(XRING_KBD_HLDO3_PWR_REG, static_cast<uint8_t>(pwr & ~XRING_KBD_HLDO3_SW_EN_BIT));
    }
    gPogo.railsOn = false;
    inspectRails();
}

static bool powerOnRails()
{
    if (!gPogo.ffaReady) {
        if (xring_kbd_ffa_init(&gPogo.ffa, pogoSmcCall, nullptr) == 0) {
            gPogo.ffaReady = true;
        } else {
            snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "ffa_init_fail");
            return false;
        }
    }
    gpioSetOut(gPogo.gpio1, 24u, false); /* reset low */
    gpioSetOut(gPogo.gpio1, 19u, false); /* sleep low */
    gpioSetOut(gPogo.gpio3, 7u,  false); /* ls_en low */

    gPogo.hldo3Rc = enableHldo3_3v3();
    gPogo.mldo5Rc = -1;
    if (gPogo.hldo3Rc == 0) {
        int rc = xring_kbd_ffa_mldo5_call(&gPogo.ffa, XRING_KBD_MLDO5_ID,
                                          XRING_KBD_FID_PMIC_SET_MV, XRING_KBD_MLDO5_TARGET_MV, nullptr);
        if (rc == 0) {
            rc = xring_kbd_ffa_mldo5_call(&gPogo.ffa, XRING_KBD_MLDO5_ID,
                                          XRING_KBD_FID_PMIC_ENABLE, 0u, nullptr);
            IODelay(300);
        }
        gPogo.mldo5Rc = rc;
    }
    inspectRails();
    if (gPogo.hldo3Rc != 0 || gPogo.mldo5Rc != 0) {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "rails_fail(h=%d,m=%d)", gPogo.hldo3Rc, gPogo.mldo5Rc);
        return false;
    }
    gpioSetOut(gPogo.gpio3, 7u,  true); /* i2c_ls_en high */
    gpioSetOut(gPogo.gpio1, 19u, true); /* sleep high (awake) */
    IOSleep(10);
    gpioSetOut(gPogo.gpio1, 24u, true); /* release reset */
    IOSleep(25);
    gPogo.railsOn = true;
    return true;
}

static bool initI2c10()
{
    const uint32_t mask = (1u << XRING_KBD_I2C10_CRG_BIT);
    wr32(gPogo.periCrg, kCrgClkgt1W1s, mask);
    wr32(gPogo.periCrg, kCrgClkgt2W1s, mask);
    wr32(gPogo.periCrg, kCrgRst1W1s, mask);
    wr32(gPogo.periCrg, kCrgRst2W1s, mask);
    IODelay(20);

    uint32_t ctype = rd32(gPogo.i2c10, kI2cCompType);
    if (ctype != kI2cCompTypeVal) {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "i2c10_bad_ctype=0x%x", ctype);
        return false;
    }
    wr32(gPogo.i2c10, kI2cEnable, 0u);
    for (unsigned i = 0u; i < 100u; ++i) {
        if ((rd32(gPogo.i2c10, kI2cEnStatus) & 1u) == 0u) break;
        IODelay(20);
    }
    wr32(gPogo.i2c10, kI2cIntrMask, 0u);
    wr32(gPogo.i2c10, kI2cCon, kI2cConFastMst);
    wr32(gPogo.i2c10, kI2cTar, XRING_KBD_I2C10_ADDR);
    wr32(gPogo.i2c10, kI2cFsHcnt, XRING_KBD_I2C_FS_400K_HCNT);
    wr32(gPogo.i2c10, kI2cFsLcnt, XRING_KBD_I2C_FS_400K_LCNT);
    (void)rd32(gPogo.i2c10, kI2cClrIntr);
    wr32(gPogo.i2c10, kI2cEnable, 1u);
    gPogo.i2cReady = true;
    return true;
}

static bool i2cCheckAbort()
{
    if ((rd32(gPogo.i2c10, kI2cRawIntr) & kI2cIntrTxAbrt) != 0u) {
        gPogo.kbd.last_abrt = rd32(gPogo.i2c10, kI2cTxAbrtSrc);
        (void)rd32(gPogo.i2c10, kI2cClrTxAbrt);
        gPogo.kbd.i2c_errs++;
        return true;
    }
    return false;
}

static bool i2cWaitIdle()
{
    for (unsigned i = 0u; i < 4000u; ++i) {
        if (i2cCheckAbort()) return false;
        if ((rd32(gPogo.i2c10, kI2cStatus) & kI2cStatMstAct) == 0u) return true;
        IODelay(5);
    }
    gPogo.kbd.i2c_errs++;
    return false;
}

static bool i2cWriteRaw(const uint8_t *buf, uint32_t len)
{
    if (!gPogo.i2cReady || !buf || len == 0u) return false;
    (void)rd32(gPogo.i2c10, kI2cClrIntr);
    for (uint32_t i = 0u; i < len; ++i) {
        uint32_t tries = 0u;
        while ((rd32(gPogo.i2c10, kI2cStatus) & kI2cStatTfnf) == 0u) {
            if (i2cCheckAbort() || ++tries > 4000u) return false;
            IODelay(2);
        }
        uint32_t v = buf[i];
        if (i + 1u == len) v |= kI2cCmdStop;
        wr32(gPogo.i2c10, kI2cDataCmd, v);
    }
    if (!i2cWaitIdle()) return false;
    gPogo.kbd.tx_cmds++;
    return true;
}

static bool i2cWriteRead(uint8_t reg, uint8_t *rx, uint32_t rxLen)
{
    if (!gPogo.i2cReady || !rx || rxLen == 0u) return false;
    (void)rd32(gPogo.i2c10, kI2cClrIntr);
    uint32_t txTries = 0u;
    while ((rd32(gPogo.i2c10, kI2cStatus) & kI2cStatTfnf) == 0u) {
        if (i2cCheckAbort() || ++txTries > 4000u) return false;
        IODelay(2);
    }
    wr32(gPogo.i2c10, kI2cDataCmd, reg);

    uint32_t issued = 0u, got = 0u, spins = 0u;
    while (got < rxLen) {
        uint32_t st = rd32(gPogo.i2c10, kI2cStatus);
        bool prog = false;
        if (issued < rxLen && (issued - got) < 8u && (st & kI2cStatTfnf) != 0u) {
            uint32_t cmd = kI2cCmdRead;
            if (issued == 0u) cmd |= kI2cCmdRestart;
            if (issued + 1u == rxLen) cmd |= kI2cCmdStop;
            wr32(gPogo.i2c10, kI2cDataCmd, cmd);
            issued++;
            prog = true;
        }
        if ((st & kI2cStatRfne) != 0u) {
            rx[got++] = static_cast<uint8_t>(rd32(gPogo.i2c10, kI2cDataCmd) & 0xFFu);
            prog = true;
        }
        if (i2cCheckAbort()) return false;
        if (!prog) {
            if (++spins > 8000u) { gPogo.kbd.i2c_errs++; return false; }
            IODelay(2);
        } else {
            spins = 0u;
        }
    }
    return i2cWaitIdle();
}

static bool bootReadByte(uint8_t subcmd, uint8_t *out)
{
    uint8_t wr[2] = { XRING_KBD_REG_BOOT, subcmd };
    if (!i2cWriteRaw(wr, 2u)) return false;
    IOSleep(3);
    return i2cWriteRead(XRING_KBD_REG_BOOT, out, 1u);
}

static bool loadFirmwareIfBootRom()
{
    uint8_t bid = 0u;
    if (!bootReadByte(XRING_KBD_BOOT_CMD_ID, &bid)) {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "rom_id_nack(abrt=0x%x)", gPogo.kbd.last_abrt);
        return false;
    }
    gPogo.kbd.boot_id = bid;
    jinghu_pogo_boot_id = bid;
    jinghu_pogo_stage = 4u;

    if (bid != XRING_KBD_BOOT_ID_WN8030) {
        gPogo.kbd.fw_stage = XRING_KBD_FW_STAGE_WARM;
        jinghu_pogo_stage = 5u;
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "warm_fw(id=0x%02x)", bid);
        return true;
    }

    xring_kbd_fw_info_t info{};
    if (xring_kbd_fw_validate(jinghu_fw_nanosic_mcu, jinghu_fw_nanosic_mcu_sz, &info) != 0) {
        gPogo.kbd.fw_stage = XRING_KBD_FW_STAGE_INVALID;
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "fw_invalid(%uB)", jinghu_fw_nanosic_mcu_sz);
        return false;
    }
    gPogo.fwVer = info.version;

    uint32_t hlen = xring_kbd_fw_build_hdr_cmd(jinghu_fw_nanosic_mcu + XRING_KBD_FW_HDR_OFF, &info, gPogo.fwHdr);
    bool ok = (hlen == sizeof(gPogo.fwHdr)) && i2cWriteRaw(gPogo.fwHdr, hlen);
    if (ok) {
        IOSleep(3);
        uint8_t hst = 0u;
        if (!bootReadByte(XRING_KBD_BOOT_CMD_STATE, &hst) || hst != 1u) {
            gPogo.kbd.boot_state = hst;
            snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "hdr_rej(st=0x%02x)", hst);
            ok = false;
        }
    }
    const uint8_t *code = jinghu_fw_nanosic_mcu + XRING_KBD_FW_CODE_OFF;
    uint32_t off = 0u, next = 0u;
    while (ok && off < info.code_size) {
        uint32_t dlen = xring_kbd_fw_build_data_cmd(code, info.code_size, off, gPogo.fwChunk, &next);
        if (dlen == 0u || !i2cWriteRaw(gPogo.fwChunk, dlen)) { ok = false; break; }
        off = next;
        IOSleep(3);
    }
    if (ok) {
        uint8_t vcmd[2] = { XRING_KBD_REG_BOOT, XRING_KBD_BOOT_CMD_VERIFY };
        ok = i2cWriteRaw(vcmd, 2u);
        IOSleep(10);
        uint8_t bst = 0u;
        if (ok && bootReadByte(XRING_KBD_BOOT_CMD_STATE, &bst)) {
            gPogo.kbd.boot_state = bst;
            ok = (bst == XRING_KBD_BOOT_STATE_VERIFIED);
        } else {
            ok = false;
        }
    }
    if (ok) {
        uint8_t scmd[2] = { XRING_KBD_REG_BOOT, XRING_KBD_BOOT_CMD_START };
        ok = i2cWriteRaw(scmd, 2u);
        IOSleep(200);
    }
    gPogo.kbd.fw_stage = ok ? XRING_KBD_FW_STAGE_LOADED : XRING_KBD_FW_STAGE_ERR;
    if (ok) {
        jinghu_pogo_stage = 5u;
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "fw_booted(ver=0x%04x,code=%uB)", info.version, info.code_size);
    } else {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "fw_load_fail(st=0x%02x,off=%u)", gPogo.kbd.boot_state, off);
    }
    return ok;
}

static void sendHandshake()
{
    const uint8_t wr = gPogo.cfg.write_reg;
    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_screen(gPogo.txCmd, wr, true));
    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_touchpad_en(gPogo.txCmd, wr, true));
    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_version_req(gPogo.txCmd, wr, 0u));
    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_version_req(gPogo.txCmd, wr, 1u));
    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_query_attach(gPogo.txCmd, wr));
}

static inline int8_t clampS8(int32_t v)
{
    if (v > 127) return 127;
    if (v < -127) return -127;
    return static_cast<int8_t>(v);
}

static void sinkOnKeyboard(void *, uint8_t mod, const uint8_t keys[6])
{
    if (&native_pogo_publish_keyboard != nullptr) {
        native_pogo_publish_keyboard(mod, keys);
        gPogo.kbdPkts++;
    }
}

static void sinkOnConsumer(void *, uint16_t u0, uint16_t)
{
    if (&native_pogo_publish_consumer != nullptr) {
        native_pogo_publish_consumer(u0);
        gPogo.consPkts++;
    }
}

static void sinkOnPointer(void *, uint8_t btn, int16_t dx, int16_t dy, int8_t wv, int8_t wh)
{
    if (&native_pogo_publish_pointer != nullptr) {
        native_pogo_publish_pointer(btn, clampS8(dx), clampS8(dy), wv, wh);
        gPogo.tpPkts++;
    }
}

static void sinkOnAttach(void *, bool attached)
{
    jinghu_pogo_attached = attached ? 1u : 0u;
    printf("[JINGHU_POGO] cover %s (ver803=%u.%u ver176=%u.%u)\n",
           attached ? "ATTACHED" : "DETACHED",
           gPogo.kbd.ver803[0], gPogo.kbd.ver803[1],
           gPogo.kbd.ver176[0], gPogo.kbd.ver176[1]);
    if (attached) {
        sendHandshake();
    } else if (&native_pogo_publish_keyboard != nullptr) {
        uint8_t z[6] = {};
        native_pogo_publish_keyboard(0u, z);
    }
}

static xring_kbd_sink_t makePogoSink()
{
    xring_kbd_sink_t sink{};
    sink.on_keyboard       = sinkOnKeyboard;
    sink.on_consumer       = sinkOnConsumer;
    sink.on_pointer        = sinkOnPointer;
    sink.on_attach_changed = sinkOnAttach;
    return sink;
}

static void drainFramesOnce()
{
    const xring_kbd_sink_t sink = makePogoSink();

    for (unsigned n = 0u; n < 8u; ++n) {
        if (!pogoIrqPending()) break; /* GPIO_050 is rising-edge / active-HIGH */
        gPogo.irqPolls++;
        memset(gPogo.rxBuf, 0, sizeof(gPogo.rxBuf));
        if (!i2cWriteRead(XRING_KBD_REG_READ, gPogo.rxBuf, XRING_KBD_FRAME_BYTES)) break;

        const int subs = xring_kbd_parse_frame(&gPogo.kbd, &gPogo.cfg, gPogo.rxBuf, sizeof(gPogo.rxBuf), pogoNowMs(), &sink);
        if (subs <= 0) break;
        jinghu_pogo_frames++;
        jinghu_pogo_attached = gPogo.kbd.attached ? 1u : 0u;
    }
}

static bool bringupPogoHw()
{
    setupPinsNs();
    if (!powerOnRails()) return false;
    jinghu_pogo_stage = 2u;
    if (!initI2c10()) return false;
    jinghu_pogo_stage = 3u;
    if (!loadFirmwareIfBootRom()) return false;
    sendHandshake();
    jinghu_pogo_stage = 6u;
    drainFramesOnce();
    printf("[JINGHU_POGO] online stage=%u boot_id=0x%02x fw_stage=%u ver=0x%04x att=%u rails(hldo3=%umV/0x%02x mldo5=%umV/en%u)\n",
           jinghu_pogo_stage, gPogo.kbd.boot_id, gPogo.kbd.fw_stage, gPogo.fwVer,
           jinghu_pogo_attached, gPogo.hldo3Mv, gPogo.hldo3Pwr, gPogo.mldo5Mv, gPogo.mldo5En);
    return true;
}

static void pogoWorker(void *, wait_result_t)
{
    IOSleep(4500); /* Let SPMI, GPIO, and NativeHidInput finish boot bringup first */
    xring_kbd_cfg_default(&gPogo.cfg);
    gPogo.cfg.flip_y = false; /* O80 floating keyboard touchpad Y is already top-down */
    gPogo.cfg.keep_lone = true;
    xring_kbd_state_init(&gPogo.kbd);

    vm_offset_t vCrg  = ml_io_map(XRING_KBD_PERI_CRG_PA, 0x1000u);
    vm_offset_t vPiom = ml_io_map(XRING_KBD_PERI_IOM_PA, 0x1000u);
    vm_offset_t vLiom = ml_io_map(XRING_KBD_LPIS_IOM_PA, 0x1000u);
    vm_offset_t vG012 = ml_io_map(XRING_KBD_GPIO0_PA,    0x1000u);
    vm_offset_t vG3   = ml_io_map(XRING_KBD_GPIO3_PA,    0x1000u);
    vm_offset_t vI2c  = ml_io_map(XRING_KBD_I2C10_PA,    0x1000u);
    if (!vCrg || !vPiom || !vLiom || !vG012 || !vG3 || !vI2c) {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "mmio_map_fail");
        printf("[JINGHU_POGO] ERR: ml_io_map failed\n");
        thread_terminate(current_thread());
        return;
    }
    gPogo.periCrg = reinterpret_cast<volatile uint8_t *>(vCrg);
    gPogo.periIom = reinterpret_cast<volatile uint8_t *>(vPiom);
    gPogo.lpisIom = reinterpret_cast<volatile uint8_t *>(vLiom);
    gPogo.gpio1   = reinterpret_cast<volatile uint8_t *>(vG012 + 0x80u);
    gPogo.gpio3   = reinterpret_cast<volatile uint8_t *>(vG3);
    gPogo.i2c10   = reinterpret_cast<volatile uint8_t *>(vI2c);
    jinghu_pogo_stage = 1u;

    uint32_t pogoEn = 1u;
    (void)PE_parse_boot_argn("jinghu-pogo", &pogoEn, sizeof(pogoEn));
    if (pogoEn != 0u) {
        (void)bringupPogoHw();
    } else {
        snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "disabled_by_bootarg");
    }

    uint64_t lastKeepaliveMs = pogoNowMs();
    for (;;) {
        const uint32_t cmd = __atomic_exchange_n(&gPogo.pendingCtrl, 0u, __ATOMIC_ACQ_REL);
        if (cmd != 0u) {
            gPogo.lastCtrl = cmd;
            if (cmd == 1u) {
                (void)bringupPogoHw();
            } else if (cmd == 2u) {
                powerOffRails();
                jinghu_pogo_stage = 1u;
                snprintf(gPogo.lastMsg, sizeof(gPogo.lastMsg), "powered_off");
            } else if (cmd == 3u && gPogo.i2cReady && gPogo.railsOn) {
                sendHandshake();
                drainFramesOnce();
            }
        }

        if (jinghu_pogo_stage >= 5u && gPogo.railsOn) {
            drainFramesOnce();
            const uint64_t now = pogoNowMs();
            const xring_kbd_sink_t sink = makePogoSink();
            xring_kbd_tick_timers(&gPogo.kbd, now, &sink);
            if ((now - lastKeepaliveMs) >= 12000ULL) {
                if (gPogo.kbd.attached) {
                    (void)i2cWriteRaw(gPogo.txCmd, xring_kbd_build_screen(gPogo.txCmd, gPogo.cfg.write_reg, true));
                } else {
                    sendHandshake();
                }
                lastKeepaliveMs = now;
            }
        }

        const bool blank = (&jinghu_backlight_is_display_blank != nullptr) &&
                           (jinghu_backlight_is_display_blank() != 0u);
        if (gPogo.kbd.attached && !blank) {
            IOSleep(8);
        } else {
            IOSleep(blank ? 500 : 16);
        }
    }
}

} // namespace

extern "C" void sheng_keyboard_probe(void)
{
    if (gPogo.started) return;
    gPogo.started = true;
    thread_t th = nullptr;
    if (kernel_thread_start(pogoWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" size_t jinghu_pogo_format_status(char *out, size_t cap)
{
    if (!out || cap < 128u) return 0u;
    int irq = gPogo.gpio1 ? gpioRead(gPogo.gpio1, 18u) : -1;
    int st  = gPogo.gpio1 ? gpioRead(gPogo.gpio1, 25u) : -1;
    int n = snprintf(out, cap,
        "pogo  : stage=%u att=%u rails=%u(hldo3=%umV/0x%02x,mldo5=%umV/en%u) gpio(irq=%d,st=%d)\n"
        "wn8030: boot_id=0x%02x fw_stage=%u boot_st=0x%02x fw_ver=0x%04x mcu=%u.%u kb=%u.%u\n"
        "stats : frm=%u irq=%u kbd=%u cons=%u tp=%u tx=%u i2c_err=%u abrt=0x%x ctrl=%u inv=%u auth=%u/0x%02x kst=0x%02x\n"
        "msg   : %s",
        jinghu_pogo_stage, jinghu_pogo_attached, gPogo.railsOn ? 1u : 0u,
        gPogo.hldo3Mv, gPogo.hldo3Pwr, gPogo.mldo5Mv, gPogo.mldo5En, irq, st,
        gPogo.kbd.boot_id, gPogo.kbd.fw_stage, gPogo.kbd.boot_state, gPogo.fwVer,
        gPogo.kbd.ver803[0], gPogo.kbd.ver803[1], gPogo.kbd.ver176[0], gPogo.kbd.ver176[1],
        jinghu_pogo_frames, gPogo.irqPolls, gPogo.kbdPkts, gPogo.consPkts, gPogo.tpPkts,
        gPogo.kbd.tx_cmds, gPogo.kbd.i2c_errs, gPogo.kbd.last_abrt, gPogo.lastCtrl,
        gPogo.kbd.rx_invalid, gPogo.kbd.auth_req_count, gPogo.kbd.auth_last_state, gPogo.kbd.last_kstat,
        gPogo.lastMsg);
    return (n > 0) ? static_cast<size_t>(n) : 0u;
}

extern "C" int jinghu_pogo_control(int set, int value)
{
    if (!set) return static_cast<int>(gPogo.lastCtrl);
    if (value < 0 || value > 3) return -22;
    __atomic_store_n(&gPogo.pendingCtrl, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}
