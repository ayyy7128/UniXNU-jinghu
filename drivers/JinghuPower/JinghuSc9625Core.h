// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuSc9625Core.h — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * Pure-C11 freestanding Southchip SC9625 reverse wireless TX dock protocol,
 * 4-byte-aligned RMW register framing, and 6-layer hardware safety state machine.
 *
 * 100% silicon- & binary-verified against jinghu stock sc9625_comp.ko & live_fdt.dts:
 *   - Bus: DW APB I2C4 @ 0xEC104000 (100 kHz Standard Mode), Slave 0x60
 *   - CRG: PERI_CRG @ 0xEC001000 bit 4 (strictly < 0x800 PRJ-060 safe)
 *   - IOM: PERI_IOM @ 0xEC130000 GPIO_082(+0x6C) / GPIO_083(+0x70) MUX=1 (I2C4)
 *   - Power GPIOs (PERI_GPIO @ 0xEC128000):
 *       reverse-txon-gpio  = GPIO_230 (GPIO7 +0x200 bit 15) -> HIGH first, LOW last
 *       reverse-boost-gpio = GPIO_213 (GPIO6 +0x180 bit 30) -> HIGH second, LOW first
 *   - SC9625-specific command semantics (verified in sc9625_comp.ko):
 *       * sc9625_tx_clr_int: write mask to 0x010C THEN write 0x00000001 to 0x0100
 *       * sc9625_get_tx_{vout,iout,tdie}: write 0x80000000 to 0x0100 BEFORE reading ADC
 *       * sc9625_get_pen_mac: 0x01DE (2B) + 0x01E0 (4B), raw LSB-first -> MSB-first BLE MAC
 */

#ifndef JINGHU_SC9625_CORE_H
#define JINGHU_SC9625_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void sc9625_zero(void *dst, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) p[i] = 0u;
}

static inline void sc9625_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

/* Pad 7 Ultra (jinghu) hardware addresses — verified from live_fdt.dts */
#define SC9625_I2C_ADDR             0x60u
#define SC9625_DW_I2C4_PA           0xEC104000ULL
#define SC9625_PERI_CRG_PA          0xEC001000ULL
#define SC9625_PERI_IOM_PA          0xEC130000ULL
#define SC9625_PERI_GPIO_PA         0xEC128000ULL

/* PERI_CRG NS offsets (< 0x800 PRJ-060 safe) */
#define SC9625_CRG_I2C4_BIT         4u
#define SC9625_CRG_CLKGT1_W1S       0x0010u
#define SC9625_CRG_CLKGT1_RO        0x0018u
#define SC9625_CRG_CLKGT2_W1S       0x0020u
#define SC9625_CRG_CLKGT2_RO        0x0028u
#define SC9625_CRG_RST1_W1S         0x0110u
#define SC9625_CRG_RST1_RO          0x0118u
#define SC9625_CRG_RST2_W1S         0x0120u
#define SC9625_CRG_RST2_RO          0x0128u

/* PERI_IOM GPIO_082 / GPIO_083 -> I2C4 SCL/SDA */
#define SC9625_IOM_GPIO082_OFF      0x006Cu
#define SC9625_IOM_GPIO083_OFF      0x0070u
#define SC9625_IOM_MUX_MASK         0x0007u
#define SC9625_IOM_MUX_I2C4         0x0001u

/* PERI_GPIO6 (GPIO_213 boost) & PERI_GPIO7 (GPIO_230 txon) */
#define SC9625_GPIO6_OFF            0x0180u
#define SC9625_GPIO7_OFF            0x0200u
#define SC9625_GPIO_SWPORTA_DDR     0x0004u
#define SC9625_GPIO_SWPORTA_DR0     0x0008u
#define SC9625_GPIO_SWPORTA_DR1     0x000Cu
#define SC9625_GPIO_EXT_PORTA       0x0050u
#define SC9625_GPIO_VER_ID_CODE     0x006Cu
#define SC9625_GPIO_VER_215A        0x3231352Au
#define SC9625_GPIO_VER_214A        0x3231342Au
#define SC9625_BOOST_GPIO_BIT       30u  /* GPIO_213 = GPIO6 bit 30 */
#define SC9625_TXON_GPIO_BIT        15u  /* GPIO_230 = GPIO7 bit 15 */

/* SC9625 16-bit SRAM register offsets (verified from sc9625_comp.ko) */
#define SC9625_REG_FW_VER           0x0004u
#define SC9625_REG_TX_CMD           0x0100u
#define SC9625_REG_TX_INT           0x0108u
#define SC9625_REG_TX_INT_CLR       0x010Cu
#define SC9625_REG_TX_VOUT          0x0160u
#define SC9625_REG_TX_IOUT          0x0164u
#define SC9625_REG_TX_TDIE          0x0178u
#define SC9625_REG_I2C_CHECK        0x01CFu
#define SC9625_REG_PEN_SOC          0x01D0u
#define SC9625_REG_PEN_MAC_HI       0x01DEu /* 2B LSB bytes: mac[5], mac[4] */
#define SC9625_REG_PEN_MAC_LO       0x01E0u /* 4B MSB bytes: mac[3..0] */

/* TX_CMD (0x0100) bit commands verified in sc9625_comp.ko */
#define SC9625_TX_CMD_CLR_INT       0x00000001u /* sc9625_tx_clr_int latch clear */
#define SC9625_TX_CMD_DISABLE       0x00040000u /* sc9625_enable_reverse_chg(0) */
#define SC9625_TX_CMD_ENABLE        0x00080000u /* sc9625_enable_reverse_chg(1) */
#define SC9625_TX_CMD_REFRESH_ADC   0x80000000u /* sc9625_get_tx_{vout,iout,tdie} */
#define SC9625_I2C_CHECK_MAGIC      0x55u

/* TX_INT (0x0108) event bits verified from sc9625_comp.ko tx_irq_map */
#define SC9625_IRQ_EV1_PING         0x00200000u
#define SC9625_IRQ_EV2_GET_RX       0x00010000u
#define SC9625_IRQ_EV3_CEP_TIMEOUT  0x00080000u
#define SC9625_IRQ_EV4_EPT          0x00008000u
#define SC9625_IRQ_EV6_GET_TX       0x00040000u
#define SC9625_IRQ_EV9_FOD          0x00020000u
#define SC9625_IRQ_EV12_DET_RX      0x00004000u
#define SC9625_IRQ_EV13_TX_CONFIG   0x01000000u
#define SC9625_IRQ_EV14_CHS_UPDATE  0x08000000u
#define SC9625_IRQ_EV15_BLE_CONNECT 0x02000000u
#define SC9625_IRQ_FATAL_MASK       SC9625_IRQ_EV9_FOD

/* Conservative hardware safety limits */
#define SC9625_PULSE_MAX_MS         8000u    /* Bounded wake pulse: max 8 s */
#define SC9625_PULSE_SETTLE_MS      800u     /* Auto-off 800 ms after MAC + EV15/EV14 */
#define SC9625_ACTIVE_MAX_MS        900000u  /* Bounded active charge: max 15 min */
#define SC9625_POLL_INTERVAL_MS     100u
#define SC9625_TDIE_LIMIT_PULSE_DC  600u     /* 60.0 C */
#define SC9625_TDIE_LIMIT_ACTIVE_DC 550u     /* 55.0 C */
#define SC9625_TDIE_SANITY_MAX_DC   1500u
#define SC9625_IOUT_LIMIT_MA        1500u    /* 1.5 A hard cap (normal ~270 mA) */
#define SC9625_VOUT_LIMIT_MV        10000u   /* 10.0 V hard cap (normal ~6.4 V) */
#define SC9625_MAX_I2C_ERRS         3u
#define SC9625_MAX_BLOCK_LEN        16u

#define SC9625_MODE_OFF             0u
#define SC9625_MODE_PULSE           1u
#define SC9625_MODE_ACTIVE          2u

enum Sc9625State {
    SC9625_ST_IDLE      = 0,
    SC9625_ST_POWERING  = 1,
    SC9625_ST_TX_PULSE  = 2,
    SC9625_ST_TX_ACTIVE = 3,
    SC9625_ST_DONE      = 4,
    SC9625_ST_FAULT     = 5
};

enum Sc9625Fault {
    SC9625_FLT_NONE          = 0,
    SC9625_FLT_USER_OFF      = 1,
    SC9625_FLT_PULSE_DONE    = 2,
    SC9625_FLT_TIMEOUT       = 3,
    SC9625_FLT_I2C_CHECK     = 4,
    SC9625_FLT_I2C_IO        = 5,
    SC9625_FLT_THERMAL       = 6,
    SC9625_FLT_OVERCURRENT   = 7,
    SC9625_FLT_OVERVOLTAGE   = 8,
    SC9625_FLT_HW_IRQ_FOD    = 9,
    SC9625_FLT_BUS_UNREADY   = 10,
    SC9625_FLT_WAKE_OK       = 11,
    SC9625_FLT_DETACHED      = 12,
    SC9625_FLT_PEN_FULL      = 13,
    SC9625_FLT_NO_PEN_HALL   = 14
};

typedef int  (*sc9625_i2c_read_fn)(void *ctx, uint16_t aligned_reg, uint8_t *buf, uint8_t len);
typedef int  (*sc9625_i2c_write_fn)(void *ctx, uint16_t aligned_reg, const uint8_t *buf, uint8_t len);
typedef int  (*sc9625_gpio_set_fn)(void *ctx, uint8_t high);
typedef void (*sc9625_delay_ms_fn)(void *ctx, uint32_t ms);

struct Sc9625Ops {
    sc9625_i2c_read_fn  i2c_read;
    sc9625_i2c_write_fn i2c_write;
    sc9625_gpio_set_fn  set_txon;
    sc9625_gpio_set_fn  set_boost;
    sc9625_delay_ms_fn  delay_ms;
    void               *ctx;
};

struct Sc9625Telemetry {
    uint32_t state;
    uint32_t fault;
    uint32_t mode;
    uint32_t fw_ver;
    uint32_t irq_last;
    uint32_t irq_seen_mask;
    uint32_t pulses_started;
    uint32_t pulses_completed;
    uint32_t i2c_ok;
    uint32_t i2c_err_streak;
    uint32_t poll_count;
    uint64_t tx_start_ms;
    uint64_t tx_last_ms;
    uint64_t mac_ready_ms;
    uint16_t vout_mv;
    uint16_t iout_ma;
    uint16_t tdie_dc;
    uint8_t  txon_level;
    uint8_t  boost_level;
    uint8_t  tx_cmd_enabled;
    uint8_t  pen_soc;
    uint8_t  pen_full;
    uint8_t  pen_mac_valid;
    uint8_t  pen_mac[6]; /* canonical MSB-first BLE MAC order */
};

static inline uint16_t sc9625_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t sc9625_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void sc9625_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline int sc9625_align_window(uint32_t reg, uint8_t len,
                                      uint16_t *aligned_reg_out,
                                      uint8_t *aligned_len_out,
                                      uint8_t *offset_out)
{
    if (len == 0u || len > SC9625_MAX_BLOCK_LEN) return -22;
    uint16_t reg16 = (uint16_t)(reg & 0xFFFFu);
    uint16_t aligned_reg = (uint16_t)(reg16 & 0xFFFCu);
    uint8_t  off = (uint8_t)(reg16 & 0x3u);
    uint32_t span = (uint32_t)off + (uint32_t)len;
    uint32_t aligned_len = (span + 3u) & ~3u;
    if (aligned_len == 0u || aligned_len > (SC9625_MAX_BLOCK_LEN + 4u)) return -22;
    if ((uint32_t)aligned_reg + aligned_len > 0x10000u) return -22;
    *aligned_reg_out = aligned_reg;
    *aligned_len_out = (uint8_t)aligned_len;
    *offset_out = off;
    return 0;
}

static inline int sc9625_read_block(const struct Sc9625Ops *ops,
                                    uint32_t reg, uint8_t *buf, uint8_t len)
{
    if (ops == NULL || ops->i2c_read == NULL || buf == NULL) return -22;
    uint16_t aligned_reg = 0u;
    uint8_t  aligned_len = 0u, off = 0u;
    int rc = sc9625_align_window(reg, len, &aligned_reg, &aligned_len, &off);
    if (rc != 0) return rc;
    uint8_t tmp[SC9625_MAX_BLOCK_LEN + 4u];
    sc9625_zero(tmp, sizeof(tmp));
    rc = ops->i2c_read(ops->ctx, aligned_reg, tmp, aligned_len);
    if (rc != 0) return rc;
    sc9625_copy(buf, tmp + off, len);
    return 0;
}

static inline int sc9625_write_block(const struct Sc9625Ops *ops,
                                     uint32_t reg, const uint8_t *buf, uint8_t len)
{
    if (ops == NULL || ops->i2c_write == NULL || buf == NULL) return -22;
    uint16_t aligned_reg = 0u;
    uint8_t  aligned_len = 0u, off = 0u;
    int rc = sc9625_align_window(reg, len, &aligned_reg, &aligned_len, &off);
    if (rc != 0) return rc;
    uint8_t tmp[SC9625_MAX_BLOCK_LEN + 4u];
    sc9625_zero(tmp, sizeof(tmp));
    if (off != 0u || len != aligned_len) {
        if (ops->i2c_read == NULL) return -22;
        rc = ops->i2c_read(ops->ctx, aligned_reg, tmp, aligned_len);
        if (rc != 0) return rc;
    }
    sc9625_copy(tmp + off, buf, len);
    return ops->i2c_write(ops->ctx, aligned_reg, tmp, aligned_len);
}

static inline int sc9625_write_u32(const struct Sc9625Ops *ops, uint32_t reg, uint32_t val)
{
    uint8_t b[4];
    sc9625_put_le32(b, val);
    return sc9625_write_block(ops, reg, b, 4u);
}

static inline int sc9625_check_i2c(const struct Sc9625Ops *ops)
{
    uint8_t w = SC9625_I2C_CHECK_MAGIC;
    uint8_t r = 0u;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (sc9625_write_block(ops, SC9625_REG_I2C_CHECK, &w, 1u) == 0) {
            if (ops->delay_ms != NULL) ops->delay_ms(ops->ctx, 20u);
            if (sc9625_read_block(ops, SC9625_REG_I2C_CHECK, &r, 1u) == 0 &&
                r == SC9625_I2C_CHECK_MAGIC) {
                return 0;
            }
        }
        if (ops->delay_ms != NULL) ops->delay_ms(ops->ctx, 20u);
    }
    return -5;
}

static inline int sc9625_send_cmd(const struct Sc9625Ops *ops, uint32_t cmd, uint32_t settle_ms)
{
    int rc = sc9625_write_u32(ops, SC9625_REG_TX_CMD, cmd);
    if (rc != 0) return rc;
    if (ops->delay_ms != NULL && settle_ms > 0u) {
        /* Poll 0x0100 in 10ms slices so SC9625 M0 consumes this mailbox command
         * before any subsequent command (CLR_INT / REFRESH_ADC) can clobber it. */
        uint32_t waited = 0u;
        while (waited < settle_ms) {
            uint32_t step = (settle_ms - waited > 10u) ? 10u : (settle_ms - waited);
            ops->delay_ms(ops->ctx, step);
            waited += step;
            uint8_t b[4] = {0u, 0u, 0u, 0u};
            if (sc9625_read_block(ops, SC9625_REG_TX_CMD, b, 4u) == 0 &&
                sc9625_le32(b) == 0u) {
                break;
            }
        }
    }
    return 0;
}

static inline int sc9625_set_tx_cmd(const struct Sc9625Ops *ops, int enable)
{
    return sc9625_send_cmd(ops,
                           enable ? SC9625_TX_CMD_ENABLE : SC9625_TX_CMD_DISABLE,
                           enable ? 120u : 40u);
}

/* Exact sc9625_tx_clr_int sequence from sc9625_comp.ko: write mask @ 0x010C, then 0x1 @ 0x0100 */
static inline int sc9625_clear_tx_int(const struct Sc9625Ops *ops, uint32_t mask)
{
    int rc = sc9625_write_u32(ops, SC9625_REG_TX_INT_CLR, mask);
    if (rc != 0) return rc;
    return sc9625_send_cmd(ops, SC9625_TX_CMD_CLR_INT, 25u);
}

/* Exact sc9625_get_pen_mac unpacking: raw LSB-first [hi0,hi1,lo0,lo1,lo2,lo3] -> MSB-first BLE MAC */
static inline int sc9625_read_pen_mac(const struct Sc9625Ops *ops,
                                      uint8_t mac_out[6], uint8_t *valid_out)
{
    if (mac_out == NULL || valid_out == NULL) return -22;
    *valid_out = 0u;
    uint8_t hi[2] = {0u, 0u};
    uint8_t lo[4] = {0u, 0u, 0u, 0u};
    int rc = sc9625_read_block(ops, SC9625_REG_PEN_MAC_HI, hi, 2u);
    if (rc != 0) return rc;
    rc = sc9625_read_block(ops, SC9625_REG_PEN_MAC_LO, lo, 4u);
    if (rc != 0) return rc;
    if ((lo[0] | lo[1] | lo[2] | lo[3]) == 0u) return 0;
    mac_out[0] = lo[3];
    mac_out[1] = lo[2];
    mac_out[2] = lo[1];
    mac_out[3] = lo[0];
    mac_out[4] = hi[1];
    mac_out[5] = hi[0];
    *valid_out = 1u;
    return 0;
}

static inline int sc9625_read_pen_soc(const struct Sc9625Ops *ops,
                                      uint8_t *soc_out, uint8_t *full_out)
{
    if (soc_out == NULL || full_out == NULL) return -22;
    uint8_t raw = 0u;
    int rc = sc9625_read_block(ops, SC9625_REG_PEN_SOC, &raw, 1u);
    if (rc != 0) return rc;
    uint8_t soc = (uint8_t)(raw & 0x7Fu);
    *soc_out  = (raw == 0u || soc >= 101u) ? 0xFFu : soc;
    *full_out = (uint8_t)((raw >> 7) & 1u);
    return 0;
}

static inline void sc9625_state_init(struct Sc9625Telemetry *t)
{
    if (t == NULL) return;
    sc9625_zero(t, sizeof(*t));
    t->state = SC9625_ST_IDLE;
    t->fault = SC9625_FLT_NONE;
    t->pen_soc = 0xFFu;
}

/* Strict reverse-order power-down: TX_CMD_DISABLE -> boost(GPIO_213)=0 -> txon(GPIO_230)=0 */
static inline void sc9625_power_down(const struct Sc9625Ops *ops,
                                     struct Sc9625Telemetry *t,
                                     uint32_t new_state,
                                     uint32_t fault_code)
{
    if (t == NULL) return;
    if (ops != NULL && t->tx_cmd_enabled != 0u && t->i2c_ok != 0u) {
        (void)sc9625_set_tx_cmd(ops, 0);
    }
    t->tx_cmd_enabled = 0u;
    if (ops != NULL && ops->set_boost != NULL) {
        (void)ops->set_boost(ops->ctx, 0u);
    }
    t->boost_level = 0u;
    if (ops != NULL && ops->set_txon != NULL) {
        (void)ops->set_txon(ops->ctx, 0u);
    }
    t->txon_level = 0u;
    t->state = new_state;
    t->fault = fault_code;
}

/* Strict forward-order power-up: txon(GPIO_230)=1 -> boost(GPIO_213)=1 -> 20ms -> I2C_CHECK -> TX_ENABLE */
static inline int sc9625_power_up_tx(const struct Sc9625Ops *ops,
                                     struct Sc9625Telemetry *t,
                                     uint32_t mode,
                                     uint64_t now_ms)
{
    if (ops == NULL || t == NULL || ops->set_txon == NULL || ops->set_boost == NULL) return -22;
    if (mode != SC9625_MODE_PULSE && mode != SC9625_MODE_ACTIVE) {
        sc9625_power_down(ops, t, SC9625_ST_IDLE, SC9625_FLT_USER_OFF);
        return 0;
    }

    t->state = SC9625_ST_POWERING;
    t->mode = mode;
    t->fault = SC9625_FLT_NONE;
    t->i2c_ok = 0u;
    t->i2c_err_streak = 0u;
    t->irq_last = 0u;
    t->irq_seen_mask = 0u;
    t->mac_ready_ms = 0ULL;
    t->tx_start_ms = now_ms;
    t->tx_last_ms = now_ms;
    t->pulses_started++;

    if (ops->set_txon(ops->ctx, 1u) != 0) {
        sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_BUS_UNREADY);
        return -5;
    }
    t->txon_level = 1u;

    if (ops->set_boost(ops->ctx, 1u) != 0) {
        sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_BUS_UNREADY);
        return -5;
    }
    t->boost_level = 1u;

    if (ops->delay_ms != NULL) ops->delay_ms(ops->ctx, 25u);
    if (sc9625_check_i2c(ops) != 0) {
        sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_I2C_CHECK);
        return -5;
    }
    t->i2c_ok = 1u;

    uint8_t fw_buf[4] = {0u, 0u, 0u, 0u};
    if (sc9625_read_block(ops, SC9625_REG_FW_VER, fw_buf, 4u) == 0) {
        t->fw_ver = sc9625_le32(fw_buf);
    }

    /* Clear any power-on boot IRQ (e.g. 0x04000000) BEFORE issuing TX_CMD_ENABLE */
    uint8_t boot_irq[4] = {0u, 0u, 0u, 0u};
    if (sc9625_read_block(ops, SC9625_REG_TX_INT, boot_irq, 4u) == 0) {
        uint32_t birq = sc9625_le32(boot_irq);
        if (birq != 0u) {
            (void)sc9625_clear_tx_int(ops, birq);
        }
    }

    if (sc9625_set_tx_cmd(ops, 1) != 0) {
        sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_I2C_IO);
        return -5;
    }
    t->tx_cmd_enabled = 1u;
    t->state = (mode == SC9625_MODE_PULSE) ? SC9625_ST_TX_PULSE : SC9625_ST_TX_ACTIVE;
    return 0;
}

static inline int sc9625_poll_step(const struct Sc9625Ops *ops,
                                   struct Sc9625Telemetry *t,
                                   uint64_t now_ms,
                                   uint32_t hall_attached)
{
    if (ops == NULL || t == NULL) return -22;
    if (t->state != SC9625_ST_TX_PULSE && t->state != SC9625_ST_TX_ACTIVE) return 0;

    t->poll_count++;
    t->tx_last_ms = now_ms;

    /* Layer 1: Instant shutoff if pen removed from magnetic dock */
    if (hall_attached == 0u) {
        sc9625_power_down(ops, t, SC9625_ST_DONE, SC9625_FLT_DETACHED);
        t->pulses_completed++;
        return 0;
    }

    /* Layer 2: Hard wall-clock timeout */
    uint64_t elapsed = (now_ms >= t->tx_start_ms) ? (now_ms - t->tx_start_ms) : 0ULL;
    uint32_t max_ms = (t->state == SC9625_ST_TX_PULSE) ? SC9625_PULSE_MAX_MS : SC9625_ACTIVE_MAX_MS;
    if (elapsed >= (uint64_t)max_ms) {
        sc9625_power_down(ops, t, SC9625_ST_DONE,
                          (t->state == SC9625_ST_TX_PULSE) ? SC9625_FLT_PULSE_DONE : SC9625_FLT_TIMEOUT);
        t->pulses_completed++;
        return 0;
    }

    /* Layer 3: Read & clear TX interrupts (check FOD immediately) */
    uint8_t irq_b[4] = {0u, 0u, 0u, 0u};
    if (sc9625_read_block(ops, SC9625_REG_TX_INT, irq_b, 4u) != 0) {
        if (++t->i2c_err_streak >= SC9625_MAX_I2C_ERRS) {
            sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_I2C_IO);
            return -5;
        }
        return 0;
    }
    t->i2c_err_streak = 0u;
    uint32_t irq = sc9625_le32(irq_b);
    t->irq_last = irq;
    t->irq_seen_mask |= irq;
    if (irq != 0u) {
        (void)sc9625_clear_tx_int(ops, irq);
    }
    if ((irq & SC9625_IRQ_FATAL_MASK) != 0u) {
        sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_HW_IRQ_FOD);
        return -5;
    }

    /* Layer 4: Refresh SC9625 ADC telemetry every 500ms (or first poll) with M0 settle */
    if (t->poll_count == 1u || (t->poll_count % 5u) == 0u) {
        (void)sc9625_send_cmd(ops, SC9625_TX_CMD_REFRESH_ADC, 25u);

        uint8_t v_b[2] = {0u, 0u}, i_b[2] = {0u, 0u}, d_b[2] = {0u, 0u};
        if (sc9625_read_block(ops, SC9625_REG_TX_VOUT, v_b, 2u) == 0) t->vout_mv = sc9625_le16(v_b);
        if (sc9625_read_block(ops, SC9625_REG_TX_IOUT, i_b, 2u) == 0) t->iout_ma = sc9625_le16(i_b);
        if (sc9625_read_block(ops, SC9625_REG_TX_TDIE, d_b, 2u) == 0) t->tdie_dc = sc9625_le16(d_b);

        uint16_t tdie_lim = (t->state == SC9625_ST_TX_PULSE)
                            ? SC9625_TDIE_LIMIT_PULSE_DC : SC9625_TDIE_LIMIT_ACTIVE_DC;
        if (t->tdie_dc >= tdie_lim && t->tdie_dc <= SC9625_TDIE_SANITY_MAX_DC) {
            sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_THERMAL);
            return -5;
        }
        if (t->iout_ma > SC9625_IOUT_LIMIT_MA) {
            sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_OVERCURRENT);
            return -5;
        }
        if (t->vout_mv > SC9625_VOUT_LIMIT_MV) {
            sc9625_power_down(ops, t, SC9625_ST_FAULT, SC9625_FLT_OVERVOLTAGE);
            return -5;
        }
    }

    /* Layer 5: Read Pen SOC & BLE MAC (every 5th poll or on CHS/BLE/DET IRQ) */
    if ((irq & (SC9625_IRQ_EV12_DET_RX | SC9625_IRQ_EV13_TX_CONFIG |
                SC9625_IRQ_EV14_CHS_UPDATE | SC9625_IRQ_EV15_BLE_CONNECT)) != 0u ||
        (t->poll_count % 5u) == 0u) {
        uint8_t soc = 0xFFu, full = 0u;
        if (sc9625_read_pen_soc(ops, &soc, &full) == 0) {
            if (soc <= 100u) t->pen_soc = soc;
            t->pen_full = full;
        }
        uint8_t mac[6] = {0u};
        uint8_t mac_ok = 0u;
        if (sc9625_read_pen_mac(ops, mac, &mac_ok) == 0 && mac_ok != 0u) {
            sc9625_copy(t->pen_mac, mac, 6u);
            t->pen_mac_valid = 1u;
            if (t->mac_ready_ms == 0ULL) t->mac_ready_ms = now_ms;
        }
    }

    /* Layer 6: Smart early auto-off for PULSE (after wake handshake) and ACTIVE (when full) */
    if (t->state == SC9625_ST_TX_PULSE) {
        uint32_t wake_ev = t->irq_seen_mask & (SC9625_IRQ_EV15_BLE_CONNECT | SC9625_IRQ_EV14_CHS_UPDATE);
        if (t->pen_mac_valid != 0u && wake_ev != 0u && t->mac_ready_ms != 0ULL &&
            now_ms >= t->mac_ready_ms && (now_ms - t->mac_ready_ms) >= (uint64_t)SC9625_PULSE_SETTLE_MS) {
            sc9625_power_down(ops, t, SC9625_ST_DONE, SC9625_FLT_WAKE_OK);
            t->pulses_completed++;
            return 0;
        }
    } else if (t->state == SC9625_ST_TX_ACTIVE) {
        if (t->pen_full != 0u && elapsed >= 5000ULL) {
            sc9625_power_down(ops, t, SC9625_ST_DONE, SC9625_FLT_PEN_FULL);
            t->pulses_completed++;
            return 0;
        }
    }

    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* JINGHU_SC9625_CORE_H */
