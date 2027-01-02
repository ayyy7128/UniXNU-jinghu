/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * JinghuBtSleepHealCore.h (bt@2.7g-heal) — Pure C11/C++ Freestanding Core for
 * MT6639 Bluetooth True-Platform-Sleep Resilience & Bounded Self-Healing on
 * Xiaomi Pad 7 Ultra (jinghu / O80 / XRING O1).
 *
 * Prevents post-sleep / mid-session BT wedge where bluetoothd loops forever on
 * HCI_Reset (0x0C03) STATUS 621 timeout:
 *   1. Tracks sleep/wake lifecycle cleanly (resets elapsed TX silence timers on
 *      wake so sleep duration never causes false-positive recovery).
 *   2. Detects UART3 register loss across platform sleep (LSR==0xFF or LCR 8N1
 *      cleared), consecutive TX timeout drops (>=3), or unanswered host HCI
 *      commands (0xFF wakeup probe at 2.0s; bounded BT-only recovery at 4.5s or
 *      2 consecutive unanswered HCI_Reset 0x0C03).
 *   3. Enforces anti-storm cooldown (15 s) and max consecutive auto-recovery
 *      budget (5, reset to 0 on any healthy RX frame or manual sysctl reset).
 *
 * Constraints:
 *   - Pure freestanding C11/C++: 0 libc, 0 heap, 0 FP/SIMD, 0 XNU headers.
 */
#ifndef JINGHU_BT_SLEEP_HEAL_CORE_H
#define JINGHU_BT_SLEEP_HEAL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XR_BT_HEAL_WAKE_BYTE_US         2000000ULL  /* 2.0 s silence -> send 0xFF wake byte */
#define XR_BT_HEAL_SILENT_RECOVER_US    4500000ULL  /* 4.5 s silence -> BT-only recovery (before 10s STATUS 621) */
#define XR_BT_HEAL_COOLDOWN_US          15000000ULL /* 15.0 s minimum interval between auto-recoveries */
#define XR_BT_HEAL_MAX_CONSEC           5u          /* max consecutive auto-recoveries without healthy RX */
#define XR_BT_HEAL_TX_DROP_THRESH       3u          /* consecutive TX timeout drops -> recover */
#define XR_BT_HEAL_HCI_RESET_OP         0x0C03u

typedef enum XrBtHealReason {
    XR_BT_HEAL_NONE       = 0u,
    XR_BT_HEAL_UART_LOST  = 1u,
    XR_BT_HEAL_HCI_SILENT = 2u,
    XR_BT_HEAL_PUMP_DEAD  = 3u,
    XR_BT_HEAL_TX_DROPS   = 4u,
    XR_BT_HEAL_MANUAL     = 5u,
} XrBtHealReason;

typedef enum XrBtHealAction {
    XrBtHealActNone     = 0u,
    XrBtHealActWakeByte = 1u,
    XrBtHealActRecover  = 2u,
} XrBtHealAction;

typedef struct XrBtHealWatchdog {
    bool     sleeping;
    bool     wake_probe_pending;
    bool     wake_byte_sent_for_streak;
    uint8_t  last_reason;

    uint32_t sleep_count;
    uint32_t wake_count;
    uint32_t wake_bytes_sent;
    uint32_t tx_cmds_since_rx;
    uint32_t hci_reset_streak;
    uint32_t consec_tx_drops;

    uint32_t consec_recoveries;
    uint32_t total_recoveries;
    uint32_t total_recovery_ok;
    uint32_t total_recovery_fail;
    uint32_t cooldown_skips;
    uint32_t budget_exhausted;

    uint64_t first_unanswered_tx_us;
    uint64_t last_rx_us;
    uint64_t last_recovery_us;
} XrBtHealWatchdog;

static inline const char *xr_bt_heal_reason_name(uint32_t r)
{
    switch (r) {
    case XR_BT_HEAL_UART_LOST:  return "uart_lost";
    case XR_BT_HEAL_HCI_SILENT: return "hci_silent";
    case XR_BT_HEAL_PUMP_DEAD:  return "pump_dead";
    case XR_BT_HEAL_TX_DROPS:   return "tx_drops";
    case XR_BT_HEAL_MANUAL:     return "manual";
    default:                    return "none";
    }
}

static inline void xr_bt_heal_init(XrBtHealWatchdog *w)
{
    if (!w) return;
    uint8_t *p = (uint8_t *)w;
    for (size_t i = 0u; i < sizeof(*w); ++i) p[i] = 0u;
}

static inline void xr_bt_heal_on_sleep(XrBtHealWatchdog *w)
{
    if (!w) return;
    w->sleeping = true;
    w->sleep_count++;
}

static inline void xr_bt_heal_on_wake(XrBtHealWatchdog *w, uint64_t now_us)
{
    if (!w) return;
    w->sleeping = false;
    w->wake_count++;
    w->wake_probe_pending = true;
    /* Reset pre-sleep unanswered TX timestamps so sleep duration never false-triggers recovery */
    w->tx_cmds_since_rx = 0u;
    w->hci_reset_streak = 0u;
    w->consec_tx_drops = 0u;
    w->first_unanswered_tx_us = 0ULL;
    w->wake_byte_sent_for_streak = false;
    (void)now_us;
}

static inline void xr_bt_heal_on_tx_cmd(XrBtHealWatchdog *w, const uint8_t *frame, uint16_t len, uint64_t now_us)
{
    if (!w || !frame || len < 4u || frame[0] != 0x01u) return;
    if (w->tx_cmds_since_rx == 0u) {
        w->first_unanswered_tx_us = now_us;
        w->wake_byte_sent_for_streak = false;
    }
    w->tx_cmds_since_rx++;
    const uint16_t op = (uint16_t)frame[1] | ((uint16_t)frame[2] << 8u);
    if (op == XR_BT_HEAL_HCI_RESET_OP) {
        w->hci_reset_streak++;
    }
}

static inline void xr_bt_heal_on_tx_drop(XrBtHealWatchdog *w)
{
    if (!w) return;
    w->consec_tx_drops++;
}

static inline void xr_bt_heal_on_tx_ok(XrBtHealWatchdog *w)
{
    if (!w) return;
    w->consec_tx_drops = 0u;
}

static inline void xr_bt_heal_on_rx_ok(XrBtHealWatchdog *w, uint64_t now_us)
{
    if (!w) return;
    w->last_rx_us = now_us;
    w->tx_cmds_since_rx = 0u;
    w->hci_reset_streak = 0u;
    w->consec_tx_drops = 0u;
    w->first_unanswered_tx_us = 0ULL;
    w->wake_byte_sent_for_streak = false;
    w->consec_recoveries = 0u;
}

static inline void xr_bt_heal_on_client_reconnect(XrBtHealWatchdog *w)
{
    if (!w) return;
    /* Keep hci_reset_streak across bluetoothd crash-loop respawns so 2nd HCI_Reset triggers fast heal,
     * but clear transient drop streak. */
    w->consec_tx_drops = 0u;
}

static inline bool xr_bt_heal_can_auto_recover(XrBtHealWatchdog *w, uint64_t now_us)
{
    if (!w) return false;
    if (w->consec_recoveries >= XR_BT_HEAL_MAX_CONSEC) {
        w->budget_exhausted++;
        return false;
    }
    if (w->last_recovery_us != 0ULL && now_us >= w->last_recovery_us &&
        (now_us - w->last_recovery_us) < XR_BT_HEAL_COOLDOWN_US) {
        w->cooldown_skips++;
        return false;
    }
    return true;
}

static inline void xr_bt_heal_mark_recovery_start(XrBtHealWatchdog *w, uint32_t reason, uint64_t now_us)
{
    if (!w) return;
    w->last_reason = (uint8_t)reason;
    w->last_recovery_us = now_us;
    w->total_recoveries++;
    if (reason == XR_BT_HEAL_MANUAL) {
        w->consec_recoveries = 0u;
    } else {
        w->consec_recoveries++;
    }
    w->wake_probe_pending = false;
    w->tx_cmds_since_rx = 0u;
    w->hci_reset_streak = 0u;
    w->consec_tx_drops = 0u;
    w->first_unanswered_tx_us = 0ULL;
    w->wake_byte_sent_for_streak = false;
}

static inline void xr_bt_heal_mark_recovery_done(XrBtHealWatchdog *w, bool ok)
{
    if (!w) return;
    if (ok) {
        w->total_recovery_ok++;
    } else {
        w->total_recovery_fail++;
    }
}

/*
 * Evaluate UART3 & HCI liveness from btHciPumpWorker (sole UART3 owner).
 *   uart_lsr: DW_APB_UART LSR (0xFF == dead bus)
 *   uart_lcr: DW_APB_UART LCR (lower 2 bits must be 0x03 for 8N1)
 */
static inline XrBtHealAction xr_bt_heal_eval(XrBtHealWatchdog *w,
                                             uint64_t now_us,
                                             uint8_t uart_lsr,
                                             uint8_t uart_lcr,
                                             uint32_t *reason_out)
{
    if (reason_out) *reason_out = XR_BT_HEAL_NONE;
    if (!w || w->sleeping) {
        return XrBtHealActNone;
    }

    /* 1. Hardware UART3 loss across sleep or dead-bus */
    if (uart_lsr == 0xFFu || (uart_lcr & 0x03u) != 0x03u) {
        if (xr_bt_heal_can_auto_recover(w, now_us)) {
            if (reason_out) *reason_out = XR_BT_HEAL_UART_LOST;
            return XrBtHealActRecover;
        }
        return XrBtHealActNone;
    }

    /* 2. Post-wake lightweight 0xFF MT6639 wakeup byte */
    if (w->wake_probe_pending) {
        w->wake_probe_pending = false;
        w->wake_bytes_sent++;
        return XrBtHealActWakeByte;
    }

    /* 3. Consecutive TX timeout drops (CTS stuck deasserted / BGF hung) */
    if (w->consec_tx_drops >= XR_BT_HEAL_TX_DROP_THRESH) {
        if (xr_bt_heal_can_auto_recover(w, now_us)) {
            if (reason_out) *reason_out = XR_BT_HEAL_TX_DROPS;
            return XrBtHealActRecover;
        }
        return XrBtHealActNone;
    }

    /* 4. Unanswered HCI command watchdog */
    if (w->tx_cmds_since_rx > 0u) {
        const uint64_t silent_us = (now_us >= w->first_unanswered_tx_us)
                                       ? (now_us - w->first_unanswered_tx_us)
                                       : 0ULL;
        if (w->hci_reset_streak >= 2u || silent_us >= XR_BT_HEAL_SILENT_RECOVER_US) {
            if (xr_bt_heal_can_auto_recover(w, now_us)) {
                if (reason_out) *reason_out = XR_BT_HEAL_HCI_SILENT;
                return XrBtHealActRecover;
            }
            return XrBtHealActNone;
        }
        if (!w->wake_byte_sent_for_streak && silent_us >= XR_BT_HEAL_WAKE_BYTE_US) {
            w->wake_byte_sent_for_streak = true;
            w->wake_bytes_sent++;
            return XrBtHealActWakeByte;
        }
    }

    return XrBtHealActNone;
}

#ifdef __cplusplus
}
#endif

#endif /* JINGHU_BT_SLEEP_HEAL_CORE_H */
