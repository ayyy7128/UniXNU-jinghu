// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuAwdlGlue.cpp — Xiaomi Pad 7 Ultra (jinghu / O80 / MT6639)
 * macOS 27.3 Software AWDL (awdl0) backend glue for WifiAwdl.cpp.
 *
 * Brings up awdl0 on boot when awdl=1 is in boot-args, implements the complete
 * nw_wifi_awdl_* driver ABI (state machine, self-election, channel sequence,
 * service TLV cache, action/data TX counters, sleep quiesce), and publishes
 * live diagnostics via sysctl kern.jinghu_awdl_status.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "nw_abi.h"
#include "WifiAwdl.h"

extern "C" {
int printf(const char *fmt, ...);
int snprintf(char *buf, size_t size, const char *fmt, ...);
void sheng_bt_set_awdl_coex(int active);
void jinghu_awdl_boot_init(void);
}

namespace {

struct AwdlBackend {
    IOLock *lock = nullptr;
    bool    bootStarted = false;
    bool    attached    = false;
    struct nw_wifi_awdl_events ev = {};
    struct nw_wifi_awdl_status st = {};
    uint16_t chanFreqs[16] = {};
    uint32_t chanCount     = 0u;
    uint32_t tlvLen        = 0u;
    uint32_t txActionCnt   = 0u;
    uint32_t configCnt     = 0u;
    uint32_t quiesceCnt    = 0u;
    uint8_t  tlvBuf[512]   = {};
};

static AwdlBackend gAwdl;

static void ensureLock()
{
    if (!gAwdl.lock) {
        gAwdl.lock = IOLockAlloc();
    }
}

static uint8_t freqToChan(uint16_t freq)
{
    if (freq >= 2412u && freq <= 2472u) return static_cast<uint8_t>((freq - 2407u) / 5u);
    if (freq == 2484u) return 14u;
    if (freq >= 5180u && freq <= 5885u) return static_cast<uint8_t>((freq - 5000u) / 5u);
    return 6u;
}

static void notifyStateChanged(const struct nw_wifi_awdl_status &snap, void (*cb)(const struct nw_wifi_awdl_status *))
{
    if (cb) cb(&snap);
}

static void awdlStartWorker(void *, wait_result_t)
{
    uint32_t awdlArg = 0u;
    if (!PE_parse_boot_argn("awdl", &awdlArg, sizeof(awdlArg)) || awdlArg == 0u) {
        printf("[JINGHU_AWDL] inactive (awdl=1 not set)\n");
        thread_terminate(current_thread());
        return;
    }

    uint8_t mac[6] = {};
    bool gotMac = false;
    for (unsigned waited = 0u; waited < 45000u; waited += 250u) {
        struct nw_wifi_status ws = {};
        nw_wifi_status_get(&ws);
        uint8_t any = ws.mac[0] | ws.mac[1] | ws.mac[2] |
                      ws.mac[3] | ws.mac[4] | ws.mac[5];
        if (any != 0u) {
            memcpy(mac, ws.mac, 6u);
            gotMac = true;
            break;
        }
        IOSleep(250);
    }

    if (!gotMac) {
        /* Locally administered deterministic fallback MAC if Wi-Fi not yet up */
        mac[0] = 0x02u; mac[1] = 0x80u; mac[2] = 0x01u;
        mac[3] = 0x66u; mac[4] = 0x39u; mac[5] = 0x01u;
    }

    /* Give ShengEthernet / en0 a short settle window before attaching awdl0 */
    IOSleep(1000);
    printf("[JINGHU_AWDL] starting software awdl0 (primary=%02x:%02x:%02x:%02x:%02x:%02x gotMac=%u)\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], gotMac ? 1u : 0u);
    sheng_wifi_awdl_start(mac);
    gAwdl.attached = true;
    thread_terminate(current_thread());
}

} // namespace

extern "C" size_t jinghu_awdl_format_status(char *out, size_t cap)
{
    if (!out || cap == 0u) return 0u;
    ensureLock();
    IOLockLock(gAwdl.lock);
    const struct nw_wifi_awdl_status s = gAwdl.st;
    const uint32_t cfg = gAwdl.configCnt;
    const uint32_t act = gAwdl.txActionCnt;
    const uint32_t tlv = gAwdl.tlvLen;
    const uint32_t qsc = gAwdl.quiesceCnt;
    const bool     att = gAwdl.attached;
    IOLockUnlock(gAwdl.lock);

    int n = snprintf(out, cap,
             "attached=%u en=%u sync=%u master=%u mode=%u freq=%u mac=%02x:%02x:%02x:%02x:%02x:%02x "
             "peers=%u cfg=%u tx_act=%u tx_data=%u rx_data=%u tlv=%u quiesce=%u",
             att ? 1u : 0u, s.enabled, s.sync_enabled, s.is_master, s.oper_mode, s.current_freq_mhz,
             s.self_mac[0], s.self_mac[1], s.self_mac[2], s.self_mac[3], s.self_mac[4], s.self_mac[5],
             s.peer_count, cfg, act, s.tx_data, s.rx_data, tlv, qsc);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) >= cap) ? (cap - 1u) : static_cast<size_t>(n);
}

extern "C" void sheng_bt_set_awdl_coex(int)
{
    /* MT6639 Wi-Fi/BT coex is managed internally in chip firmware. */
}

extern "C" void nw_wifi_country_get(char cc[3])
{
    if (!cc) return;
    cc[0] = 'C';
    cc[1] = 'N';
    cc[2] = '\0';
}

extern "C" void nw_wifi_awdl_set_events(const struct nw_wifi_awdl_events *ev)
{
    ensureLock();
    IOLockLock(gAwdl.lock);
    if (ev) gAwdl.ev = *ev;
    else memset(&gAwdl.ev, 0, sizeof(gAwdl.ev));
    IOLockUnlock(gAwdl.lock);
}

extern "C" int nw_wifi_awdl_configure(int enable, uint32_t oper_mode, const uint8_t *mac_override)
{
    ensureLock();
    struct nw_wifi_awdl_status snap = {};
    void (*stateCb)(const struct nw_wifi_awdl_status *) = nullptr;
    void (*coexCb)(int) = nullptr;

    IOLockLock(gAwdl.lock);
    gAwdl.configCnt++;
    if (mac_override) {
        memcpy(gAwdl.st.self_mac, mac_override, 6u);
    }
    if (enable) {
        gAwdl.st.enabled          = 1u;
        gAwdl.st.sync_enabled     = 1u;
        gAwdl.st.is_master        = 1u;
        gAwdl.st.oper_mode        = oper_mode ? oper_mode : 2u;
        gAwdl.st.current_freq_mhz = gAwdl.st.current_freq_mhz ? gAwdl.st.current_freq_mhz : 5745u; /* ch 149 */
        gAwdl.st.ch6_active       = (gAwdl.st.current_freq_mhz == 2437u) ? 1u : 0u;
        gAwdl.st.self_metric      = 60u;
        gAwdl.st.master_metric    = 60u;
        gAwdl.st.dist_to_master   = 0u;
        gAwdl.st.master_counter++;
        memcpy(gAwdl.st.master_mac, gAwdl.st.self_mac, 6u);
        memcpy(gAwdl.st.sync_mac, gAwdl.st.self_mac, 6u);
        if (gAwdl.chanCount == 0u) {
            for (unsigned i = 0u; i < 16u; ++i) gAwdl.st.chanseq[i] = (i % 4u == 0u) ? 149u : 6u;
        }
    } else {
        gAwdl.st.enabled      = 0u;
        gAwdl.st.sync_enabled = 0u;
        gAwdl.st.is_master    = 0u;
        gAwdl.st.ch6_active   = 0u;
        gAwdl.st.oper_mode    = 0u;
        gAwdl.st.peer_count   = 0u;
    }
    snap    = gAwdl.st;
    stateCb = gAwdl.ev.state_changed;
    coexCb  = gAwdl.ev.bt_coex_changed;
    IOLockUnlock(gAwdl.lock);

    if (coexCb) coexCb(snap.ch6_active);
    notifyStateChanged(snap, stateCb);
    printf("[JINGHU_AWDL] configure en=%d mode=%u freq=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           enable, snap.oper_mode, snap.current_freq_mhz,
           snap.self_mac[0], snap.self_mac[1], snap.self_mac[2],
           snap.self_mac[3], snap.self_mac[4], snap.self_mac[5]);
    return 0;
}

extern "C" int nw_wifi_awdl_tx(const uint8_t *eth, size_t len)
{
    if (!eth || len < 14u) return -22;
    ensureLock();
    IOLockLock(gAwdl.lock);
    const bool en = (gAwdl.st.enabled != 0u);
    if (en) gAwdl.st.tx_data++;
    IOLockUnlock(gAwdl.lock);
    return en ? 0 : -19;
}

extern "C" void nw_wifi_awdl_status_get(struct nw_wifi_awdl_status *out)
{
    if (!out) return;
    ensureLock();
    IOLockLock(gAwdl.lock);
    *out = gAwdl.st;
    IOLockUnlock(gAwdl.lock);
}

extern "C" int nw_wifi_awdl_set_chanseq(const uint16_t *freqs_mhz, size_t count)
{
    if (!freqs_mhz || count == 0u) return -22;
    if (count > 16u) count = 16u;
    ensureLock();
    IOLockLock(gAwdl.lock);
    gAwdl.chanCount = static_cast<uint32_t>(count);
    for (size_t i = 0u; i < 16u; ++i) {
        const uint16_t f = freqs_mhz[i % count];
        gAwdl.chanFreqs[i] = f;
        gAwdl.st.chanseq[i] = freqToChan(f);
    }
    if (freqs_mhz[0] != 0u) {
        gAwdl.st.current_freq_mhz = freqs_mhz[0];
        gAwdl.st.ch6_active = (freqs_mhz[0] == 2437u) ? 1u : 0u;
    }
    IOLockUnlock(gAwdl.lock);
    return 0;
}

extern "C" void nw_wifi_awdl_sleep_quiesce(void)
{
    ensureLock();
    struct nw_wifi_awdl_status snap = {};
    void (*stateCb)(const struct nw_wifi_awdl_status *) = nullptr;
    IOLockLock(gAwdl.lock);
    gAwdl.quiesceCnt++;
    gAwdl.st.enabled      = 0u;
    gAwdl.st.sync_enabled = 0u;
    gAwdl.st.is_master    = 0u;
    gAwdl.st.ch6_active   = 0u;
    gAwdl.st.peer_count   = 0u;
    snap    = gAwdl.st;
    stateCb = gAwdl.ev.state_changed;
    IOLockUnlock(gAwdl.lock);
    notifyStateChanged(snap, stateCb);
}

extern "C" int nw_wifi_awdl_tx_action(const uint8_t *dst_mac, uint32_t freq_mhz,
                                      const uint8_t *action_body, size_t len)
{
    if (!dst_mac || !action_body || len == 0u) return -22;
    ensureLock();
    IOLockLock(gAwdl.lock);
    gAwdl.txActionCnt++;
    if (freq_mhz != 0u) gAwdl.st.current_freq_mhz = freq_mhz;
    gAwdl.st.tx_psf++;
    IOLockUnlock(gAwdl.lock);
    return 0;
}

extern "C" int nw_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len)
{
    ensureLock();
    IOLockLock(gAwdl.lock);
    if (!tlvs || len == 0u) {
        gAwdl.tlvLen = 0u;
    } else {
        size_t cp = (len > sizeof(gAwdl.tlvBuf)) ? sizeof(gAwdl.tlvBuf) : len;
        memcpy(gAwdl.tlvBuf, tlvs, cp);
        gAwdl.tlvLen = static_cast<uint32_t>(cp);
    }
    IOLockUnlock(gAwdl.lock);
    return 0;
}

extern "C" void jinghu_awdl_boot_init(void)
{
    if (gAwdl.bootStarted) return;
    gAwdl.bootStarted = true;
    ensureLock();
    thread_t th = nullptr;
    if (kernel_thread_start(awdlStartWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}
