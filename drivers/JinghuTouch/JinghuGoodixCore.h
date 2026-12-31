/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * JinghuGoodixCore.h — Xiaomi Pad 7 Ultra (jinghu) Goodix 7997F Berlin SPI + THP
 * mutual-capacitance touch tracking core, extracted verbatim from verified o1touch.c.
 */
#ifndef JINGHU_GOODIX_CORE_H
#define JINGHU_GOODIX_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline void o1_memzero(void *dst, size_t n) { memset(dst, 0, n); }
static inline void o1_memcpy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

/* ---------- Goodix Berlin SPI Protocol Core (self-contained, host-testable) ---------- */

#define GTP_SLOTS               10u
#define GTP_PANEL_MAX_X         21360u /* 0x5370 from live_fdt.dts (10x super-res of 2136) */
#define GTP_PANEL_MAX_Y         32000u /* 0x7D00 from live_fdt.dts (10x super-res of 3200) */
#define GTP_SPI_FLAG_WRITE      0xF0u
#define GTP_SPI_FLAG_READ       0xF1u
#define GTP_SPI_RD_PREFIX_LEN   8u     /* [0xF1, addr3..0, 0xFF, 0xFF, 0xFF] */
#define GTP_SPI_WR_PREFIX_LEN   5u     /* [0xF0, addr3..0] */
#define GTP_REG_SPI_MODE        0x0000C981u
#define GTP_REG_DEV_CONFIRM     0x00010000u
#define GTP_IC_INFO_ADDR_BRLD   0x00010070u
#define GTP_IC_INFO_ADDR_BRLA   0x00010068u
#define GTP_IC_INFO_MAX_LEN     1024u
#define GTP_TOUCH_HEAD_BYTES    8u
#define GTP_TOUCH_FIRST_READ    26u    /* 8B head + 2*8B points + 2B checksum */
#define GTP_TOUCH_POINT_BYTES   8u
#define GTP_TOUCH_BUF_MAX       128u
#define GTP_THP_MAX_ROWS        64u
#define GTP_THP_MAX_COLS        96u
#define GTP_THP_MAX_NODES       (GTP_THP_MAX_ROWS * GTP_THP_MAX_COLS)
#define GTP_THP_DEF_ROWS        51u    /* hal_row_num=51 from ic_info[28] & jinghu_goodix_thp_config.ini */
#define GTP_THP_DEF_COLS        76u    /* hal_col_num=76 from ic_info[29] & jinghu_goodix_thp_config.ini */
#define GTP_THP_HDR_LEN         16u
#define GTP_THP_SUB_TYPE_MUTUAL 10u    /* 0x000A mutual capacitance 51x76 int16 matrix */
#define GTP_THP_SUB_MUTUAL_HDR  12u
#define GTP_THP_DEF_SUB2_OFF    0x00BAu
#define GTP_THP_FULL_FRAME_MAX  12288u /* fits full 9048B jinghu THP frame + 1034B TLV 0x5A + checksum */
#define GTP_SPI_XFER_BUF_MAX    12800u /* fits 8B prefix + full THP + stylus frame in one burst */
#define GTP_CMD_BUF_LEN         16u
#define GTP_CMD_ACK_OK          0x80u
#define GTP_CMD_HTC_RAW         0x90u  /* goodix_htc_enable_touch_raw(0/1) */
#define GTP_CMD_HTC_COORD       0x91u  /* goodix_htc_enable_touch_coord(0/1) */
#define GTP_CMD_HTC_SCAN_RATE   0x9Du  /* goodix_htc_set_active_scan_rate: 3=60Hz, 0=68Hz, 1=120Hz, 2=135Hz */
#define GTP_SCAN_RATE_60HZ      0x03u
#define GTP_COORD_SUPER_RES_EN  0x81u

typedef struct _GTP_CONTACT {
    uint8_t  down;
    uint16_t x; /* normalized 0..32767 */
    uint16_t y; /* normalized 0..32767 */
    uint16_t raw_x;
    uint16_t raw_y;
    uint16_t w;
} GTP_CONTACT;

typedef struct _GTP_FRAME {
    GTP_CONTACT contact[GTP_SLOTS];
    uint8_t     touch_num;
} GTP_FRAME;

typedef struct _GTP_IC_INFO {
    uint16_t length;
    uint8_t  version_valid;
    uint32_t ic_info_addr;
    uint32_t cmd_addr;
    uint32_t fw_buf_addr;
    uint32_t touch_data_addr;
    uint32_t frame_data_addr;
    uint32_t max_x;
    uint32_t max_y;
    uint8_t  drv_num; /* rows (51 on jinghu) */
    uint8_t  sen_num; /* cols (76 on jinghu) */
    uint8_t  pid[8];
} GTP_IC_INFO;

typedef struct _GTP_THP_STATE {
    uint32_t mutual_addr;
    uint32_t mutual_off;
    uint16_t frame_len;
    uint8_t  nsub;
    uint8_t  tlv_count;
    uint16_t tlv_types[16];
    uint16_t tlv_lens[16];
    uint16_t tlv_offs[16];
    uint8_t  rows;
    uint8_t  cols;
    uint16_t nodes;
    uint8_t  tlv_ready;
    uint8_t  use_full_frame;
    uint8_t  have_seq;
    uint8_t  last_seq;
    uint8_t  calibrated;
    uint16_t cal_frames;
    int8_t   polarity;       /* Fixed -1 (diff = base - raw, proven on jinghu 7997F) */
    uint8_t  polarity_logged;
    int32_t  base_avg;
    int32_t  base_min;
    int32_t  base_max;
    int32_t  cal_noise_max;
    int32_t  max_row_med;
    int32_t  max_col_med;
    int32_t  last_peak;
    int32_t  last_sum;
    uint8_t  last_peak_r;
    uint8_t  last_peak_c;
    int32_t  seen_max_pos;
    int32_t  seen_max_neg;
    uint32_t good_frames;
    uint32_t bad_hdr_cnt;
    uint32_t bad_csum_cnt;
    uint32_t bad_raw_cnt;
    uint32_t tear_cnt;
    uint32_t line_burst_cnt;
    uint32_t edge_reject_cnt;
    uint32_t stuck_release_cnt;
    uint16_t neg_hold_frames;
    uint16_t idle_quiet_frames;
    uint8_t  cand_active;            /* 1 if any candidate finger is pending debounce -> switch to 120Hz fast-path */
    uint8_t  dock_tx_active;         /* 1 when SC9625 magnetic pen dock wireless TX coil is energized */
    uint8_t  ble_pen_active;         /* 1 when BLE Focus Pen pressure >= 2: freeze base_q4 so 1mm tip is never adapted away */
    uint8_t  slot_cand_frames[GTP_SLOTS]; /* consecutive frames a candidate slot held steady before promotion */
    uint16_t max_hdr_flen;           /* Largest THP frame header length ever seen */
    uint16_t min_hdr_flen;           /* Smallest valid THP frame header length ever seen (e.g. stylus-only TLV 0x5A) */
    uint32_t non_mutual_frames;      /* Count of valid full THP frames without TLV 0x0A (e.g. stylus-only frames) */
    uint8_t  slot_active[GTP_SLOTS]; /* 0=free, 1=candidate(1 frame), 2=active(>=2 frames, emitted) */
    uint8_t  slot_moving[GTP_SLOTS]; /* 0=touchdown stationary lock, 1=dragging */
    int32_t  slot_fx_q4[GTP_SLOTS];  /* Q4 filtered X (0..32767<<4) for smooth drag */
    int32_t  slot_fy_q4[GTP_SLOTS];  /* Q4 filtered Y (0..32767<<4) for smooth drag */
    uint16_t slot_x[GTP_SLOTS];
    uint16_t slot_y[GTP_SLOTS];
    uint16_t slot_anchor_x[GTP_SLOTS];
    uint16_t slot_anchor_y[GTP_SLOTS];
    uint16_t slot_still_frames[GTP_SLOTS];
    uint16_t slot_raw_x[GTP_SLOTS];
    uint16_t slot_raw_y[GTP_SLOTS];
    uint16_t slot_w[GTP_SLOTS];
    int32_t  slot_peak[GTP_SLOTS];
    int32_t  slot_sum[GTP_SLOTS];
    uint8_t  slot_pr[GTP_SLOTS];
    uint8_t  slot_pc[GTP_SLOTS];
    int32_t  base_q4[GTP_THP_MAX_NODES];
    int16_t  raw_mat[GTP_THP_MAX_NODES];
    int16_t  diff_mat[GTP_THP_MAX_NODES];
} GTP_THP_STATE;

typedef struct _GTP_BUS {
    /* Full-duplex single-CS SPI transaction: tx (len bytes) -> rx (len bytes, optional) */
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    /* Read IRQ pin: 0 = asserted (active low), 1 = idle */
    int (*irq_level)(void *ctx);
    void (*wait_us)(void *ctx, unsigned us);
    void (*wait_ms)(void *ctx, unsigned ms);
    void *ctx;
} GTP_BUS;

typedef struct _GTP_STATE {
    GTP_BUS     bus;
    GTP_IC_INFO info;
    uint8_t     spi_dummy_bytes; /* 3 for BerlinB/D (8B prefix), 4 fallback if needed */
    int         spi_mode_rc;
    int         confirm_rc;
    int         htc_raw_rc;
    uint8_t     htc_raw_ack;
    int         htc_coord_rc;
    uint8_t     htc_coord_ack;
    uint8_t     tx_buf[GTP_SPI_XFER_BUF_MAX];
    uint8_t     rx_buf[GTP_SPI_XFER_BUF_MAX];
    uint8_t     ic_raw[GTP_IC_INFO_MAX_LEN];
    uint8_t     touch_buf[GTP_TOUCH_BUF_MAX];
    uint8_t     thp_hdr[GTP_THP_HDR_LEN];
    uint8_t     thp_full[GTP_THP_FULL_FRAME_MAX];
    GTP_THP_STATE thp;
} GTP_STATE;

static uint16_t gtp_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t gtp_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Goodix Berlin checksum_cmp(..., mode=0): sum of first (len-2) bytes == le16(data[len-2..len-1]) */
static int gtp_checksum_ok(const uint8_t *data, size_t len)
{
    if (!data || len < 3u) return 0;
    uint32_t sum = 0;
    for (size_t i = 0; i + 2u < len; ++i) sum += data[i];
    uint16_t expected = gtp_le16(data + len - 2u);
    return ((uint16_t)(sum & 0xFFFFu) == expected) ? 1 : 0;
}

/* Goodix Berlin checksum_cmp(..., mode=1) from goodix_core_jinghu.ko (0xf290..0xf388):
 * 32-bit sum of u16 LE words over data[0 .. len-5] == le32(data[len-4 .. len-1]). */
static int gtp_checksum32_ok(const uint8_t *data, size_t len)
{
    if (!data || len < 6u || (len & 1u) != 0u) return 0;
    uint32_t sum = 0;
    for (size_t i = 0; i + 4u < len; i += 2u) {
        sum += (uint32_t)gtp_le16(data + i);
    }
    uint32_t expected = gtp_le32(data + len - 4u);
    return (sum == expected) ? 1 : 0;
}

static int gtp_is_risk_data(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return 1;
    uint8_t first = data[0];
    if (first != 0x00u && first != 0xFFu) return 0;
    size_t check = (len < 16u) ? len : 16u;
    for (size_t i = 1u; i < check; ++i) {
        if (data[i] != first) return 0;
    }
    return 1;
}

static int gtp_spi_read(GTP_STATE *gtp, uint32_t addr, uint8_t *out, size_t len)
{
    if (!gtp || !out || len == 0 || len > (GTP_SPI_XFER_BUF_MAX - 16u)) return -1;
    size_t prefix = 5u + (size_t)(gtp->spi_dummy_bytes ? gtp->spi_dummy_bytes : 3u);
    size_t total = prefix + len;
    if (total > sizeof(gtp->tx_buf)) return -1;

    gtp->tx_buf[0] = GTP_SPI_FLAG_READ;
    gtp->tx_buf[1] = (uint8_t)((addr >> 24) & 0xFFu);
    gtp->tx_buf[2] = (uint8_t)((addr >> 16) & 0xFFu);
    gtp->tx_buf[3] = (uint8_t)((addr >> 8) & 0xFFu);
    gtp->tx_buf[4] = (uint8_t)(addr & 0xFFu);
    for (size_t i = 5u; i < total; ++i) gtp->tx_buf[i] = 0xFFu;

    int rc = gtp->bus.xfer(gtp->bus.ctx, gtp->tx_buf, gtp->rx_buf, total);
    if (rc != 0) return rc;
    o1_memcpy(out, gtp->rx_buf + prefix, len);
    return 0;
}

static int gtp_spi_write(GTP_STATE *gtp, uint32_t addr, const uint8_t *data, size_t len)
{
    if (!gtp || !data || len == 0 || len > (GTP_SPI_XFER_BUF_MAX - 16u)) return -1;
    size_t total = GTP_SPI_WR_PREFIX_LEN + len;
    if (total > sizeof(gtp->tx_buf)) return -1;

    gtp->tx_buf[0] = GTP_SPI_FLAG_WRITE;
    gtp->tx_buf[1] = (uint8_t)((addr >> 24) & 0xFFu);
    gtp->tx_buf[2] = (uint8_t)((addr >> 16) & 0xFFu);
    gtp->tx_buf[3] = (uint8_t)((addr >> 8) & 0xFFu);
    gtp->tx_buf[4] = (uint8_t)(addr & 0xFFu);
    o1_memcpy(gtp->tx_buf + GTP_SPI_WR_PREFIX_LEN, data, len);

    return gtp->bus.xfer(gtp->bus.ctx, gtp->tx_buf, NULL, total);
}

/*
 * Exact binary parser matching brl_get_ic_info (0xca14..0xcea4 in goodix_core_jinghu.ko):
 *   raw[0..1]   : ic_info length (u16 LE)
 *   raw[2..31]  : version/feature fixed header (30 bytes)
 *   raw[32]     : c0 <= 5  -> skip c0 * 2 bytes
 *   next byte   : c1 <= 10 -> skip c1 * 2 bytes
 *   next byte   : c2 <= 10 -> skip c2 * 2 bytes
 *   next byte   : c3 <= 10 -> skip c3 * 2 bytes
 *   next byte   : c4 <= 8  -> skip c4 * 2 bytes
 *   misc_base   : x8 (mapped to struct offset +123):
 *     misc_base + 0   (off 123): cmd_addr (u32 LE)
 *     misc_base + 18  (off 141): fw_buf_addr (u32 LE)
 *     misc_base + 44  (off 167): touch_data_addr (u32 LE)  <-- brl_event_handler [x20,#211] = ic_info@44 + 167!
 *     misc_base + 24  (off 147): frame_data_addr (u32 LE)  <-- brl_event_handler [x20,#191] = ic_info@44 + 147!
 */
static int gtp_parse_ic_info(const uint8_t *raw, size_t len, GTP_IC_INFO *out)
{
    if (!raw || !out || len < 160u || len > GTP_IC_INFO_MAX_LEN) return -1;
    if (gtp_is_risk_data(raw, len)) return -2;
    if (!gtp_checksum_ok(raw, len)) return -3;

    uint16_t decl_len = gtp_le16(raw);
    if (decl_len < 160u || decl_len > len) return -4;

    size_t pos = 32u;
    static const uint8_t max_counts[5] = { 5u, 10u, 10u, 10u, 8u };
    for (unsigned i = 0; i < 5u; ++i) {
        if (pos >= len) return -5;
        uint8_t cnt = raw[pos++];
        if (cnt > max_counts[i]) return -6;
        pos += (size_t)cnt * 2u;
    }
    /* Need at least 124 bytes from misc_base */
    if (pos + 124u > len) return -7;

    const uint8_t *misc = raw + pos;
    uint32_t cmd_addr        = gtp_le32(misc + 0u);
    uint32_t fw_buf_addr     = gtp_le32(misc + 18u);
    uint32_t frame_data_addr = gtp_le32(misc + 24u);
    uint32_t touch_data_addr = gtp_le32(misc + 44u);
    if (cmd_addr == 0u || fw_buf_addr == 0u || touch_data_addr == 0u) return -8;

    out->length          = decl_len;
    out->version_valid   = 1u;
    out->cmd_addr        = cmd_addr;
    out->fw_buf_addr     = fw_buf_addr;
    out->frame_data_addr = frame_data_addr;
    out->touch_data_addr = touch_data_addr;
    out->max_x           = GTP_PANEL_MAX_X;
    out->max_y           = GTP_PANEL_MAX_Y;
    /* BerlinD ic_info[28..29]: drv_num (rows=51) & sen_num (cols=76) verified live on jinghu */
    uint8_t drv = raw[28];
    uint8_t sen = raw[29];
    if (drv >= 10u && drv <= GTP_THP_MAX_ROWS && sen >= 10u && sen <= GTP_THP_MAX_COLS &&
        ((uint32_t)drv * (uint32_t)sen) <= GTP_THP_MAX_NODES) {
        out->drv_num = drv;
        out->sen_num = sen;
    } else {
        out->drv_num = GTP_THP_DEF_ROWS;
        out->sen_num = GTP_THP_DEF_COLS;
    }
    /* raw[2..9] carries product/version metadata */
    o1_memcpy(out->pid, raw + 2u, 8u);
    return 0;
}

static int gtp_select_spi_mode(GTP_STATE *gtp)
{
    uint8_t mode = 0x70u;
    uint8_t rb = 0u;
    for (unsigned t = 0; t < 3u; ++t) {
        if (gtp_spi_write(gtp, GTP_REG_SPI_MODE, &mode, 1u) == 0 &&
            gtp_spi_read(gtp, GTP_REG_SPI_MODE, &rb, 1u) == 0 &&
            rb == mode) {
            return 0;
        }
        if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 5u);
    }
    return -1;
}

static int gtp_dev_confirm(GTP_STATE *gtp)
{
    uint8_t tx[8];
    uint8_t rx[8];
    for (unsigned i = 0; i < 8u; ++i) tx[i] = 0xAAu;
    for (unsigned t = 0; t < 3u; ++t) {
        o1_memzero(rx, sizeof(rx));
        if (gtp_spi_write(gtp, GTP_REG_DEV_CONFIRM, tx, 8u) == 0 &&
            gtp_spi_read(gtp, GTP_REG_DEV_CONFIRM, rx, 8u) == 0) {
            int ok = 1;
            for (unsigned i = 0; i < 8u; ++i) {
                if (rx[i] != 0xAAu) { ok = 0; break; }
            }
            if (ok) return 0;
        }
        if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 10u);
    }
    return -1;
}

static int gtp_fetch_ic_info_at(GTP_STATE *gtp, uint32_t base_addr)
{
    for (unsigned t = 0; t < 3u; ++t) {
        uint8_t len_raw[2] = { 0, 0 };
        if (gtp_spi_read(gtp, base_addr, len_raw, 2u) != 0) continue;
        uint16_t ilen = gtp_le16(len_raw);
        if (ilen < 160u || ilen >= GTP_IC_INFO_MAX_LEN) continue;
        o1_memzero(gtp->ic_raw, sizeof(gtp->ic_raw));
        if (gtp_spi_read(gtp, base_addr, gtp->ic_raw, ilen) != 0) continue;
        if (gtp_parse_ic_info(gtp->ic_raw, ilen, &gtp->info) == 0) {
            gtp->info.ic_info_addr = base_addr;
            return 0;
        }
        if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 15u);
    }
    return -1;
}

static int gtp_setup(GTP_STATE *gtp)
{
    gtp->spi_dummy_bytes = 3u;
    gtp->spi_mode_rc = gtp_select_spi_mode(gtp);
    gtp->confirm_rc  = gtp_dev_confirm(gtp);
    /* Try BerlinD (0x10070) first, then BerlinA/B (0x10068) */
    if (gtp_fetch_ic_info_at(gtp, GTP_IC_INFO_ADDR_BRLD) == 0) return 0;
    if (gtp_fetch_ic_info_at(gtp, GTP_IC_INFO_ADDR_BRLA) == 0) return 0;
    return (gtp->confirm_rc == 0) ? -2 : -1;
}

/*
 * Exact Goodix Berlin command protocol matching brl_send_cmd (0xb650 in goodix_core_jinghu.ko):
 *   cmd_buf[0]       = 0x00 (state)
 *   cmd_buf[1]       = 0x00 (ack)
 *   cmd_buf[2]       = len = 4 + dlen (includes len, cmd, data[0..dlen-1], and 2B csum)
 *   cmd_buf[3]       = cmd
 *   cmd_buf[4..3+dl] = data[0..dlen-1]
 *   cmd_buf[4+dl..5+dl] = 16-bit LE byte sum of cmd_buf[2 .. 3+dlen]
 * Writes 16B to cmd_addr (0x10174), polls rx[1] up to 6x per attempt (up to 6 attempts)
 * until rx[1] == 0x80 (ACK OK), then waits 15 ms.
 */
static void gtp_build_cmd_packet(uint8_t cmd, const uint8_t *data, uint8_t dlen,
                                 uint8_t out_buf[GTP_CMD_BUF_LEN])
{
    o1_memzero(out_buf, GTP_CMD_BUF_LEN);
    if (dlen > 10u) dlen = 10u;
    uint8_t total_len = (uint8_t)(4u + dlen);
    out_buf[0] = 0x00u;
    out_buf[1] = 0x00u;
    out_buf[2] = total_len;
    out_buf[3] = cmd;
    for (uint8_t i = 0; i < dlen; ++i) {
        out_buf[4u + i] = data ? data[i] : 0x00u;
    }
    uint32_t sum = 0;
    for (uint8_t i = 0; i < (uint8_t)(total_len - 2u); ++i) {
        sum += out_buf[2u + i];
    }
    out_buf[2u + (total_len - 2u)] = (uint8_t)(sum & 0xFFu);
    out_buf[3u + (total_len - 2u)] = (uint8_t)((sum >> 8) & 0xFFu);
}

static int gtp_send_cmd(GTP_STATE *gtp, uint8_t cmd, const uint8_t *data, uint8_t dlen,
                        uint8_t *ack_out)
{
    if (!gtp || gtp->info.cmd_addr == 0u || dlen > 10u) return -1;
    uint8_t tx[GTP_CMD_BUF_LEN];
    uint8_t rx[GTP_CMD_BUF_LEN];
    gtp_build_cmd_packet(cmd, data, dlen, tx);

    uint8_t last_ack = 0xFFu;
    for (unsigned attempt = 0; attempt < 6u; ++attempt) {
        if (gtp_spi_write(gtp, gtp->info.cmd_addr, tx, GTP_CMD_BUF_LEN) != 0) {
            if (ack_out) *ack_out = last_ack;
            return -2;
        }
        for (unsigned poll = 0; poll < 6u; ++poll) {
            o1_memzero(rx, sizeof(rx));
            if (gtp_spi_read(gtp, gtp->info.cmd_addr, rx, GTP_CMD_BUF_LEN) != 0) {
                if (ack_out) *ack_out = last_ack;
                return -3;
            }
            last_ack = rx[1];
            if (rx[1] == GTP_CMD_ACK_OK) {
                if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 15u);
                if (ack_out) *ack_out = last_ack;
                return 0;
            }
            if (rx[1] == 0x00u || rx[1] == 0x02u) {
                if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 2u);
                continue;
            }
            if (rx[1] == 0x03u) {
                if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 10u);
            }
            if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 2u);
            break;
        }
    }
    if (ack_out) *ack_out = last_ack;
    return -4;
}

/*
 * jinghu Goodix 7997F flash firmware boots into Xiaomi THP raw-frame mode (0x1036C) by default,
 * leaving firmware touch coordinates at touch_data_addr (0x10274) disabled (all zeros).
 * Switch out of THP raw mode and enable 10x super-resolution on-chip coordinate reporting,
 * matching goodix_htc_enable(0) in goodix_core_jinghu.ko (0x8bd4 -> 0x23044 + 0x2327c).
 */
static int __attribute__((unused)) gtp_enable_coord_mode(GTP_STATE *gtp)
{
    uint8_t raw_off = 0x00u;
    uint8_t coord_on = GTP_COORD_SUPER_RES_EN;
    gtp->htc_raw_ack = 0xFFu;
    gtp->htc_coord_ack = 0xFFu;
    gtp->htc_raw_rc = gtp_send_cmd(gtp, GTP_CMD_HTC_RAW, &raw_off, 1u, &gtp->htc_raw_ack);
    gtp->htc_coord_rc = gtp_send_cmd(gtp, GTP_CMD_HTC_COORD, &coord_on, 1u, &gtp->htc_coord_ack);
    return (gtp->htc_coord_rc == 0) ? 0 : gtp->htc_coord_rc;
}

static uint16_t gtp_scale_coord(uint32_t v, uint32_t max_v)
{
    if (max_v == 0u) return 0u;
    if (v >= max_v) return 32767u;
    return (uint16_t)((v * 32767u + (max_v / 2u)) / max_v);
}

/*
 * Decode touch packet buffer laid out as:
 *   buf[0..7]             : 8B header (checksum at buf[6..7]),
 *                           buf[0] bit7 = touch event, buf[2] & 0x0F = touch_num (0..10)
 *   buf[8 .. 8+n*8-1]     : n touch records x 8 bytes:
 *                             p[0] >> 4 = tracking id (0..9)
 *                             le16(p+2) = x (0..21360)
 *                             le16(p+4) = y (0..32000)
 *                             le16(p+6) = w
 *   buf[8+n*8 .. 8+n*8+1] : 2B body checksum (when touch_num > 0; if touch_num == 1 and
 *                           (buf[8] & 0x0D) == 1, checksum covers 18B matching brl_event_handler)
 * Returns: 1 if valid touch frame decoded, 0 if non-touch / idle, < 0 on checksum/format error.
 */
static int gtp_decode_touch_buf(const uint8_t *buf, size_t len, uint32_t max_x, uint32_t max_y, GTP_FRAME *out)
{
    if (!buf || !out || len < GTP_TOUCH_FIRST_READ) return -1;
    if (!gtp_checksum_ok(buf, GTP_TOUCH_HEAD_BYTES)) return -2;
    if ((buf[0] & 0x80u) == 0u) return 0;

    uint8_t touch_num = buf[2] & 0x0Fu;
    if (touch_num > GTP_SLOTS) return -3;

    o1_memzero(out, sizeof(*out));
    out->touch_num = touch_num;
    if (touch_num == 0u) return 1;

    size_t body_len = (size_t)touch_num * GTP_TOUCH_POINT_BYTES + 2u;
    /* Stock brl_event_handler (0xd3f0..0xd418): for 1-point stylus/special subtype ((buf[8] & 0x0D) == 1),
     * body checksum covers 18 bytes (buf[8..25]); otherwise covers touch_num * 8 + 2 bytes. */
    size_t csum_len = (touch_num <= 2u && ((buf[8] & 0x0Du) == 0x01u)) ? 18u : body_len;
    if (GTP_TOUCH_HEAD_BYTES + csum_len > len) return -4;
    if (!gtp_checksum_ok(buf + GTP_TOUCH_HEAD_BYTES, csum_len)) {
        /* Fallback: if special 18B failed for touch_num==1, also allow standard 10B checksum */
        if (csum_len == body_len || !gtp_checksum_ok(buf + GTP_TOUCH_HEAD_BYTES, body_len)) {
            return -5;
        }
    }

    for (unsigned i = 0; i < touch_num; ++i) {
        const uint8_t *p = buf + GTP_TOUCH_HEAD_BYTES + (size_t)i * GTP_TOUCH_POINT_BYTES;
        uint8_t id = (uint8_t)(p[0] >> 4);
        if (id >= GTP_SLOTS) continue;
        uint16_t rx = gtp_le16(p + 2u);
        uint16_t ry = gtp_le16(p + 4u);
        uint16_t rw = gtp_le16(p + 6u);
        out->contact[id].down  = 1u;
        out->contact[id].raw_x = rx;
        out->contact[id].raw_y = ry;
        out->contact[id].w     = rw;
        out->contact[id].x     = gtp_scale_coord(rx, max_x);
        out->contact[id].y     = gtp_scale_coord(ry, max_y);
    }
    return 1;
}

static int __attribute__((unused)) gtp_read_and_clear_event(GTP_STATE *gtp, GTP_FRAME *out)
{
    uint32_t addr = gtp->info.touch_data_addr;
    if (addr == 0u) return -1;

    o1_memzero(gtp->touch_buf, GTP_TOUCH_FIRST_READ);
    if (gtp_spi_read(gtp, addr, gtp->touch_buf, GTP_TOUCH_FIRST_READ) != 0) return -2;
    /* Fast idle check: byte 0 == 0 means no new touch/event latched */
    if (gtp->touch_buf[0] == 0u) return 0;

    size_t total_len = GTP_TOUCH_FIRST_READ;
    int rc = 0;
    if (gtp_checksum_ok(gtp->touch_buf, GTP_TOUCH_HEAD_BYTES) && (gtp->touch_buf[0] & 0x80u)) {
        uint8_t touch_num = gtp->touch_buf[2] & 0x0Fu;
        if (touch_num > 2u && touch_num <= GTP_SLOTS) {
            size_t rem = (size_t)touch_num * GTP_TOUCH_POINT_BYTES - 6u;
            if (GTP_TOUCH_FIRST_READ + rem <= sizeof(gtp->touch_buf)) {
                if (gtp_spi_read(gtp, addr + GTP_TOUCH_FIRST_READ,
                                 gtp->touch_buf + GTP_TOUCH_FIRST_READ, rem) == 0) {
                    total_len = GTP_TOUCH_FIRST_READ + rem;
                }
            }
        }
        rc = gtp_decode_touch_buf(gtp->touch_buf, total_len, gtp->info.max_x, gtp->info.max_y, out);
    } else if (gtp->touch_buf[0] != 0u) {
        rc = -3;
    }

    /* Clear event flag register (brl_after_event_handler: write 1B 0x00 to touch_data_addr) */
    uint8_t zero = 0u;
    (void)gtp_spi_write(gtp, addr, &zero, 1u);
    return rc;
}

/* ---------- Goodix 7997F Native THP Raw-Frame Multi-Touch Engine (pure integer, host-testable) ---------- */

static void gtp_thp_init(GTP_THP_STATE *thp, uint8_t rows, uint8_t cols)
{
    o1_memzero(thp, sizeof(*thp));
    if (rows < 10u || rows > GTP_THP_MAX_ROWS || cols < 10u || cols > GTP_THP_MAX_COLS ||
        ((uint32_t)rows * (uint32_t)cols) > GTP_THP_MAX_NODES) {
        rows = GTP_THP_DEF_ROWS;
        cols = GTP_THP_DEF_COLS;
    }
    thp->rows       = rows;
    thp->cols       = cols;
    thp->nodes      = (uint16_t)((uint32_t)rows * (uint32_t)cols);
    thp->mutual_off = GTP_THP_DEF_SUB2_OFF + GTP_THP_SUB_MUTUAL_HDR;
    thp->polarity   = -1; /* Proven on jinghu 7997F: finger touch lowers mutual raw (base - raw > 0) */
}

/*
 * Parse 16-byte Goodix 7997F THP frame header @ frame_data_addr (0x1036C):
 *   hdr[0]      : bit7 = frame ready (0x80)
 *   hdr[1]      : rolling frame sequence counter (0..255)
 *   hdr[3..4]   : total frame length (u16 LE, 9026 = 0x2342 on jinghu)
 *   hdr[10]     : number of TLV sub-blocks (6 on jinghu)
 *   hdr[14..15] : u16 LE byte sum of hdr[0..13]
 */
static int gtp_parse_thp_hdr(const uint8_t hdr[GTP_THP_HDR_LEN], uint16_t *flen_out,
                             uint8_t *nsub_out, uint8_t *seq_out)
{
    if (!hdr) return -1;
    if ((hdr[0] & 0x80u) == 0u) return 0;
    if (!gtp_checksum_ok(hdr, GTP_THP_HDR_LEN)) return -2;
    uint16_t flen = gtp_le16(hdr + 3u);
    uint8_t nsub = hdr[10];
    if (flen < 64u || flen > 16384u || nsub == 0u || nsub > 16u) return -3;
    if (flen_out) *flen_out = flen;
    if (nsub_out) *nsub_out = nsub;
    if (seq_out)  *seq_out  = hdr[1];
    return 1;
}

static int gtp_thp_discover_tlv(GTP_STATE *gtp)
{
    GTP_THP_STATE *thp = &gtp->thp;
    uint32_t faddr = gtp->info.frame_data_addr;
    if (faddr == 0u) return -1;

    uint16_t flen = 0;
    uint8_t nsub = 0, seq = 0;
    int hrc = gtp_parse_thp_hdr(gtp->thp_hdr, &flen, &nsub, &seq);
    if (hrc != 1) return hrc;

    thp->frame_len = flen;
    thp->nsub = nsub;
    thp->tlv_count = 0u;
    uint32_t off = GTP_THP_HDR_LEN;
    uint32_t need_bytes = (uint32_t)thp->nodes * 2u;
    int found_mutual = 0;
    for (unsigned i = 0; i < nsub && i < 16u; ++i) {
        uint8_t sh[4] = { 0, 0, 0, 0 };
        if (gtp_spi_read(gtp, faddr + off, sh, 4u) != 0) break;
        uint16_t slen = gtp_le16(sh + 0u);
        uint16_t stype = gtp_le16(sh + 2u);
        if (slen < 4u || off + (uint32_t)slen > (uint32_t)flen + 16u) break;
        thp->tlv_types[thp->tlv_count] = stype;
        thp->tlv_lens[thp->tlv_count]  = slen;
        thp->tlv_offs[thp->tlv_count]  = (uint16_t)off;
        thp->tlv_count++;
        if (!found_mutual && stype == GTP_THP_SUB_TYPE_MUTUAL && slen >= GTP_THP_SUB_MUTUAL_HDR + need_bytes) {
            thp->mutual_off  = off + GTP_THP_SUB_MUTUAL_HDR;
            thp->mutual_addr = faddr + thp->mutual_off;
            thp->tlv_ready = 1u;
            found_mutual = 1;
        }
        off += (uint32_t)slen;
    }
    if (found_mutual) return 1;
    /* Verified fallback offset for jinghu 7997F (0x1036C + 0x00BA + 12 = 0x10432) */
    thp->mutual_off  = GTP_THP_DEF_SUB2_OFF + GTP_THP_SUB_MUTUAL_HDR;
    thp->mutual_addr = faddr + thp->mutual_off;
    thp->tlv_ready = 1u;
    return 1;
}

typedef struct _GTP_THP_PEAK {
    uint8_t  r;
    uint8_t  c;
    int32_t  val;
} GTP_THP_PEAK;

typedef struct _GTP_THP_BLOB {
    uint16_t x;     /* normalized 0..32767 */
    uint16_t y;     /* normalized 0..32767 */
    uint16_t raw_x; /* 0..21360 */
    uint16_t raw_y; /* 0..32000 */
    int32_t  peak;
    int32_t  wsum;
    uint8_t  pr;
    uint8_t  pc;
    uint8_t  cells;
    uint8_t  on_border;
    uint8_t  matched;
} GTP_THP_BLOB;

/* Pure-integer median of up to 96 int16 samples (insertion sort, 192B stack, zero SIMD) */
static int32_t gtp_median_i16(const int16_t *src, unsigned n)
{
    int16_t tmp[GTP_THP_MAX_COLS];
    if (n == 0u) return 0;
    if (n > GTP_THP_MAX_COLS) n = GTP_THP_MAX_COLS;
    for (unsigned i = 0; i < n; ++i) {
        int16_t v = src[i];
        unsigned j = i;
        while (j > 0u && tmp[j - 1u] > v) {
            tmp[j] = tmp[j - 1u];
            --j;
        }
        tmp[j] = v;
    }
    if (n & 1u) return (int32_t)tmp[n >> 1];
    return ((int32_t)tmp[(n >> 1) - 1u] + (int32_t)tmp[n >> 1]) >> 1;
}

/*
 * Two-pass per-row + per-column median common-mode rejection (AppLcdDenoise equivalent):
 *   - Pass 1 subtracts each row's median across all 76 cols -> eliminates 100% of AMOLED
 *     horizontal scanline interference bands & global/freq-hop DC offsets while preserving
 *     up to 5+ fingers on the same row.
 *   - Pass 2 subtracts each col's median across all 51 rows -> eliminates vertical RX line noise.
 */
static void gtp_thp_subtract_common_mode(GTP_THP_STATE *thp)
{
    uint32_t rows = thp->rows;
    uint32_t cols = thp->cols;
    int16_t col_buf[GTP_THP_MAX_ROWS];

    for (uint32_t r = 0; r < rows; ++r) {
        int16_t *row_ptr = thp->diff_mat + r * cols;
        int32_t med = gtp_median_i16(row_ptr, cols);
        int32_t amed = (med < 0) ? -med : med;
        if (amed > thp->max_row_med) thp->max_row_med = amed;
        if (med != 0) {
            for (uint32_t c = 0; c < cols; ++c) {
                int32_t v = (int32_t)row_ptr[c] - med;
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                row_ptr[c] = (int16_t)v;
            }
        }
    }

    for (uint32_t c = 0; c < cols; ++c) {
        for (uint32_t r = 0; r < rows; ++r) {
            col_buf[r] = thp->diff_mat[r * cols + c];
        }
        int32_t med = gtp_median_i16(col_buf, rows);
        int32_t amed = (med < 0) ? -med : med;
        if (amed > thp->max_col_med) thp->max_col_med = amed;
        if (med != 0) {
            for (uint32_t r = 0; r < rows; ++r) {
                int32_t v = (int32_t)thp->diff_mat[r * cols + c] - med;
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                thp->diff_mat[r * cols + c] = (int16_t)v;
            }
        }
    }
}

/*
 * Process one 51x76 int16 mutual-capacitance matrix into up to 10 tracked touch contacts.
 * Returns: 1 if valid post-calibration frame processed (out populated),
 *          0 if still calibrating / frame skipped,
 *         <0 if corrupt raw matrix rejected.
 */
static int gtp_thp_process_matrix(GTP_THP_STATE *thp, const int16_t *raw,
                                  uint32_t max_x, uint32_t max_y, GTP_FRAME *out)
{
    if (!thp || !raw || !out || thp->nodes == 0u) return -1;
    uint32_t n = thp->nodes;
    uint32_t rows = thp->rows;
    uint32_t cols = thp->cols;

    /* 1. Strict per-cell sanity check: reject ANY torn/zeroed/0xFFFF SPI burst before it can
     *    poison calibration or HID output (healthy resting panel is ~9700..10150). */
    int64_t sum_all = 0;
    int32_t rmin = 32767, rmax = -32768;
    for (uint32_t i = 0; i < n; ++i) {
        int32_t v = (int32_t)raw[i];
        sum_all += v;
        if (v < rmin) rmin = v;
        if (v > rmax) rmax = v;
    }
    int32_t avg = (int32_t)(sum_all / (int64_t)n);
    if (avg < 4000 || avg > 24000 || rmin < 3000 || rmax > 25000 || rmin == rmax) {
        thp->bad_raw_cnt++;
        return -2;
    }

    /* 2. Startup baseline calibration (skip 2 frames, average 8 frames, measure 2 post-CM noise frames) */
    if (!thp->calibrated) {
        uint16_t cf = thp->cal_frames++;
        if (cf < 2u) {
            return 0;
        }
        if (cf < 10u) {
            for (uint32_t i = 0; i < n; ++i) {
                thp->base_q4[i] += (int32_t)raw[i];
            }
            if (cf == 9u) {
                int64_t bsum = 0;
                int32_t bmin = 32767, bmax = -32768;
                for (uint32_t i = 0; i < n; ++i) {
                    int32_t b = thp->base_q4[i] >> 3; /* sum of 8 frames / 8 */
                    thp->base_q4[i] = thp->base_q4[i] << 1; /* (sum / 8) * 16 == sum * 2 */
                    bsum += b;
                    if (b < bmin) bmin = b;
                    if (b > bmax) bmax = b;
                }
                thp->base_avg = (int32_t)(bsum / (int64_t)n);
                thp->base_min = bmin;
                thp->base_max = bmax;
            }
            return 0;
        }
        /* Post-CM noise estimation frames 10..11 */
        for (uint32_t i = 0; i < n; ++i) {
            int32_t d = (thp->base_q4[i] >> 4) - (int32_t)raw[i];
            if (d > 32767) d = 32767;
            if (d < -32768) d = -32768;
            thp->diff_mat[i] = (int16_t)d;
        }
        gtp_thp_subtract_common_mode(thp);
        for (uint32_t i = 0; i < n; ++i) {
            int32_t d = (int32_t)thp->diff_mat[i];
            if (d < 0) d = -d;
            if (d > thp->cal_noise_max) thp->cal_noise_max = d;
        }
        if (cf >= 11u) {
            thp->calibrated = 1u;
        }
        return 0;
    }

    /* 3. Compute raw delta, reject impossible excursions, apply physical polarity (diff = base - raw),
     *    and run two-pass per-row + per-col median common-mode rejection. */
    int32_t raw_max_pos = 0, raw_max_neg = 0;
    for (uint32_t i = 0; i < n; ++i) {
        int32_t d = (int32_t)raw[i] - (thp->base_q4[i] >> 4);
        if (d > raw_max_pos) raw_max_pos = d;
        if (-d > raw_max_neg) raw_max_neg = -d;
        int32_t sig = (thp->polarity < 0) ? -d : d;
        if (sig > 32767) sig = 32767;
        if (sig < -32768) sig = -32768;
        thp->diff_mat[i] = (int16_t)sig;
    }
    if (raw_max_pos > 4500 || raw_max_neg > 4500) {
        thp->bad_raw_cnt++;
        return -3;
    }
    if (raw_max_pos > thp->seen_max_pos) thp->seen_max_pos = raw_max_pos;
    if (raw_max_neg > thp->seen_max_neg) thp->seen_max_neg = raw_max_neg;

    gtp_thp_subtract_common_mode(thp);

    int32_t max_sig = 0, min_sig = 0;
    for (uint32_t i = 0; i < n; ++i) {
        int32_t v = (int32_t)thp->diff_mat[i];
        if (v > max_sig) max_sig = v;
        if (v < min_sig) min_sig = v;
    }

    /* Boot 127: Prevent transient dock/removal spikes from permanently poisoning cal_noise_max
     * (was stuck at 189 -> noise_floor=75 -> peak_down_thd=450, cell_thd=112 forever, killing
     * bottom Dock taps and Focus Pen!). When idle with dock TX off, smoothly decay cal_noise_max
     * toward observed quiet panel noise (~25..38) and cap non-dock noise_floor at 42. */
    if (thp->dock_tx_active == 0u && max_sig < 180 && min_sig > -180) {
        int32_t obs = (max_sig > -min_sig) ? max_sig : -min_sig;
        if (obs < 20) obs = 20;
        if (obs < thp->cal_noise_max) {
            thp->cal_noise_max -= (thp->cal_noise_max - obs + 7) >> 3;
        } else if (obs > thp->cal_noise_max && obs <= 48) {
            thp->cal_noise_max += 1;
        }
    }

    int32_t noise_floor = thp->cal_noise_max;
    if (noise_floor < 20) noise_floor = 20;
    if (thp->dock_tx_active == 0u) {
        if (noise_floor > 42) noise_floor = 42;
    } else {
        if (noise_floor > 65) noise_floor = 65;
    }
    int32_t peak_down_thd = noise_floor * 6;
    if (peak_down_thd < 250) peak_down_thd = 250;
    if (thp->dock_tx_active != 0u) {
        /* Boot 127: During SC9625 125 kHz Qi pen charging, use moderate threshold (460) +
         * 3-frame spatial persistence debounce instead of a massive 1360 top-7-row kill-zone!
         * Real fingers persist >= 6 frames everywhere (including top Menu Bar & bottom Dock),
         * while random 1-frame Qi EMI spikes are 100% filtered out! */
        peak_down_thd = noise_floor * 7;
        if (peak_down_thd < 460) peak_down_thd = 460;
    }
    int32_t peak_hold_thd = (peak_down_thd * 11) / 20;
    if (peak_hold_thd < 150) peak_hold_thd = 150;
    int32_t cell_thd = (noise_floor * 3) / 2;
    if (cell_thd < 55) cell_thd = 55;
    if (thp->dock_tx_active == 0u && cell_thd > 70) cell_thd = 70;

    /* 4. Safe delayed recovery ONLY for sustained opposite-sign depressions (boot-on-touch lift) */
    if (max_sig < 100 && min_sig <= -180) {
        if (thp->neg_hold_frames < 1000u) thp->neg_hold_frames++;
        if (thp->neg_hold_frames >= 15u) {
            for (uint32_t i = 0; i < n; ++i) {
                if (thp->diff_mat[i] <= -160) {
                    int32_t d_raw = (int32_t)raw[i] - (thp->base_q4[i] >> 4);
                    thp->base_q4[i] += (d_raw >> 1);
                }
            }
        }
    } else {
        thp->neg_hold_frames = 0u;
    }

    /* 5. Find local maxima >= peak_hold_thd across the 51x76 grid */
    GTP_THP_PEAK cands[32];
    unsigned ncands = 0;
    if (max_sig >= peak_hold_thd) {
        for (uint32_t r = 0; r < rows; ++r) {
            uint32_t r0 = (r > 0u) ? (r - 1u) : 0u;
            uint32_t r1 = (r + 1u < rows) ? (r + 1u) : (rows - 1u);
            for (uint32_t c = 0; c < cols; ++c) {
                uint32_t idx = r * cols + c;
                int32_t v = (int32_t)thp->diff_mat[idx];
                if (v < peak_hold_thd) continue;
                uint32_t c0 = (c > 0u) ? (c - 1u) : 0u;
                uint32_t c1 = (c + 1u < cols) ? (c + 1u) : (cols - 1u);
                int is_max = 1;
                for (uint32_t nr = r0; nr <= r1 && is_max; ++nr) {
                    for (uint32_t nc = c0; nc <= c1; ++nc) {
                        uint32_t nidx = nr * cols + nc;
                        if (nidx == idx) continue;
                        int32_t nv = (int32_t)thp->diff_mat[nidx];
                        if (nv > v || (nv == v && nidx < idx)) {
                            is_max = 0;
                            break;
                        }
                    }
                }
                if (!is_max) continue;
                if (ncands < 32u) {
                    cands[ncands].r = (uint8_t)r;
                    cands[ncands].c = (uint8_t)c;
                    cands[ncands].val = v;
                    ncands++;
                } else {
                    unsigned min_k = 0;
                    for (unsigned k = 1u; k < 32u; ++k) {
                        if (cands[k].val < cands[min_k].val) min_k = k;
                    }
                    if (v > cands[min_k].val) {
                        cands[min_k].r = (uint8_t)r;
                        cands[min_k].c = (uint8_t)c;
                        cands[min_k].val = v;
                    }
                }
            }
        }
    }

    /* Sort candidate peaks descending by amplitude */
    for (unsigned i = 0; i < ncands; ++i) {
        for (unsigned j = i + 1u; j < ncands; ++j) {
            if (cands[j].val > cands[i].val) {
                GTP_THP_PEAK tmp = cands[i];
                cands[i] = cands[j];
                cands[j] = tmp;
            }
        }
    }

    /* Non-maximum suppression: minimum 3-cell (~11.6 mm) center spacing between distinct fingers */
    GTP_THP_PEAK kept[GTP_SLOTS];
    unsigned nkept = 0;
    for (unsigned i = 0; i < ncands && nkept < GTP_SLOTS; ++i) {
        int too_close = 0;
        for (unsigned k = 0; k < nkept; ++k) {
            int32_t dr = (int32_t)cands[i].r - (int32_t)kept[k].r;
            int32_t dc = (int32_t)cands[i].c - (int32_t)kept[k].c;
            if (dr * dr + dc * dc < 9) {
                too_close = 1;
                break;
            }
        }
        if (!too_close) kept[nkept++] = cands[i];
    }

    /* 6. Compute Voronoi-partitioned 5x5 sub-pixel weighted centroids (pure integer Q8)
     *    with C0 continuous soft-thresholding (weff = w - wmin) to eliminate perimeter snap jitter,
     *    and uniform physical 51x76 electrode center mapping (localized edge reach on outer 1.2 cells). */
    GTP_THP_BLOB blobs[GTP_SLOTS];
    unsigned nblobs = 0;
    uint8_t row_blob_cnt[GTP_THP_MAX_ROWS];
    o1_memzero(row_blob_cnt, sizeof(row_blob_cnt));
    const int32_t edge_zone_q8 = 307; /* 1.20 cells */
    const int32_t row_max_q8   = (int32_t)(rows - 1u) * 256;
    const int32_t col_max_q8   = (int32_t)(cols - 1u) * 256;
    const int32_t row_full_q8  = (int32_t)rows * 256;
    const int32_t col_full_q8  = (int32_t)cols * 256;

    for (unsigned k = 0; k < nkept; ++k) {
        int32_t pr = (int32_t)kept[k].r;
        int32_t pc = (int32_t)kept[k].c;
        /* Boot 127: During SC9625 magnetic pen charging (rot=3 maps high rows to top-bezel coil),
         * only guard the immediate 2-row bezel edge (rows-2..rows-1, ~8mm next to coil) instead of
         * killing the top 7 rows (14% of the screen!) so the macOS Menu Bar remains fully clickable. */
        if (thp->dock_tx_active != 0u && pr >= (int32_t)rows - 2 &&
            kept[k].val < 720) {
            thp->edge_reject_cnt++;
            continue;
        }
        int32_t wmin = kept[k].val / 5;
        if (wmin < cell_thd) wmin = cell_thd;

        int32_t r0 = (pr > 2) ? (pr - 2) : 0;
        int32_t r1 = (pr + 2 < (int32_t)rows) ? (pr + 2) : ((int32_t)rows - 1);
        int32_t c0 = (pc > 2) ? (pc - 2) : 0;
        int32_t c1 = (pc + 2 < (int32_t)cols) ? (pc + 2) : ((int32_t)cols - 1);

        int64_t raw_wsum = 0, eff_wsum = 0, rsum = 0, csum = 0, inner_wsum = 0;
        uint8_t cells = 0;
        uint8_t raw_cells = 0;
        uint8_t inner_cells = 0;
        for (int32_t r = r0; r <= r1; ++r) {
            for (int32_t c = c0; c <= c1; ++c) {
                int32_t w = (int32_t)thp->diff_mat[(uint32_t)r * cols + (uint32_t)c];
                if (w < wmin) continue;
                if (raw_cells < 255u) raw_cells++;
                /* Voronoi split: exclude cells strictly closer to another surviving peak */
                int32_t dself = (r - pr) * (r - pr) + (c - pc) * (c - pc);
                int closer_other = 0;
                for (unsigned j = 0; j < nkept; ++j) {
                    if (j == k) continue;
                    int32_t dr = r - (int32_t)kept[j].r;
                    int32_t dc = c - (int32_t)kept[j].c;
                    if (dr * dr + dc * dc < dself) {
                        closer_other = 1;
                        break;
                    }
                }
                if (closer_other) continue;
                int32_t weff = w - wmin;
                raw_wsum += w;
                if (weff > 0) {
                    eff_wsum += weff;
                    rsum += (int64_t)r * weff;
                    csum += (int64_t)c * weff;
                }
                if (cells < 255u) cells++;
                if (r > 0 && r + 1 < (int32_t)rows && c > 0 && c + 1 < (int32_t)cols) {
                    inner_wsum += w;
                    if (inner_cells < 255u) inner_cells++;
                }
            }
        }
        /* Reject single-pixel impulse spikes AND oversized palm/bezel contacts.
         * Boot 127: On the outer border (top Menu Bar / bottom Dock), half the fingertip sits off
         * the glass so check direct interior-neighbor bleed (>= 25) in diff_mat instead of demanding
         * inner_cells >= wmin (which rejected 656 real Dock/Menu Bar taps!). */
        uint8_t on_border = (pr == 0 || pr + 1 == (int32_t)rows ||
                             pc == 0 || pc + 1 == (int32_t)cols) ? 1u : 0u;
        int32_t inner_nb = 0;
        if (on_border) {
            int32_t ir = (pr == 0) ? 1 : ((pr + 1 == (int32_t)rows) ? ((int32_t)rows - 2) : pr);
            int32_t ic = (pc == 0) ? 1 : ((pc + 1 == (int32_t)cols) ? ((int32_t)cols - 2) : pc);
            int32_t v0 = (int32_t)thp->diff_mat[(uint32_t)ir * cols + (uint32_t)ic];
            if (v0 > inner_nb) inner_nb = v0;
            if (ir > 0 && (int32_t)thp->diff_mat[(uint32_t)(ir - 1) * cols + (uint32_t)ic] > inner_nb && (pr != 0))
                inner_nb = (int32_t)thp->diff_mat[(uint32_t)(ir - 1) * cols + (uint32_t)ic];
            if (ic > 0 && (int32_t)thp->diff_mat[(uint32_t)ir * cols + (uint32_t)(ic - 1)] > inner_nb)
                inner_nb = (int32_t)thp->diff_mat[(uint32_t)ir * cols + (uint32_t)(ic - 1)];
            if (ic + 1 < (int32_t)cols && (int32_t)thp->diff_mat[(uint32_t)ir * cols + (uint32_t)(ic + 1)] > inner_nb)
                inner_nb = (int32_t)thp->diff_mat[(uint32_t)ir * cols + (uint32_t)(ic + 1)];
            if (inner_nb < 25) {
                thp->edge_reject_cnt++;
                continue;
            }
        }
        const uint8_t min_cells = on_border ? 1u : 2u;
        const int32_t min_raw_sum = on_border ? 220 : 300;
        if (cells < min_cells || cells > 18u || raw_cells > 16u || raw_wsum < min_raw_sum || eff_wsum <= 0) continue;

        /* Connected-component palm rejection at >= max(cell_thd, peak/3): a real fingertip
         * covers ~4..9 cells at 1/3 peak; >= 20 connected cells is a palm/edge rest. */
        {
            int32_t palm_thd = kept[k].val / 3;
            if (palm_thd < cell_thd) palm_thd = cell_thd;
            uint16_t qbuf[24];
            uint8_t qn = 0, qh = 0;
            qbuf[qn++] = (uint16_t)((uint32_t)pr * cols + (uint32_t)pc);
            while (qh < qn && qn < 20u) {
                uint16_t cur = qbuf[qh++];
                uint32_t cr = cur / cols, cc = cur % cols;
                static const int8_t drc[4][2] = { {-1,0}, {1,0}, {0,-1}, {0,1} };
                for (unsigned d = 0; d < 4u && qn < 20u; ++d) {
                    int32_t nr = (int32_t)cr + drc[d][0];
                    int32_t nc = (int32_t)cc + drc[d][1];
                    if (nr < 0 || nr >= (int32_t)rows || nc < 0 || nc >= (int32_t)cols) continue;
                    uint16_t nidx = (uint16_t)((uint32_t)nr * cols + (uint32_t)nc);
                    if ((int32_t)thp->diff_mat[nidx] < palm_thd) continue;
                    int seen = 0;
                    for (uint8_t s = 0; s < qn; ++s) {
                        if (qbuf[s] == nidx) { seen = 1; break; }
                    }
                    if (!seen) qbuf[qn++] = nidx;
                }
            }
            if (qn >= 20u) continue;
        }

        int32_t row_q8 = (int32_t)((rsum << 8) / eff_wsum);
        int32_t col_q8 = (int32_t)((csum << 8) / eff_wsum);
        int32_t u_row_q8;
        if (row_q8 < edge_zone_q8) {
            u_row_q8 = (row_q8 * (edge_zone_q8 + 128)) / edge_zone_q8;
        } else if (row_q8 > row_max_q8 - edge_zone_q8) {
            int32_t d = row_max_q8 - row_q8;
            u_row_q8 = row_full_q8 - (d * (edge_zone_q8 + 128)) / edge_zone_q8;
        } else {
            u_row_q8 = row_q8 + 128;
        }
        int32_t u_col_q8;
        if (col_q8 < edge_zone_q8) {
            u_col_q8 = (col_q8 * (edge_zone_q8 + 128)) / edge_zone_q8;
        } else if (col_q8 > col_max_q8 - edge_zone_q8) {
            int32_t d = col_max_q8 - col_q8;
            u_col_q8 = col_full_q8 - (d * (edge_zone_q8 + 128)) / edge_zone_q8;
        } else {
            u_col_q8 = col_q8 + 128;
        }
        int32_t rx = (int32_t)(((int64_t)u_row_q8 * (int64_t)max_x + (row_full_q8 / 2)) / row_full_q8);
        int32_t ry = (int32_t)(((int64_t)u_col_q8 * (int64_t)max_y + (col_full_q8 / 2)) / col_full_q8);
        if (rx < 0) rx = 0;
        if (rx > (int32_t)max_x) rx = (int32_t)max_x;
        if (ry < 0) ry = 0;
        if (ry > (int32_t)max_y) ry = (int32_t)max_y;

        blobs[nblobs].raw_x   = (uint16_t)rx;
        blobs[nblobs].raw_y   = (uint16_t)ry;
        blobs[nblobs].x       = gtp_scale_coord((uint32_t)rx, max_x);
        blobs[nblobs].y       = gtp_scale_coord((uint32_t)ry, max_y);
        blobs[nblobs].peak    = kept[k].val;
        blobs[nblobs].wsum    = (int32_t)((raw_wsum > 0x7FFFFFFFLL) ? 0x7FFFFFFFLL : raw_wsum);
        blobs[nblobs].pr        = kept[k].r;
        blobs[nblobs].pc        = kept[k].c;
        blobs[nblobs].cells     = cells;
        blobs[nblobs].on_border = on_border;
        blobs[nblobs].matched   = 0u;
        if (kept[k].r < GTP_THP_MAX_ROWS) row_blob_cnt[kept[k].r]++;
        nblobs++;
    }

    /* Same-row burst guard: 5+ distinct peaks aligned on one exact TX row = residual line burst;
     * Boot 126: During active SC9625 Qi charging, 4+ simultaneous multi-panel blobs = Qi EMI burst! */
    if (thp->dock_tx_active != 0u && nblobs >= 4u) {
        thp->line_burst_cnt++;
        return 0;
    }
    for (uint32_t r = 0; r < rows; ++r) {
        if (row_blob_cnt[r] >= 5u) {
            thp->line_burst_cnt++;
            return 0;
        }
    }

    /* 7. Nearest-neighbor slot tracking with 2-frame contact-down debounce & jitter smoothing:
     *    slot_active[s]: 0=free, 1=candidate (1st frame, suppressed; triggers 120Hz fast-path), 2=active (>=2 frames, emitted). */
    uint8_t next_state[GTP_SLOTS];
    o1_memzero(next_state, sizeof(next_state));

    /* Phase A: match existing candidate(1) or active(2) slots to nearest valid blob */
    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
        if (thp->slot_active[s] == 0u) continue;
        int best_b = -1;
        int64_t best_d2 = 2500LL * 2500LL;
        for (unsigned b = 0; b < nblobs; ++b) {
            if (blobs[b].matched) continue;
            int64_t dx = (int64_t)blobs[b].x - (int64_t)thp->slot_x[s];
            int64_t dy = (int64_t)blobs[b].y - (int64_t)thp->slot_y[s];
            int64_t d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best_b = (int)b;
            }
        }
        if (best_b >= 0) {
            blobs[best_b].matched = 1u;
            uint8_t prev_st = thp->slot_active[s];
            if (prev_st < 2u) {
                /* Boot 127: On the top Menu Bar / bottom Dock border, half the fingertip sits off the glass
                 * so raw_wsum/cells are naturally smaller — allow clean 1-cell+bleed border taps!
                 * During magnetic dock Qi charging, require 3 consecutive steady frames (spatial persistence)
                 * to reject 100% of 1-frame 125 kHz Qi EMI spikes while keeping top & bottom clickable! */
                int32_t req_pk = blobs[best_b].on_border ? ((peak_down_thd * 85) / 100) : peak_down_thd;
                int32_t req_sum = (thp->dock_tx_active != 0u)
                                  ? (blobs[best_b].on_border ? 420 : 680)
                                  : (blobs[best_b].on_border ? 260 : 480);
                uint8_t req_cells = blobs[best_b].on_border ? 1u : 2u;
                if (blobs[best_b].peak < req_pk || blobs[best_b].wsum < req_sum ||
                    blobs[best_b].cells < req_cells || blobs[best_b].cells > 16u) {
                    continue;
                }
                if (thp->slot_cand_frames[s] < 255u) thp->slot_cand_frames[s]++;
                const uint8_t need_frames = (thp->dock_tx_active != 0u) ? 3u : 1u;
                if (thp->slot_cand_frames[s] < need_frames) {
                    next_state[s] = 1u;
                    thp->slot_x[s] = blobs[best_b].x;
                    thp->slot_y[s] = blobs[best_b].y;
                    thp->slot_raw_x[s] = blobs[best_b].raw_x;
                    thp->slot_raw_y[s] = blobs[best_b].raw_y;
                    continue;
                }
                next_state[s] = 2u;
                thp->slot_cand_frames[s] = 0u;
                thp->slot_anchor_x[s] = blobs[best_b].x;
                thp->slot_anchor_y[s] = blobs[best_b].y;
                thp->slot_still_frames[s] = 0u;
                thp->slot_moving[s] = 0u;
                thp->slot_fx_q4[s] = (int32_t)blobs[best_b].x << 4;
                thp->slot_fy_q4[s] = (int32_t)blobs[best_b].y << 4;
            } else {
                next_state[s] = 2u;
            }
            uint16_t nx = blobs[best_b].x;
            uint16_t ny = blobs[best_b].y;
            if (prev_st == 2u) {
                /* Velocity-adaptive integer Q4 EMA (1-Euro principle) + touchdown lock hysteresis:
                 *   - Stationary touchdown lock holds rock-solid within 34 norm units (~1.66 pt) so taps never drift.
                 *   - Once dragging, sub-14-unit (<0.68 pt) micro-jitter is frozen, slow drags use 25% alpha
                 *     (eliminating 60-120 Hz window-drag shaking), and fast flicks pass through with zero lag. */
                int32_t raw_dx = (int32_t)nx - (int32_t)thp->slot_x[s];
                int32_t raw_dy = (int32_t)ny - (int32_t)thp->slot_y[s];
                int64_t raw_d2 = (int64_t)raw_dx * raw_dx + (int64_t)raw_dy * raw_dy;
                if (thp->slot_moving[s] == 0u) {
                    if (raw_d2 < 34LL * 34LL) {
                        nx = thp->slot_x[s];
                        ny = thp->slot_y[s];
                    } else {
                        thp->slot_moving[s] = 1u;
                        thp->slot_fx_q4[s] = (int32_t)thp->slot_x[s] << 4;
                        thp->slot_fy_q4[s] = (int32_t)thp->slot_y[s] << 4;
                    }
                }
                if (thp->slot_moving[s] != 0u) {
                    if (raw_d2 < 14LL * 14LL) {
                        nx = thp->slot_x[s];
                        ny = thp->slot_y[s];
                        thp->slot_fx_q4[s] = (int32_t)nx << 4;
                        thp->slot_fy_q4[s] = (int32_t)ny << 4;
                        if (raw_d2 < 8LL * 8LL) {
                            thp->slot_moving[s] = 0u;
                        }
                    } else {
                        int32_t alpha;
                        if (raw_d2 < 90LL * 90LL)        alpha = 4;  /* 25% slow drag */
                        else if (raw_d2 < 240LL * 240LL) alpha = 8;  /* 50% medium drag */
                        else if (raw_d2 < 520LL * 520LL) alpha = 12; /* 75% fast drag */
                        else                             alpha = 16; /* 100% flick */
                        int32_t tx_q4 = (int32_t)nx << 4;
                        int32_t ty_q4 = (int32_t)ny << 4;
                        int32_t ex = tx_q4 - thp->slot_fx_q4[s];
                        int32_t ey = ty_q4 - thp->slot_fy_q4[s];
                        thp->slot_fx_q4[s] += (ex >= 0) ? ((alpha * ex + 8) >> 4) : -((alpha * (-ex) + 8) >> 4);
                        thp->slot_fy_q4[s] += (ey >= 0) ? ((alpha * ey + 8) >> 4) : -((alpha * (-ey) + 8) >> 4);
                        int32_t ox = (thp->slot_fx_q4[s] + 8) >> 4;
                        int32_t oy = (thp->slot_fy_q4[s] + 8) >> 4;
                        if (ox < 0) ox = 0;
                        if (ox > 32767) ox = 32767;
                        if (oy < 0) oy = 0;
                        if (oy > 32767) oy = 32767;
                        nx = (uint16_t)ox;
                        ny = (uint16_t)oy;
                    }
                }
                int32_t adx = (int32_t)nx - (int32_t)thp->slot_anchor_x[s];
                int32_t ady = (int32_t)ny - (int32_t)thp->slot_anchor_y[s];
                if (adx < 0) adx = -adx;
                if (ady < 0) ady = -ady;
                if (adx > 260 || ady > 260) {
                    thp->slot_anchor_x[s] = nx;
                    thp->slot_anchor_y[s] = ny;
                    thp->slot_still_frames[s] = 0u;
                } else if (thp->slot_still_frames[s] < 65000u) {
                    thp->slot_still_frames[s]++;
                }
                /* Stuck-ghost watchdog: any motionless contact (especially near bezel border) that
                 * persists without movement is absorbed into baseline and cleanly lifted. */
                uint8_t near_border = (blobs[best_b].pr <= 1u || blobs[best_b].pr + 2u >= rows ||
                                       blobs[best_b].pc <= 1u || blobs[best_b].pc + 2u >= cols) ? 1u : 0u;
                uint16_t still_lim = near_border ? ((blobs[best_b].peak < 900) ? 150u : 360u) : 720u;
                if (thp->slot_still_frames[s] >= still_lim) {
                    int32_t br0 = (int32_t)blobs[best_b].pr - 3; if (br0 < 0) br0 = 0;
                    int32_t br1 = (int32_t)blobs[best_b].pr + 3; if (br1 >= (int32_t)rows) br1 = (int32_t)rows - 1;
                    int32_t bc0 = (int32_t)blobs[best_b].pc - 3; if (bc0 < 0) bc0 = 0;
                    int32_t bc1 = (int32_t)blobs[best_b].pc + 3; if (bc1 >= (int32_t)cols) bc1 = (int32_t)cols - 1;
                    for (int32_t rr = br0; rr <= br1; ++rr) {
                        for (int32_t cc = bc0; cc <= bc1; ++cc) {
                            uint32_t bidx = (uint32_t)rr * cols + (uint32_t)cc;
                            thp->base_q4[bidx] = (int32_t)raw[bidx] << 4;
                        }
                    }
                    thp->slot_still_frames[s] = 0u;
                    thp->stuck_release_cnt++;
                    next_state[s] = 0u;
                    continue;
                }
            }
            thp->slot_x[s]     = nx;
            thp->slot_y[s]     = ny;
            thp->slot_raw_x[s] = blobs[best_b].raw_x;
            thp->slot_raw_y[s] = blobs[best_b].raw_y;
            thp->slot_w[s]     = (uint16_t)((blobs[best_b].peak > 65535) ? 65535 : blobs[best_b].peak);
            thp->slot_peak[s]  = blobs[best_b].peak;
            thp->slot_sum[s]   = blobs[best_b].wsum;
            thp->slot_pr[s]    = blobs[best_b].pr;
            thp->slot_pc[s]    = blobs[best_b].pc;
        }
    }

    /* Phase B: assign unmatched blobs:
     *   - Unmistakable clean interior fingertip (peak >= max(600, peak_down_thd*2), wsum >= 1200, 3..14 cells)
     *     promotes IMMEDIATELY to ACTIVE(2) for zero-lag taps!
     *   - Border contacts ALWAYS enter CANDIDATE(1) for 2-frame confirmation & require higher threshold.
     *   - Lighter touches (>= peak_down_thd, wsum >= 550, 2..16 cells) enter CANDIDATE(1) for 1-frame (~8ms) debounce. */
    int32_t instant_peak_thd = peak_down_thd * 2;
    if (instant_peak_thd < 600) instant_peak_thd = 600;
    for (unsigned b = 0; b < nblobs; ++b) {
        if (blobs[b].matched) continue;
        /* Boot 127: Match Phase A relaxed border thresholds (Phase B previously still required
         * peak >= 1.25x & wsum >= 750 & cells >= 2 on border, blocking bottom Dock / top Menu Bar!). */
        int32_t req_pk = blobs[b].on_border ? ((peak_down_thd * 85) / 100) : peak_down_thd;
        int32_t req_sum = (thp->dock_tx_active != 0u)
                          ? (blobs[b].on_border ? 420 : 680)
                          : (blobs[b].on_border ? 260 : 480);
        uint8_t req_cells = blobs[b].on_border ? 1u : 2u;
        if (blobs[b].peak < req_pk || blobs[b].wsum < req_sum ||
            blobs[b].cells < req_cells || blobs[b].cells > 16u) continue;
        uint8_t init_st = (!blobs[b].on_border && thp->dock_tx_active == 0u &&
                           blobs[b].peak >= instant_peak_thd && blobs[b].wsum >= 1200 &&
                           blobs[b].cells >= 3u && blobs[b].cells <= 14u) ? 2u : 1u;
        for (unsigned s = 0; s < GTP_SLOTS; ++s) {
            if (next_state[s] == 0u) {
                next_state[s]             = init_st;
                thp->slot_cand_frames[s]  = 0u;
                thp->slot_x[s]            = blobs[b].x;
                thp->slot_y[s]            = blobs[b].y;
                thp->slot_moving[s]       = 0u;
                thp->slot_fx_q4[s]        = (int32_t)blobs[b].x << 4;
                thp->slot_fy_q4[s]        = (int32_t)blobs[b].y << 4;
                thp->slot_anchor_x[s]     = blobs[b].x;
                thp->slot_anchor_y[s]     = blobs[b].y;
                thp->slot_still_frames[s] = 0u;
                thp->slot_raw_x[s]        = blobs[b].raw_x;
                thp->slot_raw_y[s]        = blobs[b].raw_y;
                thp->slot_w[s]            = (uint16_t)((blobs[b].peak > 65535) ? 65535 : blobs[b].peak);
                thp->slot_peak[s]         = blobs[b].peak;
                thp->slot_sum[s]          = blobs[b].wsum;
                thp->slot_pr[s]           = blobs[b].pr;
                thp->slot_pc[s]           = blobs[b].pc;
                blobs[b].matched          = 1u;
                break;
            }
        }
    }

    o1_memzero(out, sizeof(*out));
    uint8_t active_cnt = 0;
    uint8_t cand_cnt = 0;
    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
        thp->slot_active[s] = next_state[s];
        if (next_state[s] == 2u) {
            out->contact[s].down  = 1u;
            out->contact[s].x     = thp->slot_x[s];
            out->contact[s].y     = thp->slot_y[s];
            out->contact[s].raw_x = thp->slot_raw_x[s];
            out->contact[s].raw_y = thp->slot_raw_y[s];
            out->contact[s].w     = thp->slot_w[s];
            active_cnt++;
        } else if (next_state[s] != 0u) {
            cand_cnt++;
        }
    }
    thp->cand_active = (cand_cnt > 0u) ? 1u : 0u;
    out->touch_num = active_cnt;

    /* 8. Continuously adapt baseline:
     *    - When idle (no active or candidate finger): full-panel tracking, including rejected 1D border
     *      drift and sub-threshold thermal / USB-C grounding shifts after 20 quiet frames.
     *    - Even while touching: gently track untouched cells (>3 cells from any active/candidate finger)
     *      every 4th frame so bezel/thermal drift never builds up during long drags! */
    if (active_cnt == 0u && cand_cnt == 0u && thp->ble_pen_active == 0u) {
        if (thp->idle_quiet_frames < 1000u) thp->idle_quiet_frames++;
        if (max_sig < 90 && min_sig > -90 && raw_max_pos < 100 && raw_max_neg < 100) {
            for (uint32_t i = 0; i < n; ++i) {
                int32_t d_raw = (int32_t)raw[i] - (thp->base_q4[i] >> 4);
                if (d_raw > -90 && d_raw < 90) {
                    int32_t step = (d_raw > 0) ? ((d_raw + 3) >> 2) : -(((-d_raw) + 3) >> 2);
                    thp->base_q4[i] += step;
                }
            }
        } else if (thp->idle_quiet_frames >= 20u) {
            /* Re-center cleanly after global DC shift, thermal drift, or rejected 1D bezel/border drift */
            for (uint32_t r = 0; r < rows; ++r) {
                int is_border_r = (r == 0u || r + 1u == rows);
                for (uint32_t c = 0; c < cols; ++c) {
                    uint32_t i = r * cols + c;
                    int32_t sig_i = (int32_t)thp->diff_mat[i];
                    int32_t lim = (is_border_r || c == 0u || c + 1u == cols) ? (peak_down_thd * 3) : peak_down_thd;
                    if (sig_i > -lim && sig_i < lim) {
                        int32_t d_raw = (int32_t)raw[i] - (thp->base_q4[i] >> 4);
                        int32_t step = d_raw >> 3;
                        if (step == 0 && d_raw != 0) step = (d_raw > 0) ? 1 : -1;
                        if (step > 32) step = 32;
                        if (step < -32) step = -32;
                        thp->base_q4[i] += step;
                    }
                }
            }
        }
    } else {
        thp->idle_quiet_frames = 0u;
        if (thp->ble_pen_active == 0u && (thp->good_frames & 3u) == 0u) {
            for (uint32_t r = 0; r < rows; ++r) {
                for (uint32_t c = 0; c < cols; ++c) {
                    int masked = 0;
                    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
                        if (next_state[s] == 0u) continue;
                        int32_t dr = (int32_t)r - (int32_t)thp->slot_pr[s];
                        int32_t dc = (int32_t)c - (int32_t)thp->slot_pc[s];
                        if (dr >= -3 && dr <= 3 && dc >= -3 && dc <= 3) {
                            masked = 1;
                            break;
                        }
                    }
                    if (masked) continue;
                    uint32_t i = r * cols + c;
                    int32_t sig_i = (int32_t)thp->diff_mat[i];
                    if (sig_i > -peak_down_thd && sig_i < peak_down_thd) {
                        int32_t d_raw = (int32_t)raw[i] - (thp->base_q4[i] >> 4);
                        int32_t step = d_raw >> 4;
                        if (step > 16) step = 16;
                        if (step < -16) step = -16;
                        thp->base_q4[i] += step;
                    }
                }
            }
        }
    }

    thp->good_frames++;
    return 1;
}

/*
 * wait_mode:
 *   2 = force-clear aging latched frame, then wait for brand-new 0x80 edge (idle / slow SPI)
 *   1 = do NOT discard already-cleared/fresh frame; poll until 0x80 rises (120Hz zero-lag drag!)
 *   0 = non-blocking immediate read
 */
static int gtp_thp_read_and_process(GTP_STATE *gtp, GTP_FRAME *out, int wait_mode)
{
    uint32_t faddr = gtp->info.frame_data_addr;
    if (faddr == 0u) return -1;

    if (wait_mode == 2) {
        /* Clear any aging latched frame and wait for the brand-new 0x80 edge with 1ms sleep */
        uint8_t zero = 0u;
        (void)gtp_spi_write(gtp, faddr, &zero, 1u);
        int got = 0;
        for (unsigned w = 0; w < 38u; ++w) { /* up to ~38 ms (covers 120Hz/60Hz/30Hz) */
            if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 1u);
            o1_memzero(gtp->thp_hdr, GTP_THP_HDR_LEN);
            if (gtp_spi_read(gtp, faddr, gtp->thp_hdr, GTP_THP_HDR_LEN) == 0 &&
                (gtp->thp_hdr[0] & 0x80u) != 0u) {
                got = 1;
                break;
            }
        }
        if (!got) return 0;
    } else if (wait_mode == 1) {
        /* Active 120Hz fast-path: sleep 1ms between checks to avoid 10kHz timer IRQ storms */
        int got = 0;
        for (unsigned w = 0; w < 20u; ++w) { /* up to ~20 ms */
            o1_memzero(gtp->thp_hdr, GTP_THP_HDR_LEN);
            if (gtp_spi_read(gtp, faddr, gtp->thp_hdr, GTP_THP_HDR_LEN) == 0 &&
                (gtp->thp_hdr[0] & 0x80u) != 0u) {
                got = 1;
                break;
            }
            if (gtp->bus.wait_ms) gtp->bus.wait_ms(gtp->bus.ctx, 1u);
        }
        if (!got) return 0;
    } else {
        o1_memzero(gtp->thp_hdr, GTP_THP_HDR_LEN);
        if (gtp_spi_read(gtp, faddr, gtp->thp_hdr, GTP_THP_HDR_LEN) != 0) return -2;
    }

    uint16_t flen = 0;
    uint8_t nsub = 0, seq_pre = 0;
    int hrc = gtp_parse_thp_hdr(gtp->thp_hdr, &flen, &nsub, &seq_pre);
    if (hrc == 0) return 0; /* not ready yet */
    if (hrc < 0) {
        gtp->thp.bad_hdr_cnt++;
        uint8_t zero = 0u;
        (void)gtp_spi_write(gtp, faddr, &zero, 1u);
        return hrc;
    }

    if (!gtp->thp.tlv_ready) {
        (void)gtp_thp_discover_tlv(gtp);
    }

    if (wait_mode != 2 && gtp->thp.have_seq && seq_pre == gtp->thp.last_seq) {
        uint8_t zero = 0u;
        (void)gtp_spi_write(gtp, faddr, &zero, 1u);
        return 0;
    }

    if (flen > gtp->thp.max_hdr_flen) {
        gtp->thp.max_hdr_flen = flen;
    }
    if (gtp->thp.min_hdr_flen == 0u || flen < gtp->thp.min_hdr_flen) {
        gtp->thp.min_hdr_flen = flen;
    }

    size_t mbytes = (size_t)gtp->thp.nodes * 2u;
    if (gtp->thp.use_full_frame && flen >= (uint16_t)(GTP_THP_HDR_LEN + 8u) && flen <= GTP_THP_FULL_FRAME_MAX) {
        /* Boot 129: ALWAYS read the full flen-byte THP frame regardless of whether flen >= 7950B!
         * Previously checking (mutual_off + mbytes <= flen) threw away short stylus-only THP frames
         * (containing TLV 0x5A without the 7786B TLV 0x0A mutual matrix) before tryDecodeGoodixPenModeB
         * could ever see them! */
        int rrc = gtp_spi_read(gtp, faddr, gtp->thp_full, (size_t)flen);
        uint16_t flen2 = 0;
        uint8_t nsub2 = 0, seq2 = 0;
        int hrc2 = (rrc == 0) ? gtp_parse_thp_hdr(gtp->thp_full, &flen2, &nsub2, &seq2) : -1;
        /* If Goodix dynamically changed the frame length (e.g. appended/switched to Stylus TLV 0x5A), re-read full flen2 */
        if (hrc2 == 1 && flen2 > flen && flen2 <= GTP_THP_FULL_FRAME_MAX) {
            if (flen2 > gtp->thp.max_hdr_flen) gtp->thp.max_hdr_flen = flen2;
            flen = flen2;
            seq_pre = seq2;
            rrc = gtp_spi_read(gtp, faddr, gtp->thp_full, (size_t)flen);
            hrc2 = (rrc == 0) ? gtp_parse_thp_hdr(gtp->thp_full, &flen2, &nsub2, &seq2) : -1;
        }
        uint8_t zero = 0u;
        (void)gtp_spi_write(gtp, faddr, &zero, 1u);
        if (rrc != 0) return -4;
        if (hrc2 != 1 || flen2 != flen || seq2 != seq_pre) {
            gtp->thp.tear_cnt++;
            return -5;
        }
        if (!gtp_checksum32_ok(gtp->thp_full, (size_t)flen)) {
            gtp->thp.bad_csum_cnt++;
            return -6;
        }
        gtp->thp.frame_len = flen2;
        gtp->thp.nsub = nsub2;
        gtp->thp.have_seq = 1u;
        gtp->thp.last_seq = seq_pre;

        /* Dynamically locate TLV 0x0A/0x0B (mutual-cap) inside this frame rather than assuming fixed offset */
        uint32_t m_off = 0u;
        uint32_t off = GTP_THP_HDR_LEN;
        for (unsigned i = 0; i < (unsigned)nsub2 && i < 16u && off + 4u <= (uint32_t)flen2; ++i) {
            uint16_t slen = gtp_le16(gtp->thp_full + off);
            uint16_t stype = gtp_le16(gtp->thp_full + off + 2u);
            if (slen < 4u || off + (uint32_t)slen > (uint32_t)flen2) break;
            if ((stype == GTP_THP_SUB_TYPE_MUTUAL || stype == 11u) &&
                (size_t)slen >= GTP_THP_SUB_MUTUAL_HDR + mbytes &&
                off + GTP_THP_SUB_MUTUAL_HDR + mbytes <= (size_t)flen2) {
                m_off = off + GTP_THP_SUB_MUTUAL_HDR;
                break;
            }
            off += (uint32_t)slen;
        }
        if (m_off == 0u) {
            /* Valid full THP frame with no mutual-cap matrix (e.g. stylus-only TLV 0x5A frame):
             * return 2 so jinghuTouchWorker immediately decodes TLV 0x5A without corrupting mutual state! */
            gtp->thp.non_mutual_frames++;
            return 2;
        }
        gtp->thp.mutual_off = m_off;
        o1_memcpy(gtp->thp.raw_mat, gtp->thp_full + m_off, mbytes);
    } else {
        int rrc = gtp_spi_read(gtp, gtp->thp.mutual_addr, (uint8_t *)gtp->thp.raw_mat, mbytes);
        uint8_t post_hdr[2] = { 0, 0 };
        int prc = gtp_spi_read(gtp, faddr, post_hdr, 2u);
        uint8_t zero = 0u;
        (void)gtp_spi_write(gtp, faddr, &zero, 1u);
        if (rrc != 0) return -4;
        if (prc == 0 && (((post_hdr[0] & 0x80u) == 0u) || post_hdr[1] != seq_pre)) {
            gtp->thp.tear_cnt++;
            return -5;
        }
        gtp->thp.have_seq = 1u;
        gtp->thp.last_seq = seq_pre;
    }

    return gtp_thp_process_matrix(&gtp->thp, gtp->thp.raw_mat,
                                  gtp->info.max_x, gtp->info.max_y, out);
}

/* ---------- Coordinate Transform & HID Input Report Builder ---------- */


#endif /* JINGHU_GOODIX_CORE_H */
