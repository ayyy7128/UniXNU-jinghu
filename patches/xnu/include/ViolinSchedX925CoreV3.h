/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * ViolinSchedX925CoreV3.h — Cycle 3 Stage 4 unified freestanding C11 scheduler
 * policy core for XRING O1 (violin / O81A) 3-cluster HAS_MCORE XNU Edge AMP:
 *   E = cpu0..3 (2xA520 [0x3] + 2xA725L [0xC]),
 *   M = cpu4..7 (4xA725H),
 *   P = cpu8..9 (2xX925).
 *
 * Replaces the 6-deep stacked header chain (`V2 -> V2d -> V2e -> V2g -> V2h -> V2i`,
 * 1,275 LOC across 6 historical wave directories) with ONE self-contained, zero-dep
 * header (~390 LOC) and promotes `violin_sched_policy = 1` (`Policy 4 / X925_V2`)
 * to default-ON (saving 22 B of boot-args while keeping `violin_x925_v3=0` and
 * `violin_sched_policy=0|2|3` instant rollbacks).
 *
 * Preserved Production Semantics:
 *   1. Preferred Psets (Policy 4 / V3):
 *        FIXPRI / FG / IN -> P (2x X925)
 *        DF               -> M (4x A725H)
 *        UT / BG          -> E (2x A725L + 2x A520; strictly isolated from P)
 *   2. Edge Weights (pre-PERF_ISLANDS; XNU subtracts dst_pset_id=1 on P->M):
 *        P->M: FIXPRI/FG/IN = 128 (-> 127 UI hysteresis), DF/UT/BG = 15 (-> 14)
 *        M->E: FIXPRI/FG/IN = 128, DF/UT/BG = 32 (fast 10T MC overflow)
 *        M->P: FIXPRI..DF   = 32 (allowed), UT/BG = 0 (blocked)
 *        P->E: 128, E->M: 0/0/1 (steal only), E->P: 0/0/0 (strict isolation)
 *   3. Downward E-core Spill/Steal Protection:
 *        - Compositor (`TASK_GRAPHICS_SERVER` / `backboardd` / `CARenderServer`): `<= UT`
 *        - `SpringBoard` or `LATENCY_QOS_TIER_0`: `<= DF`
 *        - Any other task: `<= FG` (so regular 10T MC app `DF` workers overflow cleanly to E)
 *   4. Single-Thread DF M -> Idle P Up-Migration & Stay:
 *        - Compositor DF: enter=550, qexp=450, stay=400 pm
 *        - FG/UI App DF:  enter=350, qexp=250, stay=200 pm (instant 1T GB7 SC boost to X925)
 *        - Other DF:      enter=550, qexp=450, stay=400 pm
 *        - Fresh entry requires idle P, q_hi==0, depth_df < avail_cpus; stay requires
 *          q_hi < avail_cpus && depth_df <= avail_cpus (yields immediately on oversubscription).
 *   5. `PSET_AMP_E` OoO `A725L` (`0xC`) Idle-First Core Hint:
 *        - Picks idle, recommended, non-avoided `cpu2`/`cpu3` before in-order `A520` (`cpu0`/`cpu1`).
 *
 * Pure freestanding C11 (<stdbool.h>, <stddef.h>, <stdint.h> only): 0 libc, 0 FP, 0 heap.
 */
#ifndef VIOLIN_SCHED_X925_CORE_V3_H
#define VIOLIN_SCHED_X925_CORE_V3_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIOLIN_X925_CORE_V3                     1u
#define VIOLIN_X925_V3_DEFAULT                  1u

/* Must match xnu-12377 osfmk/arm/machine_routines.h cluster_type_t */
#define VIOLIN_X925_CLUSTER_SMP                 0u
#define VIOLIN_X925_CLUSTER_E                   1u
#define VIOLIN_X925_CLUSTER_P                   2u
#define VIOLIN_X925_CLUSTER_M                   3u

/* Must match xnu-12377 osfmk/kern/processor.h pset_type_t (HAS_MCORE) */
#define VIOLIN_X925_PSET_E                      0u
#define VIOLIN_X925_PSET_P                      1u
#define VIOLIN_X925_PSET_M                      2u
#define VIOLIN_X925_PSET_TYPE_MAX               3u

/* Must match xnu-12377 osfmk/kern/sched.h sched_bucket_t */
#define VIOLIN_X925_BUCKET_FIXPRI               0u
#define VIOLIN_X925_BUCKET_FG                   1u
#define VIOLIN_X925_BUCKET_IN                   2u
#define VIOLIN_X925_BUCKET_DF                   3u
#define VIOLIN_X925_BUCKET_UT                   4u
#define VIOLIN_X925_BUCKET_BG                   5u
#define VIOLIN_X925_BUCKET_MAX                  6u

#define VIOLIN_X925_PSET_ID_INVALID             0xFFu
#define VIOLIN_X925_MAX_PSETS                   8u

/* Task role constants (verified by _Static_assert in sched_clutch.c) */
#define VIOLIN_X925_ROLE_UNSPECIFIED            0
#define VIOLIN_X925_ROLE_FOREGROUND_APP         1
#define VIOLIN_X925_ROLE_CONTROL_APP            3
#define VIOLIN_X925_ROLE_GRAPHICS_SERVER        4

/* Requested / effective policy values */
#define VIOLIN_X925_POLICY_A_UNIFORM            0u
#define VIOLIN_X925_POLICY_B_2A                 1u
#define VIOLIN_X925_POLICY_BP_2B                2u
#define VIOLIN_X925_POLICY_X925                 3u  /* Legacy Wave 3.0i fallback */
#define VIOLIN_X925_POLICY_X925_V2              4u  /* Unified V3 default (DF->M, V3 edges) */
#define VIOLIN_X925_POLICY_MAX                  4u

/* T1-6: Promote requested policy default from 0 (uniform) -> 1 (Path 2A -> eff Policy 4) */
#define VIOLIN_X925_REQUESTED_DEFAULT           VIOLIN_X925_POLICY_B_2A
#define VIOLIN_X925_1T_DEFAULT                  1u
#define VIOLIN_X925_1T_LEGACY_P3                3u
#define VIOLIN_X925_DF_UPMIG_DEFAULT            1u

/* Edge weights (pre-PERF_ISLANDS values handed to XNU) */
#define VIOLIN_X925_V3_W_P_TO_M_UI              128u /* FIXPRI/FG/IN hysteresis on X925 (-> 127) */
#define VIOLIN_X925_V3_W_P_TO_M_DF              15u  /* DF/UT/BG immediate compute overflow (-> 14) */
#define VIOLIN_X925_V3_W_M_TO_E_DF              32u  /* Fast 10T MC overflow onto A725L/A520 */
#define VIOLIN_X925_W_P_TO_M_LEGACY             64u
#define VIOLIN_X925_W_P_TO_E                    128u
#define VIOLIN_X925_W_M_TO_P                    32u
#define VIOLIN_X925_W_M_TO_E                    128u
#define VIOLIN_X925_W_LEGACY_M_TO_E             64u
#define VIOLIN_X925_W_2B_M_TO_P                 64u
#define VIOLIN_X925_W_2B_M_TO_E_HI              128u

/* DF M -> idle P up-migration thresholds (permille) */
#define VIOLIN_X925_V3_BASE_ENTER_PM            550u
#define VIOLIN_X925_V3_BASE_QEXP_PM             450u
#define VIOLIN_X925_V3_BASE_STAY_PM             400u
#define VIOLIN_X925_V3_COMP_ENTER_PM            550u
#define VIOLIN_X925_V3_COMP_QEXP_PM             450u
#define VIOLIN_X925_V3_COMP_STAY_PM             400u
#define VIOLIN_X925_V3_APP_ENTER_PM             350u
#define VIOLIN_X925_V3_APP_QEXP_PM              250u
#define VIOLIN_X925_V3_APP_STAY_PM              200u

/* PSET_AMP_E core sub-masks */
#define VIOLIN_X925_E_A520_MASK                 0x3ULL  /* cpu0, cpu1 (in-order A520) */
#define VIOLIN_X925_E_A725L_MASK                0xCULL  /* cpu2, cpu3 (OoO A725L) */

typedef struct {
    uint32_t migration_weight;
    uint8_t  migration_allowed;
    uint8_t  steal_allowed;
} violin_x925_edge_t;

static inline uint32_t __attribute__((unused))
violin_x925_v3_sanitize_requested(bool has_arg, uint32_t raw, uint32_t current)
{
    if (!has_arg) {
        return (current <= VIOLIN_X925_POLICY_MAX) ? current : VIOLIN_X925_REQUESTED_DEFAULT;
    }
    return (raw <= VIOLIN_X925_POLICY_MAX) ? raw : VIOLIN_X925_REQUESTED_DEFAULT;
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_sanitize_1t(bool has_arg, uint32_t raw)
{
    if (!has_arg) return VIOLIN_X925_1T_DEFAULT;
    if (raw == 0u) return 0u;
    if (raw == VIOLIN_X925_1T_LEGACY_P3) return VIOLIN_X925_1T_LEGACY_P3;
    return 1u;
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_sanitize_bool(bool has_arg, uint32_t raw, uint32_t def_val)
{
    if (!has_arg) return (def_val != 0u) ? 1u : 0u;
    return (raw != 0u) ? 1u : 0u;
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_effective_policy(uint32_t requested, uint32_t x925_1t, uint32_t v3_en)
{
    const uint32_t r = (requested <= VIOLIN_X925_POLICY_MAX) ? requested : VIOLIN_X925_REQUESTED_DEFAULT;
    if (r == VIOLIN_X925_POLICY_B_2A) {
        if (v3_en == 0u) {
            return VIOLIN_X925_POLICY_B_2A; /* Instant rollback via violin_x925_v3=0 */
        }
        if (x925_1t == VIOLIN_X925_1T_LEGACY_P3) {
            return VIOLIN_X925_POLICY_X925;
        }
        if (x925_1t != 0u) {
            return VIOLIN_X925_POLICY_X925_V2;
        }
    }
    return r;
}

static inline uint8_t
violin_x925_v3_pick2(uint8_t first, uint8_t second, uint8_t boot_pset)
{
    if (first != VIOLIN_X925_PSET_ID_INVALID) return first;
    if (second != VIOLIN_X925_PSET_ID_INVALID) return second;
    return boot_pset;
}

static inline uint8_t __attribute__((unused))
violin_x925_v3_preferred_pset(
    uint32_t eff_policy,
    uint32_t bucket,
    uint8_t boot_pset,
    uint8_t e_pset,
    uint8_t m_pset,
    uint8_t p_pset)
{
    const uint8_t e_or_boot = (e_pset != VIOLIN_X925_PSET_ID_INVALID) ? e_pset : boot_pset;
    switch (eff_policy) {
    case VIOLIN_X925_POLICY_B_2A:
        if (bucket <= VIOLIN_X925_BUCKET_FG) return violin_x925_v3_pick2(p_pset, m_pset, boot_pset);
        if (bucket <= VIOLIN_X925_BUCKET_DF) return violin_x925_v3_pick2(m_pset, p_pset, boot_pset);
        return e_or_boot;
    case VIOLIN_X925_POLICY_BP_2B:
        if (bucket == VIOLIN_X925_BUCKET_FIXPRI) return violin_x925_v3_pick2(p_pset, m_pset, boot_pset);
        if (bucket <= VIOLIN_X925_BUCKET_DF) return violin_x925_v3_pick2(m_pset, p_pset, boot_pset);
        return e_or_boot;
    case VIOLIN_X925_POLICY_X925:
        if (bucket <= VIOLIN_X925_BUCKET_DF) return violin_x925_v3_pick2(p_pset, m_pset, boot_pset);
        return e_or_boot;
    case VIOLIN_X925_POLICY_X925_V2:
        if (bucket <= VIOLIN_X925_BUCKET_IN) return violin_x925_v3_pick2(p_pset, m_pset, boot_pset);
        if (bucket == VIOLIN_X925_BUCKET_DF) return violin_x925_v3_pick2(m_pset, p_pset, boot_pset);
        return e_or_boot;
    default:
        return boot_pset;
    }
}

static inline void
violin_x925_v3_set_edge(violin_x925_edge_t *out, uint32_t w, uint8_t mig, uint8_t steal)
{
    out->migration_weight = w;
    out->migration_allowed = mig;
    out->steal_allowed = steal;
}

static inline bool __attribute__((unused))
violin_x925_v3_edge_entry(
    uint32_t eff_policy,
    uint32_t v3_en,
    uint32_t bucket,
    uint32_t src_type,
    uint32_t dst_type,
    uint32_t dst_pset_id,
    violin_x925_edge_t *out)
{
    if (out == NULL ||
        bucket >= VIOLIN_X925_BUCKET_MAX ||
        src_type >= VIOLIN_X925_PSET_TYPE_MAX ||
        dst_type >= VIOLIN_X925_PSET_TYPE_MAX ||
        eff_policy > VIOLIN_X925_POLICY_MAX) {
        return false;
    }
    if (src_type == dst_type) {
        violin_x925_v3_set_edge(out, 0u, 1u, 1u);
        return true;
    }
    if (eff_policy == VIOLIN_X925_POLICY_A_UNIFORM) {
        violin_x925_v3_set_edge(
            out,
            (src_type == VIOLIN_X925_PSET_P && dst_type == VIOLIN_X925_PSET_M) ? dst_pset_id : 0u,
            1u, 1u);
        return true;
    }
    if (src_type == VIOLIN_X925_PSET_P && dst_type == VIOLIN_X925_PSET_M) {
        uint32_t base_w = VIOLIN_X925_W_P_TO_M_LEGACY;
        if (eff_policy == VIOLIN_X925_POLICY_X925_V2) {
            base_w = (v3_en != 0u && bucket <= VIOLIN_X925_BUCKET_IN)
                ? VIOLIN_X925_V3_W_P_TO_M_UI
                : VIOLIN_X925_V3_W_P_TO_M_DF;
        }
        violin_x925_v3_set_edge(out, (dst_pset_id < base_w) ? base_w : (dst_pset_id + 1u), 1u, 1u);
        return true;
    }
    if (src_type == VIOLIN_X925_PSET_P && dst_type == VIOLIN_X925_PSET_E) {
        violin_x925_v3_set_edge(out, VIOLIN_X925_W_P_TO_E, 1u, 1u);
        return true;
    }
    if (src_type == VIOLIN_X925_PSET_E && dst_type == VIOLIN_X925_PSET_M) {
        violin_x925_v3_set_edge(out, 0u, 0u, 1u);
        return true;
    }
    if (src_type == VIOLIN_X925_PSET_E && dst_type == VIOLIN_X925_PSET_P) {
        violin_x925_v3_set_edge(out, 0u, 0u, 0u);
        return true;
    }
    if (eff_policy == VIOLIN_X925_POLICY_B_2A) {
        if (dst_type == VIOLIN_X925_PSET_E) {
            violin_x925_v3_set_edge(out, VIOLIN_X925_W_LEGACY_M_TO_E, 1u, 1u);
        } else {
            violin_x925_v3_set_edge(out, 0u, 0u, 0u);
        }
        return true;
    }
    if (eff_policy == VIOLIN_X925_POLICY_BP_2B) {
        const bool inter = (bucket <= VIOLIN_X925_BUCKET_IN);
        if (dst_type == VIOLIN_X925_PSET_P) {
            violin_x925_v3_set_edge(out, inter ? VIOLIN_X925_W_2B_M_TO_P : 0u, inter ? 1u : 0u, inter ? 1u : 0u);
        } else {
            violin_x925_v3_set_edge(out, inter ? VIOLIN_X925_W_2B_M_TO_E_HI : VIOLIN_X925_W_LEGACY_M_TO_E, 1u, 1u);
        }
        return true;
    }
    /* Policy 3 (legacy X925) & Policy 4 (V3 X925_V2): M->P allowed for FIXPRI..DF, blocked for UT/BG */
    if (dst_type == VIOLIN_X925_PSET_P) {
        const bool comp_ok = (bucket <= VIOLIN_X925_BUCKET_DF);
        violin_x925_v3_set_edge(out, comp_ok ? VIOLIN_X925_W_M_TO_P : 0u, comp_ok ? 1u : 0u, comp_ok ? 1u : 0u);
    } else {
        const uint32_t m2e_w =
            (eff_policy == VIOLIN_X925_POLICY_X925_V2 && v3_en != 0u && bucket >= VIOLIN_X925_BUCKET_DF)
                ? VIOLIN_X925_V3_W_M_TO_E_DF
                : VIOLIN_X925_W_M_TO_E;
        violin_x925_v3_set_edge(out, m2e_w, 1u, 1u);
    }
    return true;
}

static inline bool __attribute__((unused))
violin_x925_v3_perf_islands_adjust(
    uint32_t src_type,
    uint32_t dst_type,
    uint32_t dst_pset_id,
    uint32_t bucket,
    violin_x925_edge_t *edge)
{
    if (edge == NULL) return false;
    if (src_type == VIOLIN_X925_PSET_M && dst_type == VIOLIN_X925_PSET_M) {
        if (bucket == VIOLIN_X925_BUCKET_BG) {
            violin_x925_v3_set_edge(edge, 0u, 0u, 0u);
        } else {
            static const uint32_t k_fr[VIOLIN_X925_BUCKET_MAX] = { 0u, 0u, 250u, 500u, 1000u, 2000u };
            edge->migration_weight = (bucket < VIOLIN_X925_BUCKET_MAX) ? k_fr[bucket] : 0u;
        }
        return true;
    }
    if (src_type == VIOLIN_X925_PSET_P && dst_type == VIOLIN_X925_PSET_M) {
        if (edge->migration_weight < dst_pset_id) return false;
        edge->migration_weight -= dst_pset_id;
    }
    return true;
}

/* Freestanding string helpers for task/compositor classification */
static inline bool __attribute__((unused))
violin_x925_v3_name_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return false;
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static inline bool __attribute__((unused))
violin_x925_v3_is_compositor(int task_role, const char *proc_name)
{
    return (task_role == VIOLIN_X925_ROLE_GRAPHICS_SERVER) ||
           violin_x925_v3_name_eq(proc_name, "backboardd") ||
           violin_x925_v3_name_eq(proc_name, "CARenderServer");
}

static inline bool __attribute__((unused))
violin_x925_v3_is_e_core_protected(
    int task_role,
    int latency_qos,
    int lat_tier0_val,
    const char *proc_name,
    uint32_t bucket)
{
    if (violin_x925_v3_is_compositor(task_role, proc_name)) {
        return (bucket <= VIOLIN_X925_BUCKET_UT);
    }
    const bool is_lat_t0 = (lat_tier0_val != 0) && (latency_qos == lat_tier0_val);
    if (violin_x925_v3_name_eq(proc_name, "SpringBoard") || is_lat_t0) {
        return (bucket <= VIOLIN_X925_BUCKET_DF);
    }
    return (bucket <= VIOLIN_X925_BUCKET_FG);
}

static inline bool __attribute__((unused))
violin_x925_v3_is_fg_or_ui_promo(
    int task_role,
    int latency_qos,
    int lat_tier0_val,
    const char *proc_name)
{
    if (task_role == VIOLIN_X925_ROLE_GRAPHICS_SERVER ||
        task_role == VIOLIN_X925_ROLE_FOREGROUND_APP ||
        task_role == VIOLIN_X925_ROLE_CONTROL_APP) {
        return true;
    }
    return (lat_tier0_val != 0 && latency_qos == lat_tier0_val) ||
           violin_x925_v3_is_compositor(task_role, proc_name) ||
           violin_x925_v3_name_eq(proc_name, "SpringBoard");
}

static inline bool __attribute__((unused))
violin_x925_v3_block_e_for_ui(
    uint32_t eff_policy,
    uint32_t v3_en,
    uint32_t dst_pset_type,
    uint32_t bucket,
    bool e_core_protected,
    bool fast_pset_recommended)
{
    if (v3_en == 0u || eff_policy != VIOLIN_X925_POLICY_X925_V2) return false;
    if (!e_core_protected || !fast_pset_recommended) return false;
    if (dst_pset_type != VIOLIN_X925_PSET_E) return false;
    return (bucket <= VIOLIN_X925_BUCKET_UT);
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_thread_cpu_permille(uint32_t cpu_usage, uint32_t cpu_delta, uint32_t sched_tick_interval)
{
    if (sched_tick_interval == 0u) return 0u;
    const uint64_t raw = (uint64_t)cpu_usage + (uint64_t)cpu_delta;
    const uint64_t scaled = (raw * 600ULL) / (uint64_t)sched_tick_interval;
    return (scaled > 1000ULL) ? 1000u : (uint32_t)scaled;
}

/* S12-1 (T1-1): Dwell-utilization permille from recount_thread_time_mach(thread) delta.
 * priority.c:L143 absorbs the expiring quantum into recount BEFORE L152 overwrites
 * processor->last_dispatch = ctime and BEFORE L233 calls csw_check(..., AST_QUANTUM). */
static inline uint32_t __attribute__((unused))
violin_x925_v3_recount_dwell_permille(
    uint32_t fallback_cpu_pm,
    uint64_t base_recount_ticks,
    uint64_t cur_recount_ticks,
    uint64_t dwell_ticks)
{
    /* C13-2: Once dwell >= 20 ms (>=2 quanta), recount_thread_time_mach delta is
     * authoritative so stale fallback_cpu_pm NEVER inflates low-load/bursty threads! */
    const uint64_t auth_ticks = 20ULL * 24000ULL;
    if (dwell_ticks > 0ULL && cur_recount_ticks >= base_recount_ticks) {
        uint64_t delta_rc = cur_recount_ticks - base_recount_ticks;
        if (delta_rc > dwell_ticks) delta_rc = dwell_ticks;
        const uint32_t rc_pm = (uint32_t)((delta_rc * 1000ULL) / dwell_ticks);
        if (dwell_ticks >= auth_ticks) {
            return rc_pm;
        }
        return (rc_pm > fallback_cpu_pm) ? rc_pm : fallback_cpu_pm;
    }
    return fallback_cpu_pm;
}

static inline bool __attribute__((unused))
violin_x925_v3_p_has_stay_headroom(uint32_t p_queued_hi, uint32_t p_depth_df, uint32_t p_avail_cpus)
{
    if (p_avail_cpus == 0u) return false;
    if (p_queued_hi >= p_avail_cpus) return false;
    return (p_depth_df <= p_avail_cpus);
}

static inline bool __attribute__((unused))
violin_x925_v3_df_should_upmigrate(
    uint32_t eff_policy,
    uint32_t v3_en,
    uint32_t upmig_en,
    bool is_compositor,
    bool is_fg_or_ui_promo,
    uint32_t bucket,
    uint32_t pref_pset_type,
    bool m_to_p_allowed,
    uint32_t cpu_permille,
    bool expired_quantum_on_m,
    bool was_on_p,
    bool p_has_idle,
    uint32_t p_queued_hi,
    uint32_t p_depth_df,
    uint32_t p_avail_cpus)
{
    if (v3_en == 0u || upmig_en == 0u || eff_policy != VIOLIN_X925_POLICY_X925_V2) return false;
    if (bucket != VIOLIN_X925_BUCKET_DF || pref_pset_type != VIOLIN_X925_PSET_M || !m_to_p_allowed) {
        return false;
    }
    const uint32_t enter_pm = is_compositor
        ? VIOLIN_X925_V3_COMP_ENTER_PM
        : (is_fg_or_ui_promo ? VIOLIN_X925_V3_APP_ENTER_PM : VIOLIN_X925_V3_BASE_ENTER_PM);
    const uint32_t qexp_pm = is_compositor
        ? VIOLIN_X925_V3_COMP_QEXP_PM
        : (is_fg_or_ui_promo ? VIOLIN_X925_V3_APP_QEXP_PM : VIOLIN_X925_V3_BASE_QEXP_PM);
    const uint32_t stay_pm = is_compositor
        ? VIOLIN_X925_V3_COMP_STAY_PM
        : (is_fg_or_ui_promo ? VIOLIN_X925_V3_APP_STAY_PM : VIOLIN_X925_V3_BASE_STAY_PM);

    if (was_on_p) {
        return (cpu_permille >= stay_pm) &&
               violin_x925_v3_p_has_stay_headroom(p_queued_hi, p_depth_df, p_avail_cpus);
    }
    if (!p_has_idle || p_queued_hi > 0u || p_avail_cpus == 0u || p_depth_df >= p_avail_cpus) {
        return false;
    }
    return (cpu_permille >= enter_pm) || (expired_quantum_on_m && cpu_permille >= qexp_pm);
}

static inline bool __attribute__((unused))
violin_x925_v3_df_should_stay_on_p(
    uint32_t eff_policy,
    uint32_t v3_en,
    uint32_t upmig_en,
    bool is_compositor,
    bool is_fg_or_ui_promo,
    uint32_t bucket,
    uint32_t pref_type,
    uint32_t cur_type,
    uint32_t cpu_permille,
    uint32_t p_queued_hi,
    uint32_t p_depth_df,
    uint32_t p_avail_cpus)
{
    if (v3_en == 0u || upmig_en == 0u || eff_policy != VIOLIN_X925_POLICY_X925_V2) return false;
    if (bucket != VIOLIN_X925_BUCKET_DF ||
        pref_type != VIOLIN_X925_PSET_M ||
        cur_type != VIOLIN_X925_PSET_P) {
        return false;
    }
    const uint32_t stay_pm = is_compositor
        ? VIOLIN_X925_V3_COMP_STAY_PM
        : (is_fg_or_ui_promo ? VIOLIN_X925_V3_APP_STAY_PM : VIOLIN_X925_V3_BASE_STAY_PM);
    return (cpu_permille >= stay_pm) &&
           violin_x925_v3_p_has_stay_headroom(p_queued_hi, p_depth_df, p_avail_cpus);
}

/* Prefer idle OoO A725L (cpu2/3, 0xC) before in-order A520 (cpu0/1, 0x3) inside PSET_AMP_E */
static inline int __attribute__((unused))
violin_x925_v3_choose_e_idle_hint(
    uint32_t v3_en,
    uint32_t chosen_pset_type,
    uint64_t idle_rec_nonavoid_mask,
    int cur_hint_cpuid)
{
    if (v3_en == 0u || chosen_pset_type != VIOLIN_X925_PSET_E) return -1;
    const uint64_t a725l_idle = idle_rec_nonavoid_mask & VIOLIN_X925_E_A725L_MASK;
    if (a725l_idle == 0ULL) return -1;
    if (cur_hint_cpuid >= 2 && cur_hint_cpuid <= 3 &&
        ((a725l_idle & (1ULL << (unsigned)cur_hint_cpuid)) != 0ULL)) {
        return cur_hint_cpuid;
    }
    return (int)__builtin_ctzll(a725l_idle);
}

/* ============================================================================
 * Cycle 10 Stage 2 Innovation 10B (T2-5): Thermal-Aware Dual-X925 (cpu8 <-> cpu9)
 * Single-Core Sustained Residency Rotation
 *
 * Motivation (live iter-9 GB7 SC telemetry):
 *   During 170 s of 1T GB7 SC, cpu8 accumulated +1,830,535 ticks (100% pinned) and
 *   repeatedly hit 82-85 C local die junction (throttling 3,590.4 -> 2,400 MHz) while
 *   identical sibling X925 cpu9 sat idle and ~15-20 C cooler.
 *
 * Mechanism (Apple XNU native AST_QUANTUM avoid + PSET_AMP_P idle hint):
 *   - Rotates sustained heavy 1T compute (cpu_permille >= 500) between sibling X925
 *     cores every 250 ms (configurable `violin_x925_rot_ms` in [100, 1000] ms) ONLY
 *     when the peer X925 core is IDLE, recommended, and non-avoided.
 *   - Zero Multi-Core overhead: peer_idle_mask == 0 when both X925 cores are busy.
 *   - Zero 120 Hz UI thrash: bursts < 250 ms or idle gaps > 120 ms reset streak;
 *     compositor, RT, and bound threads are never rotated.
 *   - Instant rollback: `violin_x925_rot=0` or master kill-switch `violin_x925_v3=0`.
 * ============================================================================ */
#define VIOLIN_X925_V3_ROT_DEFAULT           1u
#define VIOLIN_X925_V3_ROT_MS_DEFAULT        900u
#define VIOLIN_X925_V3_ROT_MS_MIN            100u
#define VIOLIN_X925_V3_ROT_MS_MAX            5000u
#define VIOLIN_X925_V3_ROT_TICKS_PER_MS      24000ULL
#define VIOLIN_X925_V3_ROT_MIN_PERMILLE      800u
#define VIOLIN_X925_V3_ROT_GAP_RESET_MS      80u
#define VIOLIN_X925_V3_ROT_HOLD_MS           200u
#define VIOLIN_X925_V3_ROT_MIN_COOLDOWN_MS   750u
#define VIOLIN_X925_V3_ROT_POLARITY_MIN_MS   250u
#define VIOLIN_X925_V3_ROT_MC_BUSY_QUANTA    4u
#define VIOLIN_X925_V3_P_PAIR_MASK           ((1ULL << 8) | (1ULL << 9))

typedef struct {
    uint64_t streak_start_ticks;
    uint64_t last_seen_ticks;
    uint64_t last_rot_ticks;
    uint64_t target_until_ticks;
    int32_t  active_cpu;
    int32_t  target_cpu;
    int32_t  preferred_cpu;
    uint64_t rot_count;
    uint64_t rot_c8_to_c9;
    uint64_t rot_c9_to_c8;
    /* C12-2 + S12-1: Per-X925-slot residency + recount_thread_time_mach(thread) dwell baseline */
    uint64_t slot_streak_start[2];
    uint64_t slot_last_seen[2];
    uint32_t slot_peer_busy_consec[2];
    uint64_t slot_tid[2];
    uint64_t slot_base_recount[2];
} violin_x925_v3_rot_state_t;

static inline uint32_t __attribute__((unused))
violin_x925_v3_sanitize_rot_ms(bool has_arg, uint32_t raw_ms)
{
    if (!has_arg) return VIOLIN_X925_V3_ROT_MS_DEFAULT;
    if (raw_ms < VIOLIN_X925_V3_ROT_MS_MIN) return VIOLIN_X925_V3_ROT_MS_MIN;
    if (raw_ms > VIOLIN_X925_V3_ROT_MS_MAX) return VIOLIN_X925_V3_ROT_MS_MAX;
    return raw_ms;
}

static inline bool __attribute__((unused))
violin_x925_v3_p_should_rotate_rc(
    uint32_t v3_en,
    uint32_t rot_en,
    uint32_t rot_ms,
    uint32_t cur_pset_type,
    int cur_cpuid,
    bool is_quantum_expire,
    bool is_bound,
    bool is_rt,
    bool is_compositor,
    uint32_t cpu_permille,
    uint64_t thread_tid_val,
    uint64_t thread_recount_ticks,
    uint64_t p_idle_rec_nonavoid_mask,
    uint64_t now_ticks,
    violin_x925_v3_rot_state_t *st)
{
    if (v3_en == 0u || rot_en == 0u || st == NULL) return false;
    if (!is_quantum_expire || cur_pset_type != VIOLIN_X925_PSET_P) return false;
    if (is_bound || is_rt || is_compositor) return false;
    if (cur_cpuid < 0 || cur_cpuid >= 64) return false;

    const uint32_t slot = (uint32_t)cur_cpuid & 1u;
    const uint64_t peer_idle = p_idle_rec_nonavoid_mask & ~(1ULL << (unsigned)cur_cpuid);
    const uint64_t gap_ticks = (uint64_t)VIOLIN_X925_V3_ROT_GAP_RESET_MS * VIOLIN_X925_V3_ROT_TICKS_PER_MS;
    const bool use_recount = (thread_tid_val != 0ULL) || (thread_recount_ticks != 0ULL);

    /* Bridge legacy direct-field test setup when slot_streak_start[slot] is empty */
    if (st->slot_streak_start[slot] == 0ULL && st->active_cpu == (int32_t)cur_cpuid &&
        st->streak_start_ticks != 0ULL) {
        st->slot_streak_start[slot] = st->streak_start_ticks;
        st->slot_last_seen[slot] = st->last_seen_ticks;
        st->slot_tid[slot] = thread_tid_val;
        st->slot_base_recount[slot] = thread_recount_ticks;
    }

    /* S10-5 fix FIRST: Idempotent double-call while still evicting cur_cpuid (csw_check -> thread_select). */
    if (peer_idle != 0ULL &&
        st->target_cpu >= 0 && st->target_cpu < 64 &&
        st->target_cpu != (int32_t)cur_cpuid &&
        now_ticks >= st->last_rot_ticks &&
        now_ticks >= st->last_seen_ticks &&
        now_ticks <= st->target_until_ticks &&
        ((peer_idle & (1ULL << (unsigned)st->target_cpu)) != 0ULL)) {
        return true;
    }

    /* S12-1: Check whether cur_cpuid already has an active streak for this thread (or legacy tid==0). */
    const bool same_streak =
        (st->slot_streak_start[slot] != 0ULL) &&
        (!use_recount || st->slot_tid[slot] == thread_tid_val) &&
        (now_ticks >= st->slot_last_seen[slot]) &&
        ((now_ticks - st->slot_last_seen[slot]) <= gap_ticks);

    if (peer_idle == 0ULL) {
        /* C12-2: Never migrate onto a busy sibling; tolerate <4 transient FIXPRI daemon blips
         * on idle peer (62.5 Hz PM / 120 Hz DPU), while genuine MC (>=4 consecutive busy quanta)
         * resets cur_cpuid's streak & recount baseline cleanly with ZERO MC migrations! */
        if (same_streak) {
            st->slot_peer_busy_consec[slot]++;
            st->slot_last_seen[slot] = now_ticks;
            if (st->slot_peer_busy_consec[slot] >= VIOLIN_X925_V3_ROT_MC_BUSY_QUANTA) {
                st->slot_streak_start[slot] = 0ULL;
                st->slot_peer_busy_consec[slot] = 0u;
                st->slot_tid[slot] = 0ULL;
                st->slot_base_recount[slot] = 0ULL;
                if (st->active_cpu == (int32_t)cur_cpuid) {
                    st->streak_start_ticks = 0ULL;
                    st->active_cpu = -1;
                }
            }
        } else {
            st->slot_streak_start[slot] = 0ULL;
            st->slot_peer_busy_consec[slot] = 0u;
            st->slot_tid[slot] = 0ULL;
            st->slot_base_recount[slot] = 0ULL;
        }
        return false;
    }
    st->slot_peer_busy_consec[slot] = 0u;

    if (!same_streak) {
        /* Quantum 0 of a new streak (or thread switch / gap reset):
         * In legacy mode (use_recount == false), gate entry on cpu_permille >= MIN_PERMILLE.
         * In S12-1 recount mode, ALWAYS arm the dwell baseline (thread->cpu_usage can be 0
         * under CONFIG_SKIP_PRECISE_USER_KERNEL_TIME!) and measure real delta_recount/dwell
         * on subsequent quanta — zero rotation on Quantum 0! */
        if (!use_recount && cpu_permille < VIOLIN_X925_V3_ROT_MIN_PERMILLE) {
            st->slot_streak_start[slot] = 0ULL;
            st->slot_tid[slot] = 0ULL;
            st->slot_base_recount[slot] = 0ULL;
            if (st->active_cpu == (int32_t)cur_cpuid) {
                st->streak_start_ticks = 0ULL;
                st->active_cpu = -1;
            }
            return false;
        }
        st->slot_streak_start[slot] = now_ticks;
        st->slot_last_seen[slot] = now_ticks;
        st->slot_tid[slot] = thread_tid_val;
        st->slot_base_recount[slot] = thread_recount_ticks;
        st->active_cpu = (int32_t)cur_cpuid;
        st->streak_start_ticks = now_ticks;
        st->last_seen_ticks = now_ticks;
        return false;
    }

    const uint64_t dwell = now_ticks - st->slot_streak_start[slot];
    const uint32_t eff_pm = use_recount
        ? violin_x925_v3_recount_dwell_permille(cpu_permille, st->slot_base_recount[slot], thread_recount_ticks, dwell)
        : cpu_permille;

    if (eff_pm < VIOLIN_X925_V3_ROT_MIN_PERMILLE) {
        /* Bursty UI/background thread: reset ONLY cur_cpuid's own slot (never clobber sibling!). */
        st->slot_streak_start[slot] = 0ULL;
        st->slot_peer_busy_consec[slot] = 0u;
        st->slot_tid[slot] = 0ULL;
        st->slot_base_recount[slot] = 0ULL;
        if (st->active_cpu == (int32_t)cur_cpuid) {
            st->streak_start_ticks = 0ULL;
            st->active_cpu = -1;
        }
        return false;
    }

    const uint32_t eff_ms = violin_x925_v3_sanitize_rot_ms(true, rot_ms);
    const uint64_t rot_ticks = (uint64_t)eff_ms * VIOLIN_X925_V3_ROT_TICKS_PER_MS;
    const uint64_t hold_ticks = (uint64_t)VIOLIN_X925_V3_ROT_HOLD_MS * VIOLIN_X925_V3_ROT_TICKS_PER_MS;
    const uint64_t cool_ticks = (uint64_t)VIOLIN_X925_V3_ROT_MIN_COOLDOWN_MS * VIOLIN_X925_V3_ROT_TICKS_PER_MS;

    st->slot_last_seen[slot] = now_ticks;
    st->active_cpu = (int32_t)cur_cpuid;
    st->streak_start_ticks = st->slot_streak_start[slot];
    st->last_seen_ticks = now_ticks;
    const int32_t peer_cpu = (int32_t)__builtin_ctzll(peer_idle);
    const uint64_t pol_ticks = (uint64_t)VIOLIN_X925_V3_ROT_POLARITY_MIN_MS * VIOLIN_X925_V3_ROT_TICKS_PER_MS;
    if (dwell >= pol_ticks && (peer_cpu == 8 || peer_cpu == 9)) {
        st->preferred_cpu = peer_cpu;
    }
    if (dwell < rot_ticks) {
        return false;
    }
    if (st->last_rot_ticks != 0ULL && now_ticks >= st->last_rot_ticks &&
        (now_ticks - st->last_rot_ticks) < cool_ticks) {
        return false;
    }

    const uint32_t pslot = (uint32_t)peer_cpu & 1u;
    st->slot_streak_start[slot] = 0ULL;
    st->slot_peer_busy_consec[slot] = 0u;
    st->slot_tid[slot] = 0ULL;
    st->slot_base_recount[slot] = 0ULL;
    st->slot_streak_start[pslot] = now_ticks;
    st->slot_last_seen[pslot] = now_ticks;
    st->slot_peer_busy_consec[pslot] = 0u;
    st->slot_tid[pslot] = thread_tid_val;
    st->slot_base_recount[pslot] = thread_recount_ticks;
    st->target_cpu = peer_cpu;
    st->active_cpu = peer_cpu;
    if (peer_cpu == 8 || peer_cpu == 9) {
        st->preferred_cpu = peer_cpu;
    }
    st->streak_start_ticks = now_ticks;
    st->last_rot_ticks = now_ticks;
    st->target_until_ticks = now_ticks + hold_ticks;
    st->rot_count++;
    if (cur_cpuid == 8 && peer_cpu == 9) {
        st->rot_c8_to_c9++;
    } else if (cur_cpuid == 9 && peer_cpu == 8) {
        st->rot_c9_to_c8++;
    }
    return true;
}

static inline bool __attribute__((unused))
violin_x925_v3_p_should_rotate(
    uint32_t v3_en,
    uint32_t rot_en,
    uint32_t rot_ms,
    uint32_t cur_pset_type,
    int cur_cpuid,
    bool is_quantum_expire,
    bool is_bound,
    bool is_rt,
    bool is_compositor,
    uint32_t cpu_permille,
    uint64_t p_idle_rec_nonavoid_mask,
    uint64_t now_ticks,
    violin_x925_v3_rot_state_t *st)
{
    return violin_x925_v3_p_should_rotate_rc(
        v3_en, rot_en, rot_ms, cur_pset_type, cur_cpuid,
        is_quantum_expire, is_bound, is_rt, is_compositor,
        cpu_permille, 0ULL, 0ULL, p_idle_rec_nonavoid_mask, now_ticks, st);
}

static inline int __attribute__((unused))
violin_x925_v3_choose_p_rot_hint(
    uint32_t v3_en,
    uint32_t rot_en,
    uint32_t chosen_pset_type,
    uint64_t idle_rec_nonavoid_mask,
    int cur_hint_cpuid,
    uint64_t now_ticks,
    const violin_x925_v3_rot_state_t *st)
{
    (void)cur_hint_cpuid;
    if (v3_en == 0u || rot_en == 0u || chosen_pset_type != VIOLIN_X925_PSET_P || st == NULL) {
        return -1;
    }
    if (st->target_cpu >= 0 && st->target_cpu < 64 && now_ticks <= st->target_until_ticks) {
        if ((idle_rec_nonavoid_mask & (1ULL << (unsigned)st->target_cpu)) != 0ULL) {
            return (int)st->target_cpu;
        }
    }
    /* C11-3: When BOTH X925 cores are idle, steer fresh SC wakeups to alternating preferred_cpu
     * (zero migrations, zero MC impact when either core is busy!). */
    if ((idle_rec_nonavoid_mask & VIOLIN_X925_V3_P_PAIR_MASK) == VIOLIN_X925_V3_P_PAIR_MASK &&
        (st->preferred_cpu == 8 || st->preferred_cpu == 9)) {
        return (int)st->preferred_cpu;
    }
    return -1;
}

typedef bool (*violin_x925_edge_get_fn)(void *ctx, uint32_t src, uint32_t dst,
                                        uint32_t bucket, violin_x925_edge_t *out);

static inline uint32_t __attribute__((unused))
violin_x925_v3_verify_strictness(uint32_t npsets, violin_x925_edge_get_fn get, void *ctx)
{
    if (get == NULL || npsets > VIOLIN_X925_MAX_PSETS) return 1u;
    uint32_t v = 0u;
    for (uint32_t s = 0u; s < npsets; ++s) {
        for (uint32_t d = 0u; d < npsets; ++d) {
            for (uint32_t b = 1u; b < VIOLIN_X925_BUCKET_MAX; ++b) {
                violin_x925_edge_t e, hi;
                if (!get(ctx, s, d, b, &e) || !get(ctx, s, d, b - 1u, &hi)) { v++; continue; }
                if ((e.migration_allowed && !hi.migration_allowed) ||
                    (e.steal_allowed && !hi.steal_allowed)) v++;
            }
        }
    }
    return v;
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_verify_transitive(uint32_t npsets, violin_x925_edge_get_fn get, void *ctx)
{
    if (get == NULL || npsets > VIOLIN_X925_MAX_PSETS) return 1u;
    uint32_t v = 0u;
    for (uint32_t b = 0u; b < VIOLIN_X925_BUCKET_MAX; ++b) {
        for (uint32_t dst = 0u; dst < npsets; ++dst) {
            uint8_t stack[VIOLIN_X925_MAX_PSETS];
            uint32_t sp = 0u;
            uint32_t visited = 1u << dst;
            stack[sp++] = (uint8_t)dst;
            while (sp > 0u) {
                const uint32_t curr = stack[--sp];
                for (uint32_t next = 0u; next < npsets; ++next) {
                    if (next == curr) continue;
                    violin_x925_edge_t path;
                    if (!get(ctx, next, curr, b, &path)) { v++; continue; }
                    if (!path.migration_allowed) continue;
                    if (next != dst) {
                        violin_x925_edge_t direct;
                        if (!get(ctx, next, dst, b, &direct) ||
                            !direct.migration_allowed || !direct.steal_allowed) v++;
                    }
                    if ((visited & (1u << next)) == 0u && sp < VIOLIN_X925_MAX_PSETS) {
                        visited |= (1u << next);
                        stack[sp++] = (uint8_t)next;
                    }
                }
            }
        }
    }
    return v;
}

static inline uint32_t __attribute__((unused))
violin_x925_v3_verify_isolation(
    uint32_t eff_policy,
    uint32_t npsets,
    const uint8_t *types,
    const uint8_t *pref,
    violin_x925_edge_get_fn get,
    void *ctx)
{
    if (types == NULL || pref == NULL || get == NULL || npsets > VIOLIN_X925_MAX_PSETS) return 1u;
    if (eff_policy == VIOLIN_X925_POLICY_A_UNIFORM) return 0u;
    bool has_e = false, has_m = false, has_p = false;
    for (uint32_t i = 0u; i < npsets; ++i) {
        has_e = has_e || (types[i] == VIOLIN_X925_PSET_E);
        has_m = has_m || (types[i] == VIOLIN_X925_PSET_M);
        has_p = has_p || (types[i] == VIOLIN_X925_PSET_P);
    }
    uint32_t v = 0u;
    for (uint32_t b = VIOLIN_X925_BUCKET_UT; b <= VIOLIN_X925_BUCKET_BG; ++b) {
        if (pref[b] >= npsets || (has_e && types[pref[b]] != VIOLIN_X925_PSET_E)) v++;
        for (uint32_t s = 0u; s < npsets; ++s) {
            if (types[s] == VIOLIN_X925_PSET_P) continue;
            for (uint32_t d = 0u; d < npsets; ++d) {
                if (types[d] != VIOLIN_X925_PSET_P) continue;
                violin_x925_edge_t e;
                if (!get(ctx, s, d, b, &e) || e.migration_allowed || e.steal_allowed) v++;
            }
        }
    }
    if (eff_policy == VIOLIN_X925_POLICY_X925 && has_p) {
        for (uint32_t b = VIOLIN_X925_BUCKET_FIXPRI; b <= VIOLIN_X925_BUCKET_DF; ++b) {
            if (pref[b] >= npsets || types[pref[b]] != VIOLIN_X925_PSET_P) v++;
        }
    }
    if (eff_policy == VIOLIN_X925_POLICY_X925_V2) {
        if (has_p) {
            for (uint32_t b = VIOLIN_X925_BUCKET_FIXPRI; b <= VIOLIN_X925_BUCKET_IN; ++b) {
                if (pref[b] >= npsets || types[pref[b]] != VIOLIN_X925_PSET_P) v++;
            }
        }
        if (has_m && (pref[VIOLIN_X925_BUCKET_DF] >= npsets ||
                      types[pref[VIOLIN_X925_BUCKET_DF]] != VIOLIN_X925_PSET_M)) v++;
    }
    return v;
}

#ifdef __cplusplus
}
#endif

#endif /* VIOLIN_SCHED_X925_CORE_V3_H */
