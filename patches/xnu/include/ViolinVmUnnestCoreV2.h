/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * ViolinVmUnnestCoreV2.h — Wave 3.57c pure freestanding C11 decision core for
 * zero-unnest no-op fast paths on sealed nested DYLD shared-region submaps in:
 *   1. `vm_map_protect()`       — strictly RO (`VM_PROT_READ`) no-op check
 *   2. `vm_map_behavior_set()`  — purely advisory paging hints (`DEFAULT`/`RANDOM`/
 *                                 `SEQUENTIAL`/`RSEQNTL` ONLY; NEVER `ZERO_WIRED_PAGES`!)
 *   3. `vm_map_inherit()`       — exact identity (`entry->inheritance == new_inheritance`)
 *
 * Why 100% safe & fail-closed:
 *   - All 3 paths require `enabled != 0` (`violin-dyld-ro-fast=0` kill-switch),
 *     `!is_kernel_pmap`, `entry_is_sub_map && entry_use_pmap && !entry_superpage`,
 *     `submap_is_nested && submap_is_sealed`, and strict containment
 *     `req_start >= entry_start && req_end <= entry_end && req_end > req_start`.
 *   - `vm_map_behavior_set()` on a sealed submap entry NEVER mutates protections or
 *     VM objects (`vm_fault.c:4769` reads leaf `submap_entry->behavior`, not parent
 *     submap entry's `behavior`, and POSIX/XNU `kern_mman.c:1403` define these 4
 *     behaviors as purely advisory). Yet stock `vm_map.c:14639` calls
 *     `vm_map_range_ex_lock(VMRL_EX_ATOMIC)` WITHOUT `VMRL_EX_NO_PMAP_UNNEST`,
 *     unnesting 32 MiB of shared L2/L3 page tables!
 *   - `vm_map_inherit()` when `entry->inheritance == new_inheritance` is mathematically
 *     an exact identity no-op.
 *   - Zero libc, 0 FP, 0 heap, 0 __DATA_CONST.
 */
#ifndef VIOLIN_VM_UNNEST_CORE_V2_H
#define VIOLIN_VM_UNNEST_CORE_V2_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIOLIN_VM_UNNEST_CORE_V2              2u
#define VIOLIN_VM_UNNEST_V2_SELFTEST_COUNT    14u
#define VIOLIN_VM_UNNEST_MAX_SUB_ENTRIES      1024u

#define VIOLIN_VM_PROT_NONE                   0x00u
#define VIOLIN_VM_PROT_READ                   0x01u
#define VIOLIN_VM_PROT_WRITE                  0x02u
#define VIOLIN_VM_PROT_EXECUTE                0x04u
#define VIOLIN_VM_PROT_COPY                   0x10u

#define VIOLIN_VM_BEHAVIOR_DEFAULT            0
#define VIOLIN_VM_BEHAVIOR_RANDOM             1
#define VIOLIN_VM_BEHAVIOR_SEQUENTIAL         2
#define VIOLIN_VM_BEHAVIOR_RSEQNTL            3

enum ViolinVmUnnestReason {
    VIOLIN_UNNEST_OK_FAST_RO        = 0,
    VIOLIN_UNNEST_SKIP_DISABLED     = 1,
    VIOLIN_UNNEST_SKIP_KERNEL_MAP   = 2,
    VIOLIN_UNNEST_SKIP_NOT_RO       = 3,
    VIOLIN_UNNEST_SKIP_PARENT_SHAPE = 4,
    VIOLIN_UNNEST_SKIP_SUBMAP_STATE = 5,
    VIOLIN_UNNEST_SKIP_RANGE_BOUNDS = 6,
    VIOLIN_UNNEST_SKIP_SUB_ENTRY    = 7,
    VIOLIN_UNNEST_SKIP_SET_MAX_DIFF = 8,
    VIOLIN_UNNEST_SKIP_HOLE_OR_CAP  = 9,
};

struct ViolinVmProtectParentCheck {
    bool     enabled;
    bool     is_kernel_pmap;
    bool     set_max;
    uint32_t new_prot;
    bool     entry_is_sub_map;
    bool     entry_use_pmap;
    bool     entry_superpage;
    uint32_t entry_prot;
    uint32_t entry_max_prot;
    uint64_t entry_start;
    uint64_t entry_end;
    uint64_t entry_offset;
    bool     submap_is_nested;
    bool     submap_is_sealed;
    uint64_t req_start;
    uint64_t req_end;
};

struct ViolinVmSubEntryCheck {
    bool     is_sub_map;
    bool     used_for_jit;
    bool     used_for_tpro;
    bool     override_nx;
    uint32_t prot;
    uint32_t max_prot;
    uint64_t range_start;
    uint64_t range_end;
};

struct ViolinVmSealedSubmapSpan {
    bool     enabled;
    bool     is_kernel_pmap;
    bool     entry_is_sub_map;
    bool     entry_use_pmap;
    bool     entry_superpage;
    bool     submap_is_nested;
    bool     submap_is_sealed;
    uint64_t entry_start;
    uint64_t entry_end;
    uint64_t req_start;
    uint64_t req_end;
};

static inline bool violin_vm_unnest_span_valid(const struct ViolinVmSealedSubmapSpan *s)
{
    if (!s || !s->enabled || s->is_kernel_pmap) {
        return false;
    }
    if (!s->entry_is_sub_map || !s->entry_use_pmap || s->entry_superpage) {
        return false;
    }
    if (!s->submap_is_nested || !s->submap_is_sealed) {
        return false;
    }
    if (s->req_end <= s->req_start ||
        s->req_start < s->entry_start ||
        s->req_end > s->entry_end) {
        return false;
    }
    return true;
}

static inline bool violin_vm_unnest_can_skip_behavior(
    const struct ViolinVmSealedSubmapSpan *s,
    int new_behavior)
{
    if (!violin_vm_unnest_span_valid(s)) {
        return false;
    }
    return (new_behavior == VIOLIN_VM_BEHAVIOR_DEFAULT ||
            new_behavior == VIOLIN_VM_BEHAVIOR_RANDOM ||
            new_behavior == VIOLIN_VM_BEHAVIOR_SEQUENTIAL ||
            new_behavior == VIOLIN_VM_BEHAVIOR_RSEQNTL);
}

static inline bool violin_vm_unnest_can_skip_inherit(
    const struct ViolinVmSealedSubmapSpan *s,
    uint32_t cur_inheritance,
    uint32_t new_inheritance)
{
    if (!violin_vm_unnest_span_valid(s)) {
        return false;
    }
    return cur_inheritance == new_inheritance;
}

static inline enum ViolinVmUnnestReason violin_vm_unnest_check_parent(
    const struct ViolinVmProtectParentCheck *p,
    uint64_t *sub_start_out,
    uint64_t *sub_end_out)
{
    if (!p || !p->enabled) {
        return VIOLIN_UNNEST_SKIP_DISABLED;
    }
    if (p->is_kernel_pmap) {
        return VIOLIN_UNNEST_SKIP_KERNEL_MAP;
    }
    if (p->new_prot != VIOLIN_VM_PROT_READ) {
        return VIOLIN_UNNEST_SKIP_NOT_RO;
    }
    if (!p->entry_is_sub_map || !p->entry_use_pmap || p->entry_superpage) {
        return VIOLIN_UNNEST_SKIP_PARENT_SHAPE;
    }
    if (p->entry_prot != VIOLIN_VM_PROT_READ ||
        (p->entry_max_prot & VIOLIN_VM_PROT_READ) != VIOLIN_VM_PROT_READ) {
        return VIOLIN_UNNEST_SKIP_PARENT_SHAPE;
    }
    if (!p->submap_is_nested || !p->submap_is_sealed) {
        return VIOLIN_UNNEST_SKIP_SUBMAP_STATE;
    }
    if (p->req_end <= p->req_start ||
        p->req_start < p->entry_start ||
        p->req_end > p->entry_end) {
        return VIOLIN_UNNEST_SKIP_RANGE_BOUNDS;
    }
    const uint64_t delta_start = p->req_start - p->entry_start;
    const uint64_t delta_end   = p->req_end - p->entry_start;
    if (p->entry_offset > UINT64_MAX - delta_end) {
        return VIOLIN_UNNEST_SKIP_RANGE_BOUNDS;
    }
    if (sub_start_out) *sub_start_out = p->entry_offset + delta_start;
    if (sub_end_out)   *sub_end_out   = p->entry_offset + delta_end;
    return VIOLIN_UNNEST_OK_FAST_RO;
}

static inline enum ViolinVmUnnestReason violin_vm_unnest_check_sub_entry(
    const struct ViolinVmSubEntryCheck *s,
    bool set_max,
    uint64_t expected_cur)
{
    if (!s || s->range_start > expected_cur || s->range_end <= expected_cur) {
        return VIOLIN_UNNEST_SKIP_HOLE_OR_CAP;
    }
    if (s->is_sub_map || s->used_for_jit || s->used_for_tpro || s->override_nx) {
        return VIOLIN_UNNEST_SKIP_SUB_ENTRY;
    }
    if (s->prot != VIOLIN_VM_PROT_READ ||
        (s->max_prot & VIOLIN_VM_PROT_READ) != VIOLIN_VM_PROT_READ) {
        return VIOLIN_UNNEST_SKIP_SUB_ENTRY;
    }
    if (set_max && s->max_prot != VIOLIN_VM_PROT_READ) {
        return VIOLIN_UNNEST_SKIP_SET_MAX_DIFF;
    }
    return VIOLIN_UNNEST_OK_FAST_RO;
}

static inline int violin_vm_unnest_v2_selftest(uint32_t *passed_out)
{
    uint32_t pass = 0u;
    struct ViolinVmProtectParentCheck base;
    base.enabled = true;
    base.is_kernel_pmap = false;
    base.set_max = false;
    base.new_prot = VIOLIN_VM_PROT_READ;
    base.entry_is_sub_map = true;
    base.entry_use_pmap = true;
    base.entry_superpage = false;
    base.entry_prot = VIOLIN_VM_PROT_READ;
    base.entry_max_prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_WRITE | VIOLIN_VM_PROT_EXECUTE;
    base.entry_start = 0x180000000ULL;
    base.entry_end   = 0x280000000ULL;
    base.entry_offset = 0x0ULL;
    base.submap_is_nested = true;
    base.submap_is_sealed = true;
    base.req_start = 0x1E0200000ULL;
    base.req_end   = 0x1E2200000ULL;

    struct ViolinVmSubEntryCheck sub;
    sub.is_sub_map = false;
    sub.used_for_jit = false;
    sub.used_for_tpro = false;
    sub.override_nx = false;
    sub.prot = VIOLIN_VM_PROT_READ;
    sub.max_prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_WRITE;
    sub.range_start = 0x060200000ULL;
    sub.range_end   = 0x062200000ULL;

    struct ViolinVmSealedSubmapSpan sp;
    sp.enabled = true;
    sp.is_kernel_pmap = false;
    sp.entry_is_sub_map = true;
    sp.entry_use_pmap = true;
    sp.entry_superpage = false;
    sp.submap_is_nested = true;
    sp.submap_is_sealed = true;
    sp.entry_start = 0x180000000ULL;
    sp.entry_end   = 0x280000000ULL;
    sp.req_start   = 0x1E0200000ULL;
    sp.req_end     = 0x1E2200000ULL;

    uint64_t ss = 0ULL, se = 0ULL;

    /* 1-8: Original vm_map_protect RO no-op suite */
    if (violin_vm_unnest_check_parent(&base, &ss, &se) == VIOLIN_UNNEST_OK_FAST_RO &&
        ss == 0x060200000ULL && se == 0x062200000ULL &&
        violin_vm_unnest_check_sub_entry(&sub, false, ss) == VIOLIN_UNNEST_OK_FAST_RO) {
        pass++;
    } else { if (passed_out) *passed_out = pass; return -1; }

    {
        struct ViolinVmProtectParentCheck p = base; p.enabled = false;
        if (violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_DISABLED) pass++;
        else { if (passed_out) *passed_out = pass; return -2; }
    }
    {
        struct ViolinVmProtectParentCheck p = base;
        p.new_prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_WRITE;
        bool r1 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_NOT_RO;
        p.new_prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_EXECUTE;
        bool r2 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_NOT_RO;
        p.new_prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_COPY;
        bool r3 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_NOT_RO;
        p.new_prot = VIOLIN_VM_PROT_NONE;
        bool r4 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_NOT_RO;
        if (r1 && r2 && r3 && r4) pass++;
        else { if (passed_out) *passed_out = pass; return -3; }
    }
    {
        struct ViolinVmProtectParentCheck p = base; p.is_kernel_pmap = true;
        bool r1 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_KERNEL_MAP;
        p = base; p.submap_is_sealed = false;
        bool r2 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_SUBMAP_STATE;
        p = base; p.submap_is_nested = false;
        bool r3 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_SUBMAP_STATE;
        p = base; p.req_end = p.entry_end + 0x4000ULL;
        bool r4 = violin_vm_unnest_check_parent(&p, &ss, &se) == VIOLIN_UNNEST_SKIP_RANGE_BOUNDS;
        if (r1 && r2 && r3 && r4) pass++;
        else { if (passed_out) *passed_out = pass; return -4; }
    }
    {
        struct ViolinVmSubEntryCheck s = sub; s.prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_WRITE;
        bool r1 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        s.prot = VIOLIN_VM_PROT_READ | VIOLIN_VM_PROT_EXECUTE;
        bool r2 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        s.prot = VIOLIN_VM_PROT_NONE;
        bool r3 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        if (r1 && r2 && r3) pass++;
        else { if (passed_out) *passed_out = pass; return -5; }
    }
    {
        struct ViolinVmSubEntryCheck s = sub; s.used_for_jit = true;
        bool r1 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        s = sub; s.used_for_tpro = true;
        bool r2 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        s = sub; s.is_sub_map = true;
        bool r3 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        s = sub; s.override_nx = true;
        bool r4 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_SUB_ENTRY;
        if (r1 && r2 && r3 && r4) pass++;
        else { if (passed_out) *passed_out = pass; return -6; }
    }
    {
        struct ViolinVmSubEntryCheck s = sub;
        bool r1 = violin_vm_unnest_check_sub_entry(&s, true, ss) == VIOLIN_UNNEST_SKIP_SET_MAX_DIFF;
        s.max_prot = VIOLIN_VM_PROT_READ;
        bool r2 = violin_vm_unnest_check_sub_entry(&s, true, ss) == VIOLIN_UNNEST_OK_FAST_RO;
        if (r1 && r2) pass++;
        else { if (passed_out) *passed_out = pass; return -7; }
    }
    {
        struct ViolinVmSubEntryCheck s = sub;
        s.range_start = ss + 0x4000ULL; s.range_end = ss + 0x8000ULL;
        bool r1 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_HOLE_OR_CAP;
        s.range_start = ss - 0x4000ULL; s.range_end = ss;
        bool r2 = violin_vm_unnest_check_sub_entry(&s, false, ss) == VIOLIN_UNNEST_SKIP_HOLE_OR_CAP;
        if (r1 && r2) pass++;
        else { if (passed_out) *passed_out = pass; return -8; }
    }

    /* 9. vm_map_behavior_set skips ONLY pure advisory hints (DEFAULT/RANDOM/SEQ/RSEQNTL) on sealed nested submap */
    if (violin_vm_unnest_can_skip_behavior(&sp, VIOLIN_VM_BEHAVIOR_DEFAULT) &&
        violin_vm_unnest_can_skip_behavior(&sp, VIOLIN_VM_BEHAVIOR_RANDOM) &&
        violin_vm_unnest_can_skip_behavior(&sp, VIOLIN_VM_BEHAVIOR_SEQUENTIAL) &&
        violin_vm_unnest_can_skip_behavior(&sp, VIOLIN_VM_BEHAVIOR_RSEQNTL)) {
        pass++;
    } else { if (passed_out) *passed_out = pass; return -9; }

    /* 10. vm_map_behavior_set NEVER skips ZERO_WIRED_PAGES (7) or other behaviors */
    if (!violin_vm_unnest_can_skip_behavior(&sp, 7) &&
        !violin_vm_unnest_can_skip_behavior(&sp, 4) &&
        !violin_vm_unnest_can_skip_behavior(&sp, -1)) {
        pass++;
    } else { if (passed_out) *passed_out = pass; return -10; }

    /* 11. vm_map_behavior_set respects kill-switch, kernel map, unsealed, and out-of-bounds */
    {
        struct ViolinVmSealedSubmapSpan t = sp; t.enabled = false;
        bool r1 = !violin_vm_unnest_can_skip_behavior(&t, VIOLIN_VM_BEHAVIOR_RANDOM);
        t = sp; t.is_kernel_pmap = true;
        bool r2 = !violin_vm_unnest_can_skip_behavior(&t, VIOLIN_VM_BEHAVIOR_RANDOM);
        t = sp; t.submap_is_sealed = false;
        bool r3 = !violin_vm_unnest_can_skip_behavior(&t, VIOLIN_VM_BEHAVIOR_RANDOM);
        t = sp; t.req_end = t.entry_end + 0x1000ULL;
        bool r4 = !violin_vm_unnest_can_skip_behavior(&t, VIOLIN_VM_BEHAVIOR_RANDOM);
        if (r1 && r2 && r3 && r4) pass++;
        else { if (passed_out) *passed_out = pass; return -11; }
    }

    /* 12. vm_map_inherit skips exact identity match (SHARE == SHARE) on sealed nested submap */
    if (violin_vm_unnest_can_skip_inherit(&sp, 0u, 0u) &&
        violin_vm_unnest_can_skip_inherit(&sp, 1u, 1u)) {
        pass++;
    } else { if (passed_out) *passed_out = pass; return -12; }

    /* 13. vm_map_inherit NEVER skips when inheritance actually changes */
    if (!violin_vm_unnest_can_skip_inherit(&sp, 0u, 1u) &&
        !violin_vm_unnest_can_skip_inherit(&sp, 0u, 2u)) {
        pass++;
    } else { if (passed_out) *passed_out = pass; return -13; }

    /* 14. vm_map_inherit respects kill-switch, non-nested, empty range, superpage */
    {
        struct ViolinVmSealedSubmapSpan t = sp; t.enabled = false;
        bool r1 = !violin_vm_unnest_can_skip_inherit(&t, 0u, 0u);
        t = sp; t.entry_use_pmap = false;
        bool r2 = !violin_vm_unnest_can_skip_inherit(&t, 0u, 0u);
        t = sp; t.req_end = t.req_start;
        bool r3 = !violin_vm_unnest_can_skip_inherit(&t, 0u, 0u);
        t = sp; t.entry_superpage = true;
        bool r4 = !violin_vm_unnest_can_skip_inherit(&t, 0u, 0u);
        if (r1 && r2 && r3 && r4) pass++;
        else { if (passed_out) *passed_out = pass; return -14; }
    }

    if (passed_out) *passed_out = pass;
    return (pass == VIOLIN_VM_UNNEST_V2_SELFTEST_COUNT) ? 0 : -15;
}

#ifdef __cplusplus
}
#endif

#endif /* VIOLIN_VM_UNNEST_CORE_V2_H */
