/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * ViolinFrameDeadlineCoreV3.h
 *
 * perf-120hz v2.10 (Wave 3.57 Track A) — pure freestanding C11/C++17 hardware
 * VSYNC-aligned 120 Hz presentation deadline evaluator for Xiaomi Pad 7S Pro
 * (`violin` / O81A / XRING O1, 3200x2136 @ 120 Hz DPU RCH9 TBU).
 *
 * Root cause solved (proven from Wave 3.56b live silicon #41 & #46):
 *   Legacy `ViolinFrameDeadlineCoreV2.h` classifies `lt` (`late`) strictly by
 *   `w_us >= 4000 us` (`offer -> scanout_read_wait` duration), blind to the
 *   actual hardware ONL0 VSYNC edge (`gDpuIrqState.vsync_last_ticks` +
 *   `vsync_period_ticks`, ~8,324 us @ 120 Hz). Consequently:
 *     1. A 3200x2136 Liquid Glass frame rendered in 4.1 ms that commits DPU
 *        3.7 ms BEFORE the next hardware VSYNC (0 frame drop) was falsely
 *        flagged as `lt` ("late") -> inflating `lt` to 45..56% at max clocks!
 *     2. Conversely, a frame stalled until 6.5 ms after VSYNC that rendered in
 *        3.0 ms and crossed the VSYNC edge (real 60 Hz drop!) had `w = 3000 us`
 *        and was falsely classified `lt = 0, ms = 0` ("on time")!
 *
 * Solution (`violin_v3_eval_frame_deadline`):
 *   Uses the live hardware ONL0 VSYNC timestamp + EMA period snapshotted at
 *   `violin_fastfb_offer()` and `violin_dpu_commit_tbu_v6()` completion
 *   (both strictly on the `mach_absolute_time()` domain -> 0 clock-domain mix!):
 *     - Determines target VSYNC slot (1 = next VSYNC if offer left >= 1.5 ms
 *       before VSYNC edge; 2 = following VSYNC if offered inside the final
 *       < 1.5 ms trailing window right before VSYNC).
 *     - Level 2 (TRUE MISS `ms`): commit crossed target hardware VSYNC edge
 *       (`commit_vsync_seq >= target_seq` or `commit_ticks >= target_ticks`)
 *       OR pure Mali wait exceeded a full refresh (`wait_us >= period_us`).
 *     - Level 1 (TRUE LATE `lt`): landed with `< 1,500 us` headroom before
 *       target hardware VSYNC edge (`margin_us < VIOLIN_V3_LATE_MARGIN_US`).
 *     - Level 0 (ON TIME): committed with `>= 1,500 us` margin before VSYNC.
 *   - Clean rollback: when `vsync_dl_enabled == 0` (knob `perf120.vsync_dl=0`
 *     or boot-arg `perf120-vsync-dl=0`), or when ONL0 IRQ is inactive or
 *     period is out of sane bounds `[3000, 35000] us`, falls back identically
 *     to legacy `violin_v2_deadline_level(wait_us)`.
 *   - Raw legacy `w >= 4000 us` counter (`w4`) and raw `violin_perf120_gpu_wait_max_us`
 *     (PM v9.7 `deadline_boost` feed) remain 100% preserved side-by-side.
 *
 * Pure freestanding C11/C++17 (`<stdbool.h>`, `<stddef.h>`, `<stdint.h>` only),
 * 0 libc/float/heap dependencies, safe for `-ffreestanding -mgeneral-regs-only`.
 */
#ifndef VIOLIN_FRAME_DEADLINE_CORE_V3_H
#define VIOLIN_FRAME_DEADLINE_CORE_V3_H

#include "ViolinFrameDeadlineCoreV2.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIOLIN_V3_DEADLINE_CORE             1u
#define VIOLIN_V3_LATE_MARGIN_US            1500u   /* < 1.5 ms before target HW VSYNC = genuine late risk */
#define VIOLIN_V3_MIN_OFFER_WINDOW_US       1500u   /* < 1.5 ms left before V_1 -> frame targets V_2 */
#define VIOLIN_V3_PERIOD_MIN_US             3000u   /* 333 Hz upper bound sanity */
#define VIOLIN_V3_PERIOD_MAX_US             35000u  /* 28.5 Hz lower bound sanity */
#define VIOLIN_V3_MAX_PHASE_MULTIPLIER      4u      /* reject stale vsync_last_ticks > 4 periods old */
#define VIOLIN_V3_DEADLINE_SELFTEST_COUNT   10u

typedef struct ViolinV3DeadlineResult {
    uint32_t level;           /* 0 = on-time, 1 = late, 2 = missed */
    uint32_t margin_us;       /* spare headroom before target HW VSYNC (0 if missed or fallback) */
    uint32_t period_us;       /* HW refresh period in us (or 8333 on fallback) */
    bool     used_hw_vsync;   /* true if evaluated against HW ONL0 VSYNC, false if legacy fallback */
    bool     crossed_vsync;   /* true if commit crossed target HW VSYNC edge */
    bool     raw_wait_gt4ms;  /* legacy diagnostic: wait_us >= 4000 us */
} ViolinV3DeadlineResult;

static inline ViolinV3DeadlineResult violin_v3_eval_frame_deadline(
    uint64_t offer_abs_ticks,
    uint64_t commit_abs_ticks,
    uint64_t offer_vsync_seq,
    uint64_t offer_vsync_ticks,
    uint64_t commit_vsync_seq,
    uint64_t vsync_period_ticks,
    uint64_t abs_freq_hz,
    uint32_t wait_us,
    bool     irq_active,
    uint32_t vsync_dl_enabled)
{
    ViolinV3DeadlineResult out;
    out.level = violin_v2_deadline_level(wait_us);
    out.margin_us = 0u;
    out.period_us = VIOLIN_V2_FRAME_BUDGET_US;
    out.used_hw_vsync = false;
    out.crossed_vsync = (out.level >= 2u);
    out.raw_wait_gt4ms = (wait_us >= VIOLIN_V2_LATE_WAIT_US);

    if (vsync_dl_enabled == 0u || !irq_active ||
        offer_vsync_seq < 3ULL || offer_vsync_ticks == 0ULL ||
        vsync_period_ticks == 0ULL || abs_freq_hz == 0ULL ||
        offer_abs_ticks < offer_vsync_ticks || commit_abs_ticks < offer_abs_ticks) {
        return out;
    }

    const uint32_t period_us = violin_v2_ticks_to_us(vsync_period_ticks, abs_freq_hz);
    if (period_us < VIOLIN_V3_PERIOD_MIN_US || period_us > VIOLIN_V3_PERIOD_MAX_US) {
        return out;
    }

    const uint64_t offer_delta_ticks = offer_abs_ticks - offer_vsync_ticks;
    if (offer_delta_ticks > (vsync_period_ticks * (uint64_t)VIOLIN_V3_MAX_PHASE_MULTIPLIER)) {
        return out;
    }

    out.used_hw_vsync = true;
    out.period_us = period_us;

    /* Advance base VSYNC slot if offer arrived after an unserviced period boundary */
    const uint64_t extra_slots = offer_delta_ticks / vsync_period_ticks;
    const uint64_t base_vsync_ticks = offer_vsync_ticks + (extra_slots * vsync_period_ticks);
    const uint64_t base_vsync_seq = offer_vsync_seq + extra_slots;
    const uint32_t offer_phase_us = violin_v2_ticks_to_us(offer_abs_ticks - base_vsync_ticks, abs_freq_hz);

    /* If offered with >= 1.5 ms left in current refresh, target next VSYNC (slot +1).
     * If offered inside the trailing < 1.5 ms tail before V_1, V_1 is physically
     * unreachable -> target V_2 (slot +2). */
    const uint32_t lead_cutoff_us = (period_us > VIOLIN_V3_MIN_OFFER_WINDOW_US)
        ? (period_us - VIOLIN_V3_MIN_OFFER_WINDOW_US) : 0u;
    const uint64_t target_slots = (offer_phase_us > lead_cutoff_us) ? 2ULL : 1ULL;
    const uint64_t target_ticks = base_vsync_ticks + (target_slots * vsync_period_ticks);
    const uint64_t target_seq = base_vsync_seq + target_slots;

    const bool seq_crossed = (commit_vsync_seq >= target_seq);
    const bool time_crossed = (commit_abs_ticks >= target_ticks);
    const bool wait_full_frame = (wait_us >= period_us);

    if (seq_crossed || time_crossed || wait_full_frame) {
        out.crossed_vsync = true;
        out.margin_us = 0u;
        out.level = 2u;
        return out;
    }

    const uint32_t margin_us = violin_v2_ticks_to_us(target_ticks - commit_abs_ticks, abs_freq_hz);
    out.crossed_vsync = false;
    out.margin_us = margin_us;
    out.level = (margin_us < VIOLIN_V3_LATE_MARGIN_US) ? 1u : 0u;
    return out;
}

static inline int violin_v3_deadline_run_selftest(uint32_t *passed_out)
{
    uint32_t pass = 0u;
    const uint64_t freq = 24000000ULL;    /* 24 ticks/us */
    const uint64_t period = 199776ULL;    /* 8,324 us @ 120 Hz */
    const uint64_t v0 = 10000000ULL;

    /* 1. Normal 120 Hz frame: offer +500 us, Mali 3.5 ms -> commit +4000 us (margin 4324 us -> ON TIME) */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 4000ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 3500u, true, 1u);
        if (r.used_hw_vsync && r.level == 0u && !r.crossed_vsync && !r.raw_wait_gt4ms &&
            r.margin_us == 4324u && r.period_us == 8324u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -1; }
    }

    /* 2. Heavy Liquid Glass 4.4 ms Mali render offered +500 us -> commit +4900 us (margin 3424 us -> ON TIME, raw w4=true) */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 4900ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 4400u, true, 1u);
        if (r.used_hw_vsync && r.level == 0u && !r.crossed_vsync && r.raw_wait_gt4ms &&
            r.margin_us == 3424u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -2; }
    }

    /* 3. Genuine late frame: offer +500 us, commit +7200 us -> margin 1124 us < 1500 us -> level 1 */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 7200ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 6700u, true, 1u);
        if (r.used_hw_vsync && r.level == 1u && !r.crossed_vsync && r.margin_us == 1124u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -3; }
    }

    /* 4. Exact boundary: margin == 1500 us is ON TIME; margin == 1499 us is LATE */
    {
        ViolinV3DeadlineResult ok = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + (8324ULL - 1500ULL) * 24ULL,
            100ULL, v0, 100ULL, period, freq, 6324u, true, 1u);
        ViolinV3DeadlineResult late = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + (8324ULL - 1499ULL) * 24ULL,
            100ULL, v0, 100ULL, period, freq, 6325u, true, 1u);
        if (ok.level == 0u && ok.margin_us == 1500u && late.level == 1u && late.margin_us == 1499u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -4; }
    }

    /* 5. Real HW VSYNC miss despite w < 4000 us: offer +6000 us, Mali 3000 us -> crosses V_1 -> level 2! */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 6000ULL * 24ULL, v0 + 9000ULL * 24ULL,
            100ULL, v0, 101ULL, period, freq, 3000u, true, 1u);
        if (r.used_hw_vsync && r.level == 2u && r.crossed_vsync && r.margin_us == 0u && !r.raw_wait_gt4ms) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -5; }
    }

    /* 6. Trailing-edge offer (100 us before V_1) targets V_2 cleanly: commit +3600 us after V_1 -> ON TIME! */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 8224ULL * 24ULL, v0 + (8324ULL + 3600ULL) * 24ULL,
            100ULL, v0, 101ULL, period, freq, 3700u, true, 1u);
        if (r.used_hw_vsync && r.level == 0u && !r.crossed_vsync && r.margin_us == 4724u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -6; }
    }

    /* 7. Trailing-edge offer that STILL takes >= 1 full refresh (wait_us=9000) -> MUST report level 2 miss! */
    {
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 8224ULL * 24ULL, v0 + (8224ULL + 9000ULL) * 24ULL,
            100ULL, v0, 102ULL, period, freq, 9000u, true, 1u);
        if (r.used_hw_vsync && r.level == 2u && r.crossed_vsync && r.margin_us == 0u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -7; }
    }

    /* 8. Rollback knob=0 identically restores legacy V2 (4000 us -> late, 8333 us -> miss) */
    {
        ViolinV3DeadlineResult r1 = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 4900ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 4400u, true, 0u);
        ViolinV3DeadlineResult r2 = violin_v3_eval_frame_deadline(
            v0 + 6000ULL * 24ULL, v0 + 9000ULL * 24ULL,
            100ULL, v0, 101ULL, period, freq, 3000u, true, 0u);
        if (!r1.used_hw_vsync && r1.level == 1u && !r2.used_hw_vsync && r2.level == 0u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -8; }
    }

    /* 9. Inactive IRQ or stale/invalid period falls back cleanly to legacy V2 without UB */
    {
        ViolinV3DeadlineResult rIrq = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 4500ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 4100u, false, 1u);
        ViolinV3DeadlineResult rStale = violin_v3_eval_frame_deadline(
            v0 + period * 5ULL, v0 + period * 5ULL + 4000ULL * 24ULL,
            100ULL, v0, 100ULL, period, freq, 3999u, true, 1u);
        ViolinV3DeadlineResult rBadPer = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 24ULL, v0 + 4500ULL * 24ULL,
            100ULL, v0, 100ULL, 1000ULL, freq, 8400u, true, 1u);
        if (!rIrq.used_hw_vsync && rIrq.level == 1u &&
            !rStale.used_hw_vsync && rStale.level == 0u &&
            !rBadPer.used_hw_vsync && rBadPer.level == 2u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -9; }
    }

    /* 10. 38.4 MHz CNTPCT/timebase rate + sequence-only cross detection (even if time slightly precedes EMA) */
    {
        const uint64_t f384 = 38400000ULL;
        const uint64_t p384 = 319642ULL; /* 8324 us @ 38.4 MHz */
        ViolinV3DeadlineResult r = violin_v3_eval_frame_deadline(
            v0 + 500ULL * 384ULL / 10ULL, v0 + 8200ULL * 384ULL / 10ULL,
            200ULL, v0, 201ULL, p384, f384, 7700u, true, 1u);
        if (r.used_hw_vsync && r.level == 2u && r.crossed_vsync && r.margin_us == 0u) {
            pass++;
        } else { if (passed_out) *passed_out = pass; return -10; }
    }

    if (passed_out != NULL) {
        *passed_out = pass;
    }
    return (pass == VIOLIN_V3_DEADLINE_SELFTEST_COUNT) ? 0 : -100;
}

#ifdef __cplusplus
}
#endif

#endif /* VIOLIN_FRAME_DEADLINE_CORE_V3_H */
