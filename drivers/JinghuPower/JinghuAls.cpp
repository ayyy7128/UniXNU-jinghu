// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuAls.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1)
 * macOS 27.3 Hardware Ambient Light Sensor (stk3bcx @ SensorHub I2C18 0x48)
 * -> ShengAlsHidService (IOHIDEventService 0xFF00/0x04) -> CoreBrightness Auto-Brightness.
 *
 * Strictly PRJ-060 NS-EL1 compliant:
 *   - Uses serialized jinghu_spmi_ch1_read8/write8 for LLDO3 (1.2V), MLDO4 (1.8V), HLDO6 (3.3V)
 *   - Maps ONLY LPIS_ACTRL < 0x800, LPIS_IPC_NS (0xE1509000), and SHUB_NS_DDR (0x45000000..0x45480000)
 *   - NEVER touches rsv_mem_sec_sensorhub (0x43E80000) or secure CRG/ACTRL >= 0x800
 *   - ZERO floating-point / SIMD instructions (pure integer IEEE-754 f32 -> millilux)
 *   - Exposes sysctl kern.jinghu_als_status (RO) and kern.jinghu_als_inject (RW, -1=live, >=0=test lux)
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "XringSensorCore.h"
#include "XringShubCore.h"

extern "C" {
int printf(const char *fmt, ...);
int snprintf(char *buf, size_t size, const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);

void sheng_als_hid_report_lux(uint32_t mlux);
int  sheng_als_hid_active(void);
extern volatile int32_t native_als_hid_stats[7];
extern volatile uint32_t sheng_system_sleeping;

void sheng_thermal_probe(void);
}

namespace {

constexpr uint32_t kAndroidTypeLight = 5u;
constexpr uint32_t kAndroidTypeAccel = 1u;
constexpr uint32_t kDefaultLightId   = 1u;

struct MappedWin {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap        *map  = nullptr;
    uint8_t            *va   = nullptr;
    uint32_t            len  = 0u;
    uint32_t            lim  = 0u;
};

struct JinghuAlsState {
    IOLock *lock      = nullptr;
    IOLock *txLock    = nullptr;
    bool    started   = false;

    MappedWin winActrl;
    MappedWin winLpisIpc;
    MappedWin winLogRing;
    MappedWin winDts;
    MappedWin winAp2Sh;
    MappedWin winSh2Ap;

    xring_ipc_rx_reasm_t rx40 = {};
    xring_ipc_rx_reasm_t rx42 = {};
    uint8_t seq40 = 0u;
    uint8_t seq42 = 0u;

    uint32_t stage        = 0u; /* 0=init, 1=probed, 2=booting, 3=discovering, 4=streaming, 5=err */
    uint32_t pl320Id      = 0u;
    uint32_t sysStat      = 0u;
    uint8_t  pmicL3       = 0xFFu;
    uint8_t  pmicM4       = 0xFFu;
    uint8_t  pmicH6       = 0xFFu;

    bool     bootEndSeen  = false;
    bool     discDone     = false;
    bool     lightFound   = false;
    uint32_t lightId      = 0u;
    uint32_t lightFlags   = 0u;
    uint32_t lightWakeup  = 0u;
    uint32_t accelId      = 0u;
    uint32_t rspStatus    = 0u;
    uint32_t txPkts       = 0u;
    uint32_t rxPkts       = 0u;

    uint32_t samples      = 0u;
    uint32_t lastRawF32   = 0u;
    uint32_t lastMlux     = 0u;
    uint32_t lastLux      = 0u;
    int32_t  injectLux    = -1; /* -1 = live hardware, >=0 = forced test lux */
    char     lightName[32] = {};
    char     logTail[96]   = {};
};

static JinghuAlsState gAls;

static inline void arm64CleanInvalPoC(const void *addr, size_t len)
{
    if (!addr || len == 0u) return;
    uint64_t ctr = 0ULL;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 0xFu);
    if (line < 16u || line > 256u) line = 64u;
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~static_cast<uintptr_t>(line - 1u);
    uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += line) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t monotonicNowNs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static bool mapDevWin(MappedWin *w, uint64_t pa, uint32_t size, uint32_t limit)
{
    if (w->va) return true;
    vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(pa), size);
    if (!va) return false;
    w->va  = reinterpret_cast<uint8_t *>(va);
    w->len = size;
    w->lim = limit;
    return true;
}

static bool mapNsDramWin(MappedWin *w, uint64_t pa, uint32_t size)
{
    if (w->va) return true;
    /* Hard NS fence: strictly inside rsv_mem_ns_sensorhub 0x45000000..0x45480000 */
    if (pa < 0x45000000ULL || pa + size > 0x45480000ULL) return false;
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(pa, size, kIODirectionInOut);
    if (!d) return false;
    IOMemoryMap *m = d->map(kIOMapAnywhere | kIOMapCopybackInnerCache);
    if (!m) {
        d->release();
        return false;
    }
    w->desc = d;
    w->map  = m;
    w->va   = reinterpret_cast<uint8_t *>(m->getVirtualAddress());
    w->len  = size;
    w->lim  = size;
    return true;
}

static uint32_t winRd32Cb(void *ctx, uint32_t off)
{
    const MappedWin *w = reinterpret_cast<const MappedWin *>(ctx);
    if (!w || !w->va || off + 4u > w->lim) return 0u;
    uint32_t v = *reinterpret_cast<const volatile uint32_t *>(w->va + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static void winWr32Cb(void *ctx, uint32_t off, uint32_t val)
{
    const MappedWin *w = reinterpret_cast<const MappedWin *>(ctx);
    if (!w || !w->va || off + 4u > w->lim) return;
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(w->va + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void delayUsCb(void *, uint32_t us)
{
    if (us >= 2000u) {
        IOSleep(us / 1000u);
    } else if (us > 0u) {
        IODelay(us);
    }
}

/* Pure-integer IEEE-754 float32 lux -> uint32_t millilux (0..100,000,000). Zero FP/SIMD! */
static bool f32LuxToMlux(uint32_t bits, uint32_t *outMlux)
{
    if (!outMlux) return false;
    const uint32_t sign = (bits >> 31) & 1u;
    const uint32_t exp  = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (exp == 0xFFu) return false; /* NaN / Inf */
    if (sign != 0u || (exp == 0u && frac == 0u)) {
        *outMlux = 0u;
        return true;
    }
    int32_t e2 = (exp == 0u) ? (-126 - 23) : (static_cast<int32_t>(exp) - 127 - 23);
    uint64_t sig = (exp == 0u) ? static_cast<uint64_t>(frac) : static_cast<uint64_t>(0x800000u | frac);
    /* Scale sig by 1000 for millilux: sig * 1000 * 2^e2 */
    uint64_t val = sig * 1000ULL;
    if (e2 >= 0) {
        if (e2 >= 30) {
            *outMlux = 100000000u;
            return true;
        }
        val <<= static_cast<unsigned>(e2);
    } else {
        int32_t sh = -e2;
        if (sh >= 63) {
            *outMlux = 0u;
            return true;
        }
        val = (val + (1ULL << static_cast<unsigned>(sh - 1))) >> static_cast<unsigned>(sh);
    }
    if (val > 100000000ULL) val = 100000000ULL;
    *outMlux = static_cast<uint32_t>(val);
    return true;
}

static void ensureSensorPmicRails()
{
    struct Rail { uint16_t pwr; uint16_t vset; uint8_t mask; uint8_t code; };
    static const Rail kRails[3] = {
        { XRING_PMIC_LLDO3_PWR_REG, XRING_PMIC_LLDO3_VSET_REG, XRING_PMIC_LLDO3_VSET_MASK, XRING_PMIC_LLDO3_VSET_1V2 },
        { XRING_PMIC_MLDO4_PWR_REG, XRING_PMIC_MLDO4_VSET_REG, XRING_PMIC_MLDO4_VSET_MASK, XRING_PMIC_MLDO4_VSET_1V8 },
        { XRING_PMIC_HLDO6_PWR_REG, XRING_PMIC_HLDO6_VSET_REG, XRING_PMIC_HLDO6_VSET_MASK, XRING_PMIC_HLDO6_VSET_3V3 },
    };
    uint8_t vals[3] = { 0xFFu, 0xFFu, 0xFFu };
    for (unsigned i = 0u; i < 3u; ++i) {
        uint8_t pv = 0u;
        if (jinghu_spmi_ch1_read8(kRails[i].pwr, &pv) == 0) {
            if ((pv & 0x01u) == 0u) {
                uint8_t vv = 0u;
                if (jinghu_spmi_ch1_read8(kRails[i].vset, &vv) == 0) {
                    uint8_t nv = static_cast<uint8_t>((vv & ~kRails[i].mask) | (kRails[i].code & kRails[i].mask));
                    (void)jinghu_spmi_ch1_write8(kRails[i].vset, nv);
                }
                (void)jinghu_spmi_ch1_write8(kRails[i].pwr, static_cast<uint8_t>(pv | 0x01u));
                IODelay(500u);
                (void)jinghu_spmi_ch1_read8(kRails[i].pwr, &pv);
            }
            vals[i] = pv;
        }
    }
    gAls.pmicL3 = vals[0];
    gAls.pmicM4 = vals[1];
    gAls.pmicH6 = vals[2];
    printf("[JINGHU_ALS] PMIC sensor rails lldo3=0x%02x mldo4=0x%02x hldo6=0x%02x\n",
           vals[0], vals[1], vals[2]);
}

static int sendLpisMsg(const xring_pl320_vc_cfg_t &vc, uint8_t *seq,
                       uint16_t tag, uint8_t cmd, const uint8_t *pl, size_t plLen)
{
    if (!gAls.winLpisIpc.va) return -1;
    xring_pl320_io_t io = { winRd32Cb, winWr32Cb, delayUsCb, &gAls.winLpisIpc };
    IOLockLock(gAls.txLock);
    int rc = xring_ipc_tx_send_msg(&io, &vc, seq, tag, cmd, pl, plLen, 50000u, 300000u);
    IOLockUnlock(gAls.txLock);
    if (rc == 0) __atomic_add_fetch(&gAls.txPkts, 1u, __ATOMIC_RELAXED);
    return rc;
}

static int sendAdt(const uint8_t *buf, size_t len)
{
    xring_pl320_vc_cfg_t vc40 = xring_shub_vc_cfg_data();
    return sendLpisMsg(vc40, &gAls.seq40, XRING_SH_TAG_SENSOR_FRAMEWORK, 0u, buf, len);
}

static int sendGetSensorInfo(uint32_t androidType)
{
    uint8_t buf[32];
    size_t n = 0u;
    int rc = xring_xrs_encode_get_info_adt(buf, sizeof(buf), androidType, &n);
    return (rc == 0) ? sendAdt(buf, n) : rc;
}

static int sendSensorReq(uint32_t sensorId, uint8_t action, uint8_t wakeup, int64_t periodNs)
{
    uint8_t buf[48];
    size_t n = 0u;
    int rc = xring_xrs_encode_request_adt(buf, sizeof(buf), sensorId, action, wakeup, periodNs, 0LL, &n);
    return (rc == 0) ? sendAdt(buf, n) : rc;
}

static void captureLogTail()
{
    if (!gAls.winLogRing.va || gAls.winLogRing.len < (XRING_SHUB_LOG_RING_BYTES + XRING_SHUB_LOG_HDR_BYTES)) return;
    arm64CleanInvalPoC(gAls.winLogRing.va + XRING_SHUB_LOG_RING_BYTES, XRING_SHUB_LOG_HDR_BYTES);
    uint32_t wr = xring_shub_rd_u32_le(gAls.winLogRing.va + XRING_SHUB_LOG_RING_BYTES + 0u);
    if (wr > XRING_SHUB_LOG_RING_BYTES) return;
    xring_shub_log_spans_t sp = {};
    if (!xring_shub_log_tail_spans(XRING_SHUB_LOG_RING_BYTES, wr, 92u, wr > 0u, &sp)) return;
    char tmp[96];
    size_t pos = 0u;
    auto copySpan = [&](size_t off, size_t len) {
        if (len == 0u) return;
        arm64CleanInvalPoC(gAls.winLogRing.va + off, len);
        for (size_t i = 0u; i < len && pos + 1u < sizeof(tmp); ++i) {
            uint8_t c = gAls.winLogRing.va[off + i];
            tmp[pos++] = (c >= 0x20u && c <= 0x7Eu) ? static_cast<char>(c) : ' ';
        }
    };
    copySpan(sp.off1, sp.len1);
    copySpan(sp.off2, sp.len2);
    tmp[pos] = '\0';
    IOLockLock(gAls.lock);
    memcpy(gAls.logTail, tmp, sizeof(gAls.logTail));
    IOLockUnlock(gAls.lock);
}

static void handleAdtPacket(const xring_adt_pkt_view_t *pkt, void *)
{
    if (!pkt) return;
    if (pkt->type == XRING_ADT_TYPE_RSP) {
        xring_xrs_rsp_t rsp = {};
        if (xring_xrs_decode_rsp(pkt->data, pkt->data_len, &rsp) == 0) {
            gAls.rspStatus = static_cast<uint32_t>(rsp.status);
            printf("[JINGHU_ALS] shub RSP id=%u act=%u st=%d\n",
                   rsp.sensor_id, static_cast<unsigned>(rsp.req_action), rsp.status);
        }
        return;
    }
    if (pkt->type != XRING_ADT_TYPE_NORMAL || !pkt->data || pkt->data_len < XRING_XRS_EVT_HDR_BYTES) {
        return;
    }
    xring_xrs_event_view_t evt = {};
    if (xring_xrs_decode_event_hdr(pkt->data, pkt->data_len, &evt) != 0) return;

    if (evt.event_type == XRING_XRS_EVT_SENSOR_INFO_RSP) {
        gAls.discDone = true;
        const size_t cnt = evt.data_len / XRING_XRS_SENSOR_INFO_WIRE_BYTES;
        printf("[JINGHU_ALS] info_rsp sid=0x%x len=%u cnt=%u\n",
               evt.sensor_id, static_cast<unsigned>(evt.data_len), static_cast<unsigned>(cnt));
        for (size_t i = 0u; i < cnt; ++i) {
            const uint8_t *rec = evt.data + i * XRING_XRS_SENSOR_INFO_WIRE_BYTES;
            uint32_t xrId  = xring_shub_rd_u32_le(rec + 0x00u);
            int32_t  atype = static_cast<int32_t>(xring_shub_rd_u32_le(rec + 0x8Cu));
            uint32_t flags = xring_shub_rd_u32_le(rec + 0xC0u);
            char name[32] = {};
            for (unsigned k = 0u; k < 31u; ++k) {
                uint8_t c = rec[0x04u + k];
                if (c == 0u) break;
                name[k] = (c >= 0x20u && c <= 0x7Eu) ? static_cast<char>(c) : '?';
            }
            printf("[JINGHU_ALS]   sensor[%u]: xr_id=%u type=%d flags=0x%x name='%s'\n",
                   static_cast<unsigned>(i), xrId, atype, flags, name);
            if (atype == static_cast<int32_t>(kAndroidTypeLight) && xrId != 0u) {
                if (!gAls.lightFound || (flags & 1u) == 0u) {
                    gAls.lightFound  = true;
                    gAls.lightId     = xrId;
                    gAls.lightFlags  = flags;
                    gAls.lightWakeup = (flags & 1u) ? 1u : 0u;
                    memcpy(gAls.lightName, name, sizeof(gAls.lightName));
                }
            } else if (atype == static_cast<int32_t>(kAndroidTypeAccel) && xrId != 0u && gAls.accelId == 0u) {
                gAls.accelId = xrId;
            }
        }
        return;
    }

    if ((evt.event_type != XRING_XRS_EVT_DATA_NON_WAKEUP && evt.event_type != XRING_XRS_EVT_DATA_WAKEUP) ||
        !evt.data || evt.data_len < 12u) {
        return;
    }

    if (gAls.lightId != 0u && evt.sensor_id == gAls.lightId) {
        /* Log first 5 raw samples so we can verify exact stk3bcx payload layout on live silicon */
        if (gAls.samples < 5u) {
            printf("[JINGHU_ALS] sample #%u id=%u len=%u raw16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                   gAls.samples + 1u, evt.sensor_id, static_cast<unsigned>(evt.data_len),
                   evt.data[0], evt.data[1], evt.data[2], evt.data[3],
                   evt.data[4], evt.data[5], evt.data[6], evt.data[7],
                   evt.data[8], evt.data[9], evt.data[10], evt.data[11],
                   evt.data_len > 12u ? evt.data[12] : 0u,
                   evt.data_len > 13u ? evt.data[13] : 0u,
                   evt.data_len > 14u ? evt.data[14] : 0u,
                   evt.data_len > 15u ? evt.data[15] : 0u);
        }
        /* Standard XRING SensorHub data record: [0..7]=timestamp_ns (i64), [8..11]=f32 value0 (lux) */
        const uint32_t f32Bits = xring_shub_rd_u32_le(evt.data + 8u);
        uint32_t mlux = 0u;
        if (f32LuxToMlux(f32Bits, &mlux)) {
            const uint32_t lux = (mlux + 500u) / 1000u;
            IOLockLock(gAls.lock);
            gAls.samples++;
            gAls.lastRawF32 = f32Bits;
            gAls.lastMlux   = mlux;
            gAls.lastLux    = lux;
            const int32_t inj = gAls.injectLux;
            IOLockUnlock(gAls.lock);
            if (inj < 0) {
                sheng_als_hid_report_lux(mlux);
            }
            if (gAls.samples <= 5u) {
                printf("[JINGHU_ALS] decoded #%u f32=0x%08x -> %u mlux (%u lux) hid_active=%d\n",
                       gAls.samples, f32Bits, mlux, lux, sheng_als_hid_active());
            }
        }
    }
}

static void dispatchRxMsg(uint8_t vcId, const xring_ipc_rx_msg_t &msg)
{
    __atomic_add_fetch(&gAls.rxPkts, 1u, __ATOMIC_RELAXED);
    if (vcId == XRING_SHUB_IPC_VC_DEFAULT) {
        if (msg.header.tag == XRING_SH_TAG_PM_AP_SR && msg.header.cmd == XRING_SH_CMD_BOOT_STATE) {
            xring_shub_boot_msg_t bm = {};
            if (xring_shub_decode_boot_state_pkt(&msg, &bm) == 0) {
                printf("[JINGHU_ALS] shub boot_state=0x%04x rec=0x%02x\n",
                       static_cast<unsigned>(bm.boot_state), static_cast<unsigned>(bm.recovery_state));
                if (bm.boot_state == XRING_SH_BOOT_APP_INIT_END) gAls.bootEndSeen = true;
            }
        }
        return;
    }
    if (vcId == XRING_SHUB_IPC_VC_DATA && msg.header.tag == XRING_SH_TAG_SENSOR_FRAMEWORK) {
        if (msg.pkt_type == XRING_IPC_PKT_TYPE_SHORT || msg.pkt_type == XRING_IPC_PKT_TYPE_LONG) {
            if (msg.payload && msg.payload_len > 0u) {
                (void)xring_adt_parse_ipc_stream(msg.payload, msg.payload_len,
                                                 msg.header.cmd, handleAdtPacket, nullptr);
            }
        } else if (msg.pkt_type == XRING_IPC_PKT_TYPE_SHM && gAls.winSh2Ap.va) {
            if (msg.shm_offset <= gAls.winSh2Ap.len &&
                msg.shm_len <= gAls.winSh2Ap.len - msg.shm_offset &&
                msg.shm_len >= XRING_SHUB_SHM_HDR_BYTES) {
                uint8_t *slot = gAls.winSh2Ap.va + msg.shm_offset;
                arm64CleanInvalPoC(slot, msg.shm_len);
                xring_shub_shm_hdr_t shdr = {};
                const uint8_t *spl = nullptr;
                size_t splen = 0u;
                if (xring_shub_shm_decode(slot, msg.shm_len, &shdr, &spl, &splen) == 0 && shdr.bf == 1u) {
                    (void)xring_adt_parse_ipc_stream(spl, splen, msg.header.cmd, handleAdtPacket, nullptr);
                }
            }
        }
    }
}

static void drainMailboxes()
{
    if (!gAls.winLpisIpc.va) return;
    xring_pl320_io_t io = { winRd32Cb, winWr32Cb, delayUsCb, &gAls.winLpisIpc };
    xring_pl320_vc_cfg_t vc42 = xring_shub_vc_cfg_default();
    xring_pl320_vc_cfg_t vc40 = xring_shub_vc_cfg_data();
    uint8_t frame[XRING_IPC_MAX_PKT_BYTES];
    xring_ipc_rx_msg_t msg;

    unsigned burst = 0u;
    unsigned longWait = 0u;
    while (burst < 32u) {
        bool any = false;
        if (xring_pl320_rx_poll(&io, &vc42, frame) == 1) {
            any = true;
            if (xring_ipc_rx_feed_frame(&gAls.rx42, frame, &msg) == 1) {
                dispatchRxMsg(XRING_SHUB_IPC_VC_DEFAULT, msg);
            }
        }
        if (xring_pl320_rx_poll(&io, &vc40, frame) == 1) {
            any = true;
            if (xring_ipc_rx_feed_frame(&gAls.rx40, frame, &msg) == 1) {
                dispatchRxMsg(XRING_SHUB_IPC_VC_DATA, msg);
            }
        }
        if (any) {
            burst++;
            continue;
        }
        if ((gAls.rx40.in_long != 0u || gAls.rx42.in_long != 0u) && longWait < 400u) {
            IODelay(50u);
            longWait++;
            continue;
        }
        break;
    }
}

static bool stageJinghuDts()
{
    if (!gAls.winDts.va || !gAls.winLogRing.va) return false;
    arm64CleanInvalPoC(gAls.winDts.va, 64u);
    uint32_t existingSize = xring_shub_rd_u32_le(gAls.winDts.va);
    bool needStage = (existingSize == 0u);
    if (existingSize == XRING_SH_BSP_DTS_SIZE_A17 || existingSize == XRING_SH_BSP_DTS_SIZE_V66) {
        const uint8_t *app = gAls.winDts.va + existingSize;
        arm64CleanInvalPoC(app, 128u);
        if (!xring_shub_app_dts_header_is_valid(app, 128u)) {
            needStage = true;
        }
    }
    if (needStage) {
        constexpr size_t kCap = 8192u;
        uint8_t *tmp = reinterpret_cast<uint8_t *>(IOMalloc(kCap));
        if (!tmp) return false;
        uint64_t nowNs = monotonicNowNs();
        /* O81A/O80 A17 DTS already includes jinghu's exact stk3bcx (I2C 0x12 @ 0x48, id 0x3E=0x93) */
        size_t written = xring_shub_build_o81a_dts(tmp, kCap, 0u, nowNs, nowNs, nowNs, 0u);
        if (written == 0u || written > gAls.winDts.len) {
            IOFree(tmp, kCap);
            return false;
        }
        memcpy(gAls.winDts.va, tmp, written);
        arm64CleanInvalPoC(gAls.winDts.va, written);
        IOFree(tmp, kCap);
        printf("[JINGHU_ALS] staged A17 stk3bcx DTS (%u B, prev=0x%x)\n",
               static_cast<unsigned>(written), existingSize);
    } else {
        printf("[JINGHU_ALS] reusing warm SHUB DTS (bsp_sz=0x%x)\n", existingSize);
    }
    memset(gAls.winLogRing.va + XRING_SHUB_LOG_RING_BYTES, 0, XRING_SHUB_LOG_HDR_BYTES);
    arm64CleanInvalPoC(gAls.winLogRing.va + XRING_SHUB_LOG_RING_BYTES, XRING_SHUB_LOG_HDR_BYTES);
    return true;
}

static void alsWorker(void *, wait_result_t)
{
    /* Wait 4 s for ShengAlsHidService & SPMI to settle */
    IOSleep(4000);

    bool ok =
        mapDevWin(&gAls.winActrl, XRING_LPIS_ACTRL_BASE, 0x1000u, XRING_LPIS_ACTRL_NS_LIMIT) &&
        mapDevWin(&gAls.winLpisIpc, XRING_LPIS_IPC_NS_BASE, XRING_LPIS_IPC_NS_SIZE, XRING_LPIS_IPC_NS_SIZE) &&
        mapNsDramWin(&gAls.winLogRing, XRING_SHUB_NS_DDR_LOG, XRING_SHUB_NS_DDR_LOG_SIZE) &&
        mapNsDramWin(&gAls.winDts, XRING_SHUB_NS_DDR_DTS, XRING_SH_DTS_WINDOW_BYTES) &&
        mapNsDramWin(&gAls.winAp2Sh, XRING_SHUB_NS_DDR_IPC_AP2SH, XRING_SHUB_SHM_AP2SH_SIZE) &&
        mapNsDramWin(&gAls.winSh2Ap, XRING_SHUB_NS_DDR_IPC_SH2AP, XRING_SHUB_SHM_SH2AP_SIZE);

    if (!ok) {
        gAls.stage = 5u;
        printf("[JINGHU_ALS] FAIL: NS window mapping failed\n");
        thread_terminate(current_thread());
        return;
    }

    uint32_t p0 = winRd32Cb(&gAls.winLpisIpc, 0xFE0u) & 0xFFu;
    uint32_t p1 = winRd32Cb(&gAls.winLpisIpc, 0xFE4u) & 0xFFu;
    uint32_t p2 = winRd32Cb(&gAls.winLpisIpc, 0xFE8u) & 0xFFu;
    uint32_t p3 = winRd32Cb(&gAls.winLpisIpc, 0xFECu) & 0xFFu;
    gAls.pl320Id = p0 | (p1 << 8) | (p2 << 16) | (p3 << 24);
    gAls.stage = 1u;

    if (gAls.pl320Id != XRING_PL320_PERIPHID) {
        gAls.stage = 5u;
        printf("[JINGHU_ALS] FAIL: PL320 ID 0x%08x != 0x%08x\n", gAls.pl320Id, XRING_PL320_PERIPHID);
        thread_terminate(current_thread());
        return;
    }

    xring_ipc_rx_reasm_init(&gAls.rx40);
    xring_ipc_rx_reasm_init(&gAls.rx42);
    ensureSensorPmicRails();

    xring_pl320_io_t actrlIo = { winRd32Cb, winWr32Cb, delayUsCb, &gAls.winActrl };
    uint32_t stat = 0u;
    bool ready = xring_shub_check_sys_status_ready(&actrlIo, &stat);
    gAls.sysStat = stat;

    if (!ready) {
        gAls.stage = 2u;
        if (stageJinghuDts()) {
            xring_pl320_vc_cfg_t vc42 = xring_shub_vc_cfg_default();
            int rcTs = sendLpisMsg(vc42, &gAls.seq42, XRING_SH_TAG_TIME_SYNC, XRING_SH_CMD_TIME_UPDATE, nullptr, 0u);
            int rcPr = -1;
            for (unsigned r = 0u; r < 8u; ++r) {
                rcPr = sendLpisMsg(vc42, &gAls.seq42, XRING_SH_TAG_A17_BOOT_PROBE, XRING_SH_CMD_A17_BOOT_PROBE, nullptr, 0u);
                if (rcPr == 0) break;
                IODelay(1500u);
            }
            printf("[JINGHU_ALS] SHUB boot trigger ts=%d probe=%d\n", rcTs, rcPr);

            bool fallbackSent = false;
            for (unsigned t = 0u; t < 125u; ++t) {
                drainMailboxes();
                ready = xring_shub_check_sys_status_ready(&actrlIo, &stat);
                gAls.sysStat = stat;
                if (ready || gAls.bootEndSeen) {
                    ready = true;
                    break;
                }
                if (!fallbackSent && t == 50u) {
                    fallbackSent = true;
                    (void)sendLpisMsg(vc42, &gAls.seq42, XRING_SH_TAG_PM_AP_SR, XRING_SH_CMD_PM_AP_SR_ON, nullptr, 0u);
                    (void)sendLpisMsg(vc42, &gAls.seq42, XRING_SH_TAG_PM_SCREEN_EVENT, XRING_SH_CMD_PM_SCREEN_ON, nullptr, 0u);
                    (void)sendLpisMsg(vc42, &gAls.seq42, XRING_SH_TAG_WKUP_SH_TEST, XRING_SH_CMD_WKUP_SH_TEST, nullptr, 0u);
                }
                IOSleep(20);
            }
        }
    }

    printf("[JINGHU_ALS] SHUB ready=%u sys_stat=0x%08x pl320=0x%08x\n",
           ready ? 1u : 0u, gAls.sysStat, gAls.pl320Id);

    if (ready) {
        gAls.stage = 3u;
        /* Discover LIGHT (5) and ACCEL (1) */
        static const uint32_t kTypes[2] = { kAndroidTypeLight, kAndroidTypeAccel };
        for (unsigned s = 0u; s < 2u; ++s) {
            gAls.discDone = false;
            int rcQ = sendGetSensorInfo(kTypes[s]);
            printf("[JINGHU_ALS] getSensorInfo(type=%u) rc=%d\n", kTypes[s], rcQ);
            for (unsigned w = 0u; w < 25u && !gAls.discDone; ++w) {
                drainMailboxes();
                if (gAls.discDone) break;
                IOSleep(20);
            }
        }

        if (!gAls.lightFound) {
            captureLogTail();
            printf("[JINGHU_ALS] LIGHT not in discovery -> trying fallback id=%u (log='%s')\n",
                   kDefaultLightId, gAls.logTail);
            gAls.lightId = kDefaultLightId;
        }

        int rcEn = sendSensorReq(gAls.lightId, XRING_XRS_ACT_ENABLE,
                                 static_cast<uint8_t>(gAls.lightWakeup), XRING_XRS_PERIOD_5HZ_NS);
        printf("[JINGHU_ALS] ENABLE LIGHT id=%u found=%u wk=%u @ 5Hz rc=%d hid_active=%d\n",
               gAls.lightId, gAls.lightFound ? 1u : 0u, gAls.lightWakeup, rcEn, sheng_als_hid_active());
        gAls.stage = 4u;
    } else {
        captureLogTail();
        gAls.stage = 5u;
        printf("[JINGHU_ALS] SHUB not ready (sys_stat=0x%08x, log='%s') — keeping HID inject alive\n",
               gAls.sysStat, gAls.logTail);
    }

    /* Seed initial 0-lux sample if hardware stays dark (0 lux on-change sensor in a dark room!)
     * so CoreBrightness receives an immediate initial event and unlocks Auto-Brightness UI. */
    IOSleep(600);
    drainMailboxes();
    if (gAls.samples == 0u && gAls.injectLux < 0) {
        sheng_als_hid_report_lux(0u);
    }

    uint32_t idleTicks = 0u;
    for (;;) {
        if (__atomic_load_n(&sheng_system_sleeping, __ATOMIC_ACQUIRE) != 0u) {
            IOSleep(250);
            continue;
        }
        if (gAls.stage == 4u) {
            drainMailboxes();
        }
        idleTicks++;
        if ((idleTicks % 100u) == 0u) {
            captureLogTail();
        }
        IOSleep(100);
    }
}

} // namespace

extern "C" size_t jinghu_als_format_status(char *out, size_t cap)
{
    if (!out || cap == 0u) return 0u;
    if (!gAls.started || !gAls.lock) {
        int n = snprintf(out, cap, "started=0");
        return (n > 0) ? static_cast<size_t>(n) : 0u;
    }
    IOLockLock(gAls.lock);
    const uint32_t stage = gAls.stage;
    const uint32_t pl320 = gAls.pl320Id;
    const uint32_t sstat = gAls.sysStat;
    const uint8_t  l3 = gAls.pmicL3, m4 = gAls.pmicM4, h6 = gAls.pmicH6;
    const uint32_t lid = gAls.lightId;
    const bool     lfound = gAls.lightFound;
    const uint32_t lflags = gAls.lightFlags;
    const uint32_t accId = gAls.accelId;
    const uint32_t samp = gAls.samples;
    const uint32_t f32 = gAls.lastRawF32;
    const uint32_t mlux = gAls.lastMlux;
    const uint32_t lux = gAls.lastLux;
    const int32_t  inj = gAls.injectLux;
    const uint32_t tx = gAls.txPkts;
    const uint32_t rx = gAls.rxPkts;
    char lname[32];
    memcpy(lname, gAls.lightName, sizeof(lname));
    IOLockUnlock(gAls.lock);

    int n = snprintf(out, cap,
             "stage=%u pl320=0x%08x sys=0x%x pmic=%02x/%02x/%02x light(id=%u,f=%u,fl=0x%x,n=%s) acc=%u "
             "samp=%u f32=0x%08x lux=%u mlux=%u inj=%d ipc=%u/%u hid(act=%d,in=%d,disp=%d,copy=%d,set=%d,last=%d,int=%d)",
             stage, pl320, sstat, l3, m4, h6, lid, lfound ? 1u : 0u, lflags, lname[0] ? lname : "none", accId,
             samp, f32, lux, mlux, inj, tx, rx,
             sheng_als_hid_active(), native_als_hid_stats[1], native_als_hid_stats[2],
             native_als_hid_stats[3], native_als_hid_stats[4], native_als_hid_stats[5],
             native_als_hid_stats[6]);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

extern "C" int jinghu_als_inject_ctrl(int set, int val)
{
    if (!gAls.started || !gAls.lock) return -1;
    if (!set) {
        IOLockLock(gAls.lock);
        int cur = gAls.injectLux;
        IOLockUnlock(gAls.lock);
        return cur;
    }
    if (val < -1) val = -1;
    if (val > 100000) val = 100000;
    IOLockLock(gAls.lock);
    gAls.injectLux = val;
    const uint32_t liveMlux = gAls.lastMlux;
    IOLockUnlock(gAls.lock);
    if (val >= 0) {
        sheng_als_hid_report_lux(static_cast<uint32_t>(val) * 1000u);
        printf("[JINGHU_ALS] inject=%d lux (%u mlux) -> ShengAlsHidService\n",
               val, static_cast<uint32_t>(val) * 1000u);
    } else {
        sheng_als_hid_report_lux(liveMlux);
        printf("[JINGHU_ALS] inject cleared -> live %u mlux\n", liveMlux);
    }
    return val;
}

extern "C" void sheng_thermal_probe(void)
{
    if (gAls.started) return;
    gAls.started = true;
    gAls.lock   = IOLockAlloc();
    gAls.txLock = IOLockAlloc();

    uint32_t alsEn = 1u;
    (void)PE_parse_boot_argn("als", &alsEn, sizeof(alsEn));
    if (alsEn == 0u) {
        printf("[JINGHU_ALS] disabled by als=0\n");
        return;
    }

    thread_t th = nullptr;
    if (kernel_thread_start(alsWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}
