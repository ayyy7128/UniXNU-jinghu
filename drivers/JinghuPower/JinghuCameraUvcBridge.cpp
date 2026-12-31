// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuCameraUvcBridge.cpp — Bridges XRING O1 Hardware Cortex-R82 ISP
 * (XringCameraProbe.cpp: Rear S5KJN1 + Front OV32D40 live linear NV12)
 * to Pure-Kernel Virtual UVC 1.1 Host Controller (ShengVirtualUvc.cpp,
 * 1280x720 YUY2 @ 30fps -> native macOS Photo Booth / FaceTime / Safari).
 *
 * Also supplies the 3 tiny XRING O1 PMIC/GPIO shims required by XringCameraProbe.cpp:
 *   - xring_pmic_ro_read_ns()           -> jinghu_spmi_ch1_read8()
 *   - xring_pmic_camera_write_ns_rail() -> jinghu_spmi_ch1_write8() (allowlist-guarded)
 *   - xring_gpio_read_bank_bit()        -> safe DW-GPIO bank 3..7 read
 */

#include "QcomCameraDarwin.h"
#include "XringCamera.h"
#include "XringCameraCore.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/sched_prim.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);

extern volatile uint32_t jinghu_cam_wldo_ok;

typedef int (*xring_applecam_start_cb_t)(void *ctx,
                                         uint32_t sensor_id,
                                         uint32_t req_w,
                                         uint32_t req_h,
                                         uint32_t req_fps,
                                         uint32_t *actual_w_out,
                                         uint32_t *actual_h_out);
typedef int (*xring_applecam_stop_cb_t)(void *ctx, uint32_t sensor_id);
}

namespace {

constexpr uint32_t kUvcW     = 1280u;
constexpr uint32_t kUvcH     = 720u;
constexpr uint32_t kUvcBytes = kUvcW * kUvcH * 2u; /* 1,843,200 B YUY2 */

struct CameraBridgeState {
    IOLock *lock = nullptr;
    xring_applecam_start_cb_t startCb = nullptr;
    xring_applecam_stop_cb_t  stopCb  = nullptr;
    void *cbCtx = nullptr;

    uint8_t *yuy2Buf[2] = { nullptr, nullptr };
    uint32_t readIdx   = 0u;
    uint32_t activeCam = 0xFFFFFFFFu;
    uint32_t frameSeq  = 0u;
    uint32_t framesIn  = 0u;
    uint32_t framesOut = 0u;
    uint32_t lastSrcW  = 0u;
    uint32_t lastSrcH  = 0u;
    int      lastStartRc = 0;

    /* Precomputed horizontal sampling LUT for fast zero-lock NV12 -> 1280x720 YUY2 */
    uint32_t lutSrcW   = 0u;
    uint32_t lutSrcH   = 0u;
    uint32_t lutCropY  = 0u;
    uint32_t lutStepY16 = 0u;
    uint16_t lutSx0[kUvcW / 2u] = {};
    uint16_t lutSx1[kUvcW / 2u] = {};
    uint16_t lutUvOff[kUvcW / 2u] = {};

    /* Adaptive low-noise linear-to-sRGB ISP post-processor state (smoothed across frames) */
    uint32_t smoothGainQ8  = 384u; /* 1.5x initial indoor lift, smoothed in [256..640] (max 2.5x) */
    uint32_t smoothBlackY  = 1u;   /* Adaptive dark-current pedestal floor [0..6] */
    uint32_t smoothRBalQ8  = 240u; /* Multiplicative linear RGB AWB balance (anti-magenta start) */
    uint32_t smoothGBalQ8  = 256u;
    uint32_t smoothBBalQ8  = 244u;

    volatile uint8_t *gpio37Base = nullptr;
    bool gpio37Tried = false;
};

static CameraBridgeState gBridge;

static IOLock *ensureBridgeLock()
{
    IOLock *lk = __atomic_load_n(&gBridge.lock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *created = IOLockAlloc();
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gBridge.lock, &expected, created, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (created) IOLockFree(created);
        return expected;
    }
    return created;
}

/* Boot 128: Low-noise Filmic-Toe Gamma LUT (linear [0..255] -> display [0..255], ZERO FP/SIMD).
 * Unlike raw IEC sRGB (which has 12.92x shadow slope at y=0..4 and explodes sensor read noise into
 * salt-and-pepper snow), this curve caps near-black slope at 3.0x while preserving full natural
 * midtone lift (32->84, 64->130, 128->188, 255->255). */
static const uint8_t kCamSrgb8Lut[256] = {
      0,   3,   6,   9,  12,  15,  18,  21,  24,  27,  30,  33,  36,  39,  42,  44,
     47,  50,  52,  55,  57,  60,  62,  65,  67,  69,  71,  74,  76,  78,  80,  82,
     84,  86,  88,  90,  91,  93,  95,  97,  98, 100, 102, 103, 105, 106, 108, 109,
    110, 112, 113, 115, 116, 117, 119, 120, 121, 122, 124, 125, 126, 127, 128, 129,
    130, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146,
    147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159, 160, 160, 161,
    162, 163, 164, 165, 166, 167, 167, 168, 169, 170, 171, 171, 172, 173, 174, 175,
    175, 176, 177, 178, 178, 179, 180, 181, 181, 182, 183, 184, 184, 185, 186, 187,
    188, 188, 189, 190, 190, 191, 192, 192, 193, 194, 194, 195, 196, 196, 197, 198,
    198, 199, 200, 200, 201, 202, 202, 203, 204, 204, 205, 205, 206, 207, 207, 208,
    208, 209, 210, 210, 211, 211, 212, 213, 213, 214, 214, 215, 215, 216, 217, 217,
    218, 218, 219, 219, 220, 220, 221, 221, 222, 223, 223, 224, 224, 225, 225, 226,
    226, 227, 227, 228, 228, 229, 229, 230, 230, 231, 231, 232, 232, 233, 233, 234,
    234, 235, 235, 236, 236, 237, 237, 238, 238, 239, 239, 239, 240, 240, 241, 241,
    242, 242, 243, 243, 244, 244, 245, 245, 245, 246, 246, 247, 247, 248, 248, 249,
    249, 249, 250, 250, 251, 251, 252, 252, 252, 253, 253, 254, 254, 255, 255, 255
};

static inline int32_t clampU8(int32_t v)
{
    return (v < 0) ? 0 : ((v > 255) ? 255 : v);
}

/* Boot 128: Low-noise integer center-cropped 16:9 linear NV12 -> 1280x720 YUY2 converter:
 *   1. 2x2 box-average on both Y and UV (+6 dB SNR hardware-grade spatial denoising for free!)
 *   2. Adaptive dark-current black-level subtraction (kills OV32D40 purple shadow fog)
 *   3. Multiplicative linear RGB Gray-World AWB (zero additive tint on shadows, fixes purple faces)
 *   4. Shadow chroma coring (tapers chroma smoothly for y < 14 -> zero colored shadow snow)
 *   5. Filmic-toe Gamma LUT (max 3.0x dark slope) + capped 2.5x digital gain (ZERO FP/SIMD). */
static void convertNv12ToYuy2_1280x720(uint32_t srcW, uint32_t srcH,
                                       const uint8_t *yPlane, size_t yStride,
                                       const uint8_t *uvPlane, size_t uvStride,
                                       uint8_t *dstYuy2, uint32_t dstW, uint32_t dstH)
{
    if (!yPlane || !uvPlane || !dstYuy2 || srcW < 16u || srcH < 16u || dstW != kUvcW || dstH != kUvcH) {
        return;
    }

    const uint32_t maxSrcX = srcW - 2u; /* room for 2x2 box average */
    const uint32_t maxSrcY = srcH - 2u;
    const uint32_t maxUvX  = (srcW / 2u > 1u) ? (srcW / 2u - 2u) : 0u;
    const uint32_t maxUvY  = (srcH / 2u > 1u) ? (srcH / 2u - 2u) : 0u;

    if (gBridge.lutSrcW != srcW || gBridge.lutSrcH != srcH) {
        uint32_t cropW = srcW;
        uint32_t cropH = srcH;
        uint32_t cropX = 0u;
        uint32_t cropY = 0u;
        if (static_cast<uint64_t>(srcW) * dstH < static_cast<uint64_t>(srcH) * dstW) {
            cropH = static_cast<uint32_t>((static_cast<uint64_t>(srcW) * dstH) / dstW) & ~1u;
            if (cropH < 2u) cropH = 2u;
            cropY = ((srcH - cropH) / 2u) & ~1u;
        } else if (static_cast<uint64_t>(srcW) * dstH > static_cast<uint64_t>(srcH) * dstW) {
            cropW = static_cast<uint32_t>((static_cast<uint64_t>(srcH) * dstW) / dstH) & ~1u;
            if (cropW < 2u) cropW = 2u;
            cropX = ((srcW - cropW) / 2u) & ~1u;
        }
        const uint32_t stepX16 = static_cast<uint32_t>((static_cast<uint64_t>(cropW) << 16) / dstW);
        gBridge.lutStepY16 = static_cast<uint32_t>((static_cast<uint64_t>(cropH) << 16) / dstH);
        gBridge.lutCropY   = cropY;
        uint32_t sx16 = (cropX << 16) + (stepX16 >> 1);
        for (uint32_t p = 0u; p < kUvcW / 2u; ++p) {
            uint32_t sx0 = sx16 >> 16;
            if (sx0 > maxSrcX) sx0 = maxSrcX;
            sx16 += stepX16;
            uint32_t sx1 = sx16 >> 16;
            if (sx1 > maxSrcX) sx1 = maxSrcX;
            sx16 += stepX16;
            uint32_t uvx = sx0 >> 1;
            if (uvx > maxUvX) uvx = maxUvX;
            gBridge.lutSx0[p]   = static_cast<uint16_t>(sx0);
            gBridge.lutSx1[p]   = static_cast<uint16_t>(sx1);
            gBridge.lutUvOff[p] = static_cast<uint16_t>(uvx * 2u);
        }
        gBridge.lutSrcW = srcW;
        gBridge.lutSrcH = srcH;
    }

    const uint32_t stepY16 = gBridge.lutStepY16;
    const uint16_t *lutSx0 = gBridge.lutSx0;
    const uint16_t *lutSx1 = gBridge.lutSx1;
    const uint16_t *lutUv  = gBridge.lutUvOff;

    /* 1. Fast 32x18 grid subsample (2x2 averaged) for black-level floor, digital gain & multiplicative RGB AWB */
    uint32_t sumY = 0u, maxY = 0u, cntAll = 0u;
    uint32_t histLow[16] = {};
    uint64_t sumR = 0ULL, sumG = 0ULL, sumB = 0ULL;
    uint32_t cntMid = 0u;
    for (uint32_t gy = 0u; gy < 18u; ++gy) {
        uint32_t dy = 20u + gy * 38u;
        uint32_t sy = ((gBridge.lutCropY << 16) + (stepY16 >> 1) + dy * stepY16) >> 16;
        if (sy > maxSrcY) sy = maxSrcY;
        uint32_t uvy = sy >> 1;
        if (uvy > maxUvY) uvy = maxUvY;
        const uint8_t *yRow0  = yPlane + static_cast<size_t>(sy) * yStride;
        const uint8_t *yRow1  = yRow0 + yStride;
        const uint8_t *uvRow0 = uvPlane + static_cast<size_t>(uvy) * uvStride;
        const uint8_t *uvRow1 = uvRow0 + uvStride;
        for (uint32_t gx = 0u; gx < 32u; ++gx) {
            uint32_t p = 10u + gx * 19u;
            uint32_t x0 = lutSx0[p];
            uint32_t yv = (static_cast<uint32_t>(yRow0[x0]) + yRow0[x0 + 1u] +
                           yRow1[x0] + yRow1[x0 + 1u] + 2u) >> 2;
            sumY += yv;
            if (yv > maxY) maxY = yv;
            if (yv < 16u) histLow[yv]++;
            cntAll++;
            if (yv >= 8u && yv <= 230u) {
                uint32_t uvo = lutUv[p];
                int32_t cb = static_cast<int32_t>((static_cast<uint32_t>(uvRow0[uvo]) + uvRow0[uvo + 2u] +
                                                   uvRow1[uvo] + uvRow1[uvo + 2u] + 2u) >> 2) - 128;
                int32_t cr = static_cast<int32_t>((static_cast<uint32_t>(uvRow0[uvo + 1u]) + uvRow0[uvo + 3u] +
                                                   uvRow1[uvo + 1u] + uvRow1[uvo + 3u] + 2u) >> 2) - 128;
                int32_t r = clampU8(static_cast<int32_t>(yv) + ((359 * cr) >> 8));
                int32_t g = clampU8(static_cast<int32_t>(yv) + ((-88 * cb - 183 * cr) >> 8));
                int32_t b = clampU8(static_cast<int32_t>(yv) + ((454 * cb) >> 8));
                sumR += static_cast<uint64_t>(r);
                sumG += static_cast<uint64_t>(g);
                sumB += static_cast<uint64_t>(b);
                cntMid++;
            }
        }
    }

    /* 5th-percentile dark floor (capped at 6) removes purple dark-current pedestal */
    uint32_t tgtBlack = 0u, accLow = 0u;
    const uint32_t p5 = (cntAll > 20u) ? (cntAll / 20u) : 1u;
    for (uint32_t k = 0u; k < 7u; ++k) {
        accLow += histLow[k];
        if (accLow >= p5) { tgtBlack = (k > 1u) ? (k - 1u) : 0u; break; }
    }
    if (tgtBlack > 5u) tgtBlack = 5u;
    gBridge.smoothBlackY = (gBridge.smoothBlackY * 7u + tgtBlack + 4u) >> 3;
    const int32_t blackY = static_cast<int32_t>(gBridge.smoothBlackY);

    uint32_t meanY = (cntAll > 0u) ? (sumY / cntAll) : 24u;
    if (meanY > gBridge.smoothBlackY) meanY -= gBridge.smoothBlackY; else meanY = 1u;
    /* Target linear mean ~44 (Filmic LUT maps 44 -> 105 natural indoor brightness) with max 2.5x digital gain */
    uint32_t tgtGainQ8 = 256u;
    if (meanY >= 4u) {
        tgtGainQ8 = (44u * 256u) / meanY;
        if (maxY >= 40u) {
            uint32_t hiCapQ8 = (236u * 256u) / maxY;
            if (hiCapQ8 < 256u) hiCapQ8 = 256u;
            if (tgtGainQ8 > hiCapQ8) tgtGainQ8 = hiCapQ8;
        }
    } else {
        tgtGainQ8 = 640u;
    }
    if (tgtGainQ8 < 256u) tgtGainQ8 = 256u;
    if (tgtGainQ8 > 640u) tgtGainQ8 = 640u;
    gBridge.smoothGainQ8 = (gBridge.smoothGainQ8 * 3u + tgtGainQ8 + 2u) >> 2;

    /* Multiplicative linear RGB Gray-World balance anchored on G (fixes OV32D40 purple/magenta cast) */
    uint32_t tgtRBal = 240u, tgtGBal = 256u, tgtBBal = 244u;
    if (cntMid >= 32u && sumR > 0ULL && sumG > 0ULL && sumB > 0ULL) {
        uint32_t avgR = static_cast<uint32_t>(sumR / cntMid);
        uint32_t avgG = static_cast<uint32_t>(sumG / cntMid);
        uint32_t avgB = static_cast<uint32_t>(sumB / cntMid);
        if (avgR >= 4u && avgG >= 4u && avgB >= 4u) {
            uint32_t avg = (avgR + avgG + avgB) / 3u;
            tgtRBal = (avg * 256u) / avgR;
            tgtGBal = (avg * 256u) / avgG;
            tgtBBal = (avg * 256u) / avgB;
            /* Gentle damping (65% toward gray-world) preserves warm skin tones without over-correcting */
            tgtRBal = (256u * 35u + tgtRBal * 65u) / 100u;
            tgtGBal = (256u * 35u + tgtGBal * 65u) / 100u;
            tgtBBal = (256u * 35u + tgtBBal * 65u) / 100u;
            if (tgtRBal < 176u) tgtRBal = 176u; else if (tgtRBal > 320u) tgtRBal = 320u;
            if (tgtGBal < 208u) tgtGBal = 208u; else if (tgtGBal > 336u) tgtGBal = 336u;
            if (tgtBBal < 176u) tgtBBal = 176u; else if (tgtBBal > 320u) tgtBBal = 320u;
        }
    }
    gBridge.smoothRBalQ8 = (gBridge.smoothRBalQ8 * 3u + tgtRBal + 2u) >> 2;
    gBridge.smoothGBalQ8 = (gBridge.smoothGBalQ8 * 3u + tgtGBal + 2u) >> 2;
    gBridge.smoothBBalQ8 = (gBridge.smoothBBalQ8 * 3u + tgtBBal + 2u) >> 2;

    const int32_t rMulQ8 = static_cast<int32_t>((gBridge.smoothGainQ8 * gBridge.smoothRBalQ8) >> 8);
    const int32_t gMulQ8 = static_cast<int32_t>((gBridge.smoothGainQ8 * gBridge.smoothGBalQ8) >> 8);
    const int32_t bMulQ8 = static_cast<int32_t>((gBridge.smoothGainQ8 * gBridge.smoothBBalQ8) >> 8);

    /* 2. 2x2 Box-Average NV12 -> Black-Sub + Shadow Chroma Corning -> Linear RGB AWB -> Filmic LUT -> YUY2 */
    uint32_t sy16 = (gBridge.lutCropY << 16) + (stepY16 >> 1);
    for (uint32_t dy = 0u; dy < dstH; ++dy) {
        uint32_t sy = sy16 >> 16;
        if (sy > maxSrcY) sy = maxSrcY;
        uint32_t uvy = sy >> 1;
        if (uvy > maxUvY) uvy = maxUvY;

        const uint8_t *yRow0  = yPlane + static_cast<size_t>(sy) * yStride;
        const uint8_t *yRow1  = yRow0 + yStride;
        const uint8_t *uvRow0 = uvPlane + static_cast<size_t>(uvy) * uvStride;
        const uint8_t *uvRow1 = uvRow0 + uvStride;
        uint32_t *dst32 = reinterpret_cast<uint32_t *>(dstYuy2 + static_cast<size_t>(dy) * dstW * 2u);

        for (uint32_t p = 0u; p < kUvcW / 2u; ++p) {
            const uint32_t x0  = lutSx0[p];
            const uint32_t x1  = lutSx1[p];
            const uint32_t uvo = lutUv[p];

            int32_t y0 = static_cast<int32_t>((static_cast<uint32_t>(yRow0[x0]) + yRow0[x0 + 1u] +
                                               yRow1[x0] + yRow1[x0 + 1u] + 2u) >> 2) - blackY;
            int32_t y1 = static_cast<int32_t>((static_cast<uint32_t>(yRow0[x1]) + yRow0[x1 + 1u] +
                                               yRow1[x1] + yRow1[x1 + 1u] + 2u) >> 2) - blackY;
            if (y0 < 0) y0 = 0;
            if (y1 < 0) y1 = 0;

            int32_t cb = static_cast<int32_t>((static_cast<uint32_t>(uvRow0[uvo]) + uvRow0[uvo + 2u] +
                                               uvRow1[uvo] + uvRow1[uvo + 2u] + 2u) >> 2) - 128;
            int32_t cr = static_cast<int32_t>((static_cast<uint32_t>(uvRow0[uvo + 1u]) + uvRow0[uvo + 3u] +
                                               uvRow1[uvo + 1u] + uvRow1[uvo + 3u] + 2u) >> 2) - 128;

            /* Shadow chroma coring: smoothly fade chroma to 0 below y=14 to eliminate dark color snow */
            const int32_t ym = (y0 + y1) >> 1;
            if (ym < 14) {
                const int32_t w = (ym <= 1) ? 0 : ((ym * 18) & 0xFF);
                cb = (cb * w) >> 8;
                cr = (cr * w) >> 8;
            }

            const int32_t rOff = (359 * cr) >> 8;
            const int32_t gOff = (-88 * cb - 183 * cr) >> 8;
            const int32_t bOff = (454 * cb) >> 8;

            const int32_t R0 = kCamSrgb8Lut[clampU8(((y0 + rOff) * rMulQ8) >> 8)];
            const int32_t G0 = kCamSrgb8Lut[clampU8(((y0 + gOff) * gMulQ8) >> 8)];
            const int32_t B0 = kCamSrgb8Lut[clampU8(((y0 + bOff) * bMulQ8) >> 8)];

            const int32_t R1 = kCamSrgb8Lut[clampU8(((y1 + rOff) * rMulQ8) >> 8)];
            const int32_t G1 = kCamSrgb8Lut[clampU8(((y1 + gOff) * gMulQ8) >> 8)];
            const int32_t B1 = kCamSrgb8Lut[clampU8(((y1 + bOff) * bMulQ8) >> 8)];

            const uint32_t outY0 = static_cast<uint32_t>((77 * R0 + 150 * G0 + 29 * B0) >> 8);
            const uint32_t outY1 = static_cast<uint32_t>((77 * R1 + 150 * G1 + 29 * B1) >> 8);
            const int32_t Rm = (R0 + R1) >> 1;
            const int32_t Gm = (G0 + G1) >> 1;
            const int32_t Bm = (B0 + B1) >> 1;
            const uint32_t outU = static_cast<uint32_t>(clampU8(128 + ((-43 * Rm - 85 * Gm + 128 * Bm) >> 8)));
            const uint32_t outV = static_cast<uint32_t>(clampU8(128 + ((128 * Rm - 107 * Gm - 21 * Bm) >> 8)));
            dst32[p] = outY0 | (outU << 8) | (outY1 << 16) | (outV << 24);
        }
        sy16 += stepY16;
    }
}

} // namespace

/* ============================================================================
 * 1. XRING O1 PMIC & GPIO Shims for XringCameraProbe.cpp
 * ========================================================================== */

extern "C" int xring_pmic_ro_read_ns(uint16_t addr, uint8_t *out, size_t len)
{
    if (!out || len == 0u) return -22;
    for (size_t i = 0u; i < len; ++i) {
        uint8_t v = 0u;
        int rc = jinghu_spmi_ch1_read8(static_cast<uint16_t>(addr + i), &v);
        if (rc != 0) return rc;
        out[i] = v;
    }
    return 0;
}

extern "C" int xring_pmic_camera_write_ns_rail(uint16_t addr, uint8_t val)
{
    if (!xring_cam_pmic_addr_is_write_allowed(addr)) {
        return -1;
    }
    return jinghu_spmi_ch1_write8(addr, val);
}

extern "C" bool xring_gpio_read_bank_bit(uint32_t bank, uint32_t bit, uint32_t *outVal)
{
    if (!outVal || bit >= 32u) return false;
    if (bank < 3u || bank > 7u) {
        /* Banks 0..2 are only queried read-only for optional flash LED snapshot; fail safely */
        return false;
    }
    if (!gBridge.gpio37Tried) {
        gBridge.gpio37Tried = true;
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(XR_CAM_DW_GPIO37_PA), XR_CAM_DW_GPIO37_SIZE);
        if (va) {
            gBridge.gpio37Base = reinterpret_cast<volatile uint8_t *>(va);
        }
    }
    if (!gBridge.gpio37Base) return false;
    const uint32_t off = (bank - 3u) * XR_CAM_GPIO_BANK_STRIDE + XR_CAM_GPIO_EXT_PORTA;
    if (off + 4u > XR_CAM_DW_GPIO37_SIZE) return false;
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(gBridge.gpio37Base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    *outVal = (v >> bit) & 1u;
    return true;
}

/* ============================================================================
 * 2. Stage-3 Producer Callbacks (invoked by XringCameraProbe.cpp)
 * ========================================================================== */

extern "C" int xring_applecam_set_stream_callbacks(
    xring_applecam_start_cb_t start_cb,
    xring_applecam_stop_cb_t stop_cb,
    void *ctx)
{
    IOLock *lk = ensureBridgeLock();
    IOLockLock(lk);
    gBridge.startCb = start_cb;
    gBridge.stopCb  = stop_cb;
    gBridge.cbCtx   = ctx;
    IOLockUnlock(lk);
    return 0;
}

extern "C" int xring_applecam_publish_nv12_frame(
    uint32_t sensor_id,
    uint32_t width,
    uint32_t height,
    const uint8_t *y_plane,
    size_t y_stride,
    const uint8_t *uv_plane,
    size_t uv_stride,
    uint64_t ts_ns,
    uint32_t crc32)
{
    (void)ts_ns;
    (void)crc32;
    if (!y_plane || !uv_plane || width < 16u || height < 16u) return -22;

    IOLock *lk = ensureBridgeLock();
    IOLockLock(lk);
    if (!gBridge.yuy2Buf[0]) gBridge.yuy2Buf[0] = static_cast<uint8_t *>(IOMallocData(kUvcBytes));
    if (!gBridge.yuy2Buf[1]) gBridge.yuy2Buf[1] = static_cast<uint8_t *>(IOMallocData(kUvcBytes));
    const bool match = (gBridge.activeCam == sensor_id);
    const uint32_t writeIdx = gBridge.readIdx ^ 1u;
    uint8_t *dst = gBridge.yuy2Buf[writeIdx];
    IOLockUnlock(lk);

    if (!dst || !match) return match ? -12 : -1;

    /* Run downscale completely outside IOLock so UVC reader never stalls on ISP thread */
    convertNv12ToYuy2_1280x720(width, height, y_plane, y_stride, uv_plane, uv_stride,
                               dst, kUvcW, kUvcH);

    IOLockLock(lk);
    if (gBridge.activeCam == sensor_id) {
        gBridge.readIdx  = writeIdx;
        gBridge.lastSrcW = width;
        gBridge.lastSrcH = height;
        gBridge.framesIn++;
        gBridge.frameSeq++;
        IOLockWakeup(lk, &gBridge.frameSeq, false);
    }
    IOLockUnlock(lk);
    return 0;
}

/* ============================================================================
 * 3. Virtual UVC 1.1 Backend (consumed by ShengVirtualUvc.cpp)
 * ========================================================================== */

extern "C" void qcom_camera_get_info(struct QcomCameraInfo *out)
{
    if (!out) return;
    const uint32_t ok = (__atomic_load_n(&jinghu_cam_wldo_ok, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
    out->rear_probed  = ok;
    out->front_probed = ok;
}

extern "C" int qcom_camera_start(uint32_t camIdx)
{
    if (camIdx > 1u) return -22;
    IOLock *lk = ensureBridgeLock();
    IOLockLock(lk);
    if (!gBridge.yuy2Buf[0]) gBridge.yuy2Buf[0] = static_cast<uint8_t *>(IOMallocData(kUvcBytes));
    if (!gBridge.yuy2Buf[1]) gBridge.yuy2Buf[1] = static_cast<uint8_t *>(IOMallocData(kUvcBytes));
    xring_applecam_start_cb_t startCb = gBridge.startCb;
    xring_applecam_stop_cb_t  stopCb  = gBridge.stopCb;
    void *ctx = gBridge.cbCtx;
    uint32_t prevCam = gBridge.activeCam;
    if (prevCam == camIdx) {
        IOLockUnlock(lk);
        return 0;
    }
    gBridge.activeCam = camIdx;
    gBridge.frameSeq  = 0u;
    IOLockUnlock(lk);

    if (prevCam <= 1u && stopCb) {
        (void)stopCb(ctx, prevCam);
    }
    if (!startCb) {
        printf("[JINGHU_CAM_UVC] start cam=%u failed: XringCamera callbacks not registered\n", camIdx);
        IOLockLock(lk);
        gBridge.activeCam = 0xFFFFFFFFu;
        gBridge.lastStartRc = -2;
        IOLockUnlock(lk);
        return -2;
    }

    uint32_t actW = 0u, actH = 0u;
    int rc = startCb(ctx, camIdx, kUvcW, kUvcH, 30u, &actW, &actH);
    IOLockLock(lk);
    gBridge.lastStartRc = rc;
    if (rc != 0) {
        gBridge.activeCam = 0xFFFFFFFFu;
    }
    IOLockUnlock(lk);
    printf("[JINGHU_CAM_UVC] start cam=%u (%s) rc=%d sensor=%ux%u\n",
           camIdx, camIdx == 1u ? "Front OV32D40" : "Rear S5KJN1", rc, actW, actH);
    return rc;
}

extern "C" int qcom_camera_stop(uint32_t camIdx)
{
    IOLock *lk = ensureBridgeLock();
    IOLockLock(lk);
    xring_applecam_stop_cb_t stopCb = gBridge.stopCb;
    void *ctx = gBridge.cbCtx;
    const bool wasActive = (gBridge.activeCam == camIdx);
    if (wasActive) {
        gBridge.activeCam = 0xFFFFFFFFu;
        IOLockWakeup(lk, &gBridge.frameSeq, false);
    }
    IOLockUnlock(lk);

    if (wasActive && stopCb) {
        int rc = stopCb(ctx, camIdx);
        printf("[JINGHU_CAM_UVC] stop cam=%u rc=%d (hardware powered off)\n", camIdx, rc);
        return rc;
    }
    return 0;
}

extern "C" int qcom_camera_grab_yuy2(uint32_t camIdx,
                                     uint8_t *dstYuy2,
                                     uint32_t dstW,
                                     uint32_t dstH,
                                     uint32_t *inOutSeq,
                                     uint32_t waitMs)
{
    if (!dstYuy2 || dstW != kUvcW || dstH != kUvcH) return -22;
    IOLock *lk = ensureBridgeLock();
    const uint32_t wantSeq = inOutSeq ? *inOutSeq : 0u;
    AbsoluteTime dl{};
    clock_interval_to_deadline(waitMs > 0u ? waitMs : 1u, kMillisecondScale, &dl);

    IOLockLock(lk);
    while (gBridge.activeCam == camIdx) {
        uint8_t *src = gBridge.yuy2Buf[gBridge.readIdx];
        if (src && gBridge.frameSeq != 0u && gBridge.frameSeq != wantSeq) {
            uint32_t seq = gBridge.frameSeq;
            memcpy(dstYuy2, src, kUvcBytes);
            gBridge.framesOut++;
            IOLockUnlock(lk);
            if (inOutSeq) *inOutSeq = seq;
            return 0;
        }
        if (waitMs == 0u) break;
        const int wr = IOLockSleepDeadline(lk, &gBridge.frameSeq, dl, THREAD_UNINT);
        if (wr == THREAD_TIMED_OUT) break;
    }

    /* If we already have at least one frame (e.g. ISP pacing ~15-24fps), return latest cleanly */
    uint8_t *src = gBridge.yuy2Buf[gBridge.readIdx];
    if (gBridge.activeCam == camIdx && src && gBridge.frameSeq != 0u) {
        uint32_t seq = gBridge.frameSeq;
        memcpy(dstYuy2, src, kUvcBytes);
        gBridge.framesOut++;
        IOLockUnlock(lk);
        if (inOutSeq) *inOutSeq = seq;
        return 0;
    }
    IOLockUnlock(lk);
    return (gBridge.activeCam != camIdx) ? -1 : -11;
}

extern "C" size_t jinghu_cam_bridge_format_status(char *out, size_t cap)
{
    if (!out || cap < 64u) return 0u;
    int n = snprintf(out, cap,
                     "bridge: active=%d start_rc=%d in=%u out=%u src=%ux%u seq=%u",
                     (gBridge.activeCam <= 1u) ? static_cast<int>(gBridge.activeCam) : -1,
                     gBridge.lastStartRc, gBridge.framesIn, gBridge.framesOut,
                     gBridge.lastSrcW, gBridge.lastSrcH, gBridge.frameSeq);
    return (n > 0) ? static_cast<size_t>(n) : 0u;
}
