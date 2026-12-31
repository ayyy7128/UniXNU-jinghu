// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * JinghuNpu.cpp — XRING O1 NPU / HPC (6-Core VeriSilicon VIP9000 NanoQI MP6, 44 TOPS INT8)
 *                 Native macOS 27.3 Kernel Driver for Xiaomi Pad 7 Ultra (jinghu / O80)
 *
 * Combines 100% silicon-verified register maps & safety contracts from:
 *   - O1-WoA-Drivers/drivers/npu_hpc/{o1npu_regs.h,o1npu_core.h,o1npu_core.c}
 *   - Hi-Jiajun/xiaomi-xring-o1-user-drivers/npu-nnrt (VIP9000 NanoQI MP6 protocol)
 *
 * Hardware Safety Guarantees:
 *   1. PRJ-060 TrustZone Firewall enforced on EVERY MMIO read/write via o1npu_is_phys_addr_allowed()
 *      (NEVER accesses NPU Secure CRG 0xE9C64000..0xE9C6FFFF).
 *   2. Boot runs strictly in Stage 1..3 read-only telemetry mode (ZERO writes, ZERO unpowered
 *      0xE9400000 npu_smmu or 0xE9626000 hpc_mbox accesses -> 0-SError guarantee).
 *   3. All BL31 EL3 SMCs (0xC3002501, 0xC3002300, 0xC3000400..0409) strictly pinned to CPU0.
 *   4. On-demand power-on & SMMU/MBOX probe gated by o1npu_subsys_probe_guarded():
 *      requires Mode 3 1->0->1 handshake + 0xC3002300 powered + 0xC3002501 active(0x2EE).
 */

#include "o1npu_core.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <string.h>

extern "C" {
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
processor_t cpu_to_processor(int cpu);
processor_t thread_bind(processor_t processor);
}

namespace {

struct NpuMmioWin {
    uint64_t phys = 0ULL;
    uint32_t size = 0u;
    volatile uint8_t *va = nullptr;

    bool map(uint64_t pa, uint32_t sz) {
        if (va) return true;
        vm_offset_t v = ml_io_map(static_cast<vm_offset_t>(pa), sz);
        if (!v) return false;
        phys = pa;
        size = sz;
        va   = reinterpret_cast<volatile uint8_t *>(v);
        return true;
    }
};

struct JinghuNpuState {
    IOLock *lock = nullptr;
    bool initialized = false;
    bool mapped = false;

    NpuMmioWin wVote;   /* 0xEB010000 VoteMng XCTRL_CPU */
    NpuMmioWin wHwlock; /* 0xE1500000 LPIS hwspinlock bank 1 */
    NpuMmioWin wActrl;  /* 0xE1508000 LPIS ACTRL */
    NpuMmioWin wSmmu;   /* 0xE9400000 ARM SMMUv3 NPU (gated!) */
    NpuMmioWin wMbox;   /* 0xE9626000 HPC Mailbox IPCM (gated!) */

    uint32_t stage = 0u;      /* 0=init, 3=ro_telemetry, 6=power+smmu+mbox verified */
    uint32_t powerMask = 0u;  /* active O1NPU_PWR_DOMAIN_* voted by macOS */
    uint32_t reqOppMhz = 0u;
    int32_t  lastCtrlCmd = 0;
    int32_t  lastCtrlRc  = 0;

    O1NPU_BOOT_TELEM   telem{};
    O1NPU_PROBE_RESULT probe{};
    O1NPU_VRING_QUEUE  vring{};
    uint32_t vringTestPass = 0u;
    uint32_t vringLastCrc  = 0u;
    uint64_t vringTasksDone = 0ULL;
};

static JinghuNpuState gNpu;

static void smc5OnCpu0(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t out[5])
{
    processor_t p0 = cpu_to_processor(0);
    processor_t prev = thread_bind(p0);
    thread_block(THREAD_CONTINUE_NULL);
    register uint64_t r0 __asm__("x0") = fid;
    register uint64_t r1 __asm__("x1") = a1;
    register uint64_t r2 __asm__("x2") = a2;
    register uint64_t r3 __asm__("x3") = a3;
    register uint64_t r4 __asm__("x4") = a4;
    __asm__ volatile("smc #0"
                     : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4)
                     :
                     : "x5", "x6", "x7", "memory");
    thread_bind(prev);
    if (out) {
        out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3; out[4] = r4;
    }
}

static volatile uint8_t *resolveNpuAperture(JinghuNpuState *s, uint64_t physBase, uint32_t off)
{
    if (!s || !o1npu_is_phys_addr_allowed(physBase, off, 4u)) return nullptr;
    switch (physBase) {
    case XRING_NPU_VOTE_MNG_BASE:    return s->wVote.va;
    case XRING_LPIS_HWSPINLOCK_BASE: return s->wHwlock.va;
    case XRING_LPIS_ACTRL_BASE:      return s->wActrl.va;
    case XRING_NPU_SMMU_BASE:        return s->wSmmu.va;
    case XRING_HPC_MBOX_BASE:        return s->wMbox.va;
    default: return nullptr;
    }
}

static uint32_t npuRd32(void *ctx, uint64_t physBase, uint32_t off)
{
    auto *s = static_cast<JinghuNpuState *>(ctx);
    volatile uint8_t *base = resolveNpuAperture(s, physBase, off);
    if (!base) return 0u;
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static void npuWr32(void *ctx, uint64_t physBase, uint32_t off, uint32_t val)
{
    auto *s = static_cast<JinghuNpuState *>(ctx);
    volatile uint8_t *base = resolveNpuAperture(s, physBase, off);
    if (!base) return;
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void npuStallUs(void *, uint32_t us)
{
    if (us >= 1000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static void npuSmc5(void *, uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t out[5])
{
    smc5OnCpu0(fid, a1, a2, a3, a4, out);
}

static O1NPU_HW_OPS makeNpuOps(JinghuNpuState *s)
{
    O1NPU_HW_OPS ops{};
    ops.ctx      = s;
    ops.rd32     = npuRd32;
    ops.wr32     = npuWr32;
    ops.stall_us = npuStallUs;
    ops.smc5     = npuSmc5;
    return ops;
}

static void runVringSelftestLocked(JinghuNpuState *s)
{
    static const uint8_t kPing[16] = {
        'O', '1', 'N', 'P', 'U', '_', 'V', 'I', 'P', '9', '0', '0', '0', '_', 'O', 'K'
    };
    uint32_t descIdx = 0u, crc = 0u;
    uint64_t taskId = 0ULL;
    int rc1 = o1npu_vring_enqueue(&s->vring, kPing, sizeof(kPing), &descIdx, &taskId, &crc);
    int rc2 = (rc1 == 0) ? o1npu_vring_complete_one(&s->vring, descIdx, sizeof(kPing)) : -1;
    if (rc1 == 0 && rc2 == 0) {
        s->vringTestPass = 1u;
        s->vringLastCrc  = crc;
        s->vringTasksDone++;
    } else {
        s->vringTestPass = 0u;
    }
}

static bool ensureMappedLocked(JinghuNpuState *s)
{
    if (s->mapped) return true;
    bool ok = s->wVote.map(XRING_NPU_VOTE_MNG_BASE, XRING_NPU_VOTE_MNG_SIZE) &&
              s->wHwlock.map(XRING_LPIS_HWSPINLOCK_BASE, XRING_LPIS_HWSPINLOCK_SIZE) &&
              s->wActrl.map(XRING_LPIS_ACTRL_BASE, XRING_LPIS_ACTRL_SIZE) &&
              s->wSmmu.map(XRING_NPU_SMMU_BASE, XRING_NPU_SMMU_MAP_SIZE) &&
              s->wMbox.map(XRING_HPC_MBOX_BASE, XRING_HPC_MBOX_SIZE);
    s->mapped = ok;
    return ok;
}

static void npuBringupWorker(void *, wait_result_t)
{
    IOSleep(300);
    IOLockLock(gNpu.lock);
    if (ensureMappedLocked(&gNpu)) {
        O1NPU_HW_OPS ops = makeNpuOps(&gNpu);
        o1npu_vring_init(&gNpu.vring);
        runVringSelftestLocked(&gNpu);
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
        gNpu.stage = 3u;
        printf("[JINGHU_NPU] VIP9000 NanoQI MP6 (6-core 44 TOPS) RO telemetry: smc_prof=(rc=%llu f0=%llukHz v=%llu act=0x%llx) xctrl=(rc=%llu x1=0x%llx) vm_opp=(%u/%u/%u MHz) m3_ack=(%u,%u,%u) usage=%u vring_crc=0x%08x\n",
               static_cast<unsigned long long>(gNpu.telem.smc.prof_rc),
               static_cast<unsigned long long>(gNpu.telem.smc.prof_freq0_khz),
               static_cast<unsigned long long>(gNpu.telem.smc.prof_volt_raw),
               static_cast<unsigned long long>(gNpu.telem.smc.prof_active_flag),
               static_cast<unsigned long long>(gNpu.telem.smc.xctrl_rc),
               static_cast<unsigned long long>(gNpu.telem.smc.xctrl_x1),
               gNpu.telem.vm_m2_min_mhz, gNpu.telem.vm_m2_max_mhz, gNpu.telem.vm_m2_dmd_mhz,
               gNpu.telem.vm_m3_ack_subsys & 1u, gNpu.telem.vm_m3_ack_vdsp & 1u, gNpu.telem.vm_m3_ack_ocm & 1u,
               gNpu.telem.lpis_usage_status, gNpu.vringLastCrc);
    } else {
        printf("[JINGHU_NPU] ERR: ml_io_map failed\n");
    }
    IOLockUnlock(gNpu.lock);
    thread_terminate(current_thread());
}

} // namespace

extern "C" void jinghu_npu_probe(void)
{
    if (gNpu.initialized) return;
    gNpu.initialized = true;
    gNpu.lock = IOLockAlloc();
    if (!gNpu.lock) return;
    thread_t th = nullptr;
    if (kernel_thread_start(npuBringupWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" int jinghu_npu_control(int set, int value)
{
    if (!gNpu.lock) return -19;
    if (!set) {
        return gNpu.lastCtrlCmd;
    }
    IOLockLock(gNpu.lock);
    if (!ensureMappedLocked(&gNpu)) {
        gNpu.lastCtrlRc = -12;
        IOLockUnlock(gNpu.lock);
        return -12;
    }
    O1NPU_HW_OPS ops = makeNpuOps(&gNpu);
    gNpu.lastCtrlCmd = value;
    int rc = 0;

    if (value == 0) {
        /* Safe power OFF for any domains voted ON by macOS */
        if (gNpu.powerMask & O1NPU_PWR_DOMAIN_SUBSYS) {
            O1NPU_M3_HANDSHAKE hs{};
            rc = o1npu_m3_vote_guarded(&ops, XRING_NPU_M3_ARB_SUBSYS, XRING_NPU_M3_DEFAULT_CH, 0, &hs, nullptr);
            gNpu.powerMask &= ~O1NPU_PWR_DOMAIN_SUBSYS;
        }
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
        if (gNpu.stage > 3u) gNpu.stage = 3u;
        printf("[JINGHU_NPU] ctrl=0 (power_off) rc=%d\n", rc);
    } else if (value == 1) {
        /* Guard against SError on unpowered SMMUv3/Mailbox: on XRING O1, VoteMng m3_ack
         * can read 1 even while SMC prof_active_flag==0 (NPU rail gated by M3 firmware).
         * Only run SMMUv3/Mailbox MMIO probe once M3 confirms NPU domain active! */
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
        if (gNpu.telem.smc.prof_active_flag == 0ULL && gNpu.telem.smc.prof_freq0_khz == 0ULL) {
            gNpu.probe.gate_rc = -110;
            gNpu.probe.smmu_accessed = 0u;
            gNpu.probe.mbox_accessed = 0u;
            rc = -110;
            printf("[JINGHU_NPU] ctrl=1 blocked safely: M3 NPU power rail inactive (act=0x0 f0=0kHz), skipping gated SMMUv3/Mailbox MMIO\n");
        } else {
            rc = o1npu_subsys_probe_guarded(&ops, &gNpu.probe);
            if (rc == O1NPU_GATE_ALLOW) {
                gNpu.powerMask |= O1NPU_PWR_DOMAIN_SUBSYS;
                gNpu.stage = gNpu.probe.smmu_idr_match ? 6u : 5u;
            }
            (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
            printf("[JINGHU_NPU] ctrl=1 (power_probe) gate_rc=%d smmu_acc=%u match=%u idr=(%08x,%08x,%08x,%08x) mbox_ris=(%x,%x,%x) freq0=%llukHz act=0x%llx\n",
                   gNpu.probe.gate_rc, gNpu.probe.smmu_accessed, gNpu.probe.smmu_idr_match,
                   gNpu.probe.smmu_idr0, gNpu.probe.smmu_idr1, gNpu.probe.smmu_idr3, gNpu.probe.smmu_idr5,
                   gNpu.probe.mbox_ris[0], gNpu.probe.mbox_ris[1], gNpu.probe.mbox_ris[2],
                   static_cast<unsigned long long>(gNpu.probe.smc.prof_freq0_khz),
                   static_cast<unsigned long long>(gNpu.probe.smc.prof_active_flag));
        }
    } else if (value == 2) {
        /* Refresh RO telemetry + run VirtIO RPMsg vring loopback self-test */
        runVringSelftestLocked(&gNpu);
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
        rc = gNpu.vringTestPass ? 0 : -5;
    } else if (o1npu_freq_is_valid_opp(static_cast<uint32_t>(value))) {
        /* VoteMng Mode 2 5-OPP frequency vote (177 / 355 / 538 / 855 / 1200 MHz) */
        const uint32_t mhz = static_cast<uint32_t>(value);
        const uint32_t vword = o1npu_m2_encode_vote(mhz);
        ops.wr32(ops.ctx, XRING_NPU_VOTE_MNG_BASE,
                 XRING_VM_M2_MIN_VOTE_REG(XRING_NPU_M2_ARB_FREQ, XRING_NPU_M2_MIN_CH), vword);
        ops.wr32(ops.ctx, XRING_NPU_VOTE_MNG_BASE,
                 XRING_VM_M2_MAX_VOTE_REG(XRING_NPU_M2_ARB_FREQ, XRING_NPU_M2_MAX_CH),
                 o1npu_m2_encode_vote(1200u));
        IODelay(200);
        gNpu.reqOppMhz = mhz;
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
        printf("[JINGHU_NPU] ctrl=%u MHz -> vm_opp=(min=%u,max=%u,dmd=%u) smc_f0=%llukHz\n",
               mhz, gNpu.telem.vm_m2_min_mhz, gNpu.telem.vm_m2_max_mhz, gNpu.telem.vm_m2_dmd_mhz,
               static_cast<unsigned long long>(gNpu.telem.smc.prof_freq0_khz));
    } else {
        rc = -22;
    }

    gNpu.lastCtrlRc = rc;
    IOLockUnlock(gNpu.lock);
    return rc;
}

extern "C" size_t jinghu_npu_format_status(char *out, size_t cap)
{
    if (!out || cap < 128u || !gNpu.lock) return 0u;
    IOLockLock(gNpu.lock);
    if (gNpu.mapped) {
        O1NPU_HW_OPS ops = makeNpuOps(&gNpu);
        (void)o1npu_boot_telemetry_readonly(&ops, &gNpu.telem);
    }
    const O1NPU_BOOT_TELEM t = gNpu.telem;
    const O1NPU_PROBE_RESULT p = gNpu.probe;
    const uint32_t stg = gNpu.stage;
    const uint32_t pmask = gNpu.powerMask;
    const uint32_t reqOpp = gNpu.reqOppMhz;
    const int32_t lcmd = gNpu.lastCtrlCmd;
    const int32_t lrc = gNpu.lastCtrlRc;
    const uint32_t vpass = gNpu.vringTestPass;
    const uint32_t vcrc = gNpu.vringLastCrc;
    const uint64_t vdone = gNpu.vringTasksDone;
    IOLockUnlock(gNpu.lock);

    int n = snprintf(out, cap,
        "npu   : VIP9000 NanoQI MP6 (6-core, 44 TOPS INT8, 10MB VIP-SRAM, 252KB OCM) stg=%u pwr=0x%x req_opp=%uMHz cmd=%d(rc=%d)\n"
        "  smc : prof(rc=%llu f0=%llukHz f1=%llukHz volt=%llu act=0x%llx) xctrl(rc=%llu x1=0x%llx)\n"
        "  vm  : opp_mhz=(min=%u,max=%u,dmd=%u) m3_ack=(sub=%u,vdsp=%u,ocm=%u) lpis_usage=%u hwlock83=0x%02x\n"
        "  hw  : gate_rc=%d smmu(acc=%u match=%u idr=%08x/%08x/%08x/%08x) mbox(acc=%u ris=%x/%x/%x) vring(ok=%u done=%llu crc=0x%08x)",
        stg, pmask, reqOpp, lcmd, lrc,
        static_cast<unsigned long long>(t.smc.prof_rc),
        static_cast<unsigned long long>(t.smc.prof_freq0_khz),
        static_cast<unsigned long long>(t.smc.prof_freq1_khz),
        static_cast<unsigned long long>(t.smc.prof_volt_raw),
        static_cast<unsigned long long>(t.smc.prof_active_flag),
        static_cast<unsigned long long>(t.smc.xctrl_rc),
        static_cast<unsigned long long>(t.smc.xctrl_x1),
        t.vm_m2_min_mhz, t.vm_m2_max_mhz, t.vm_m2_dmd_mhz,
        t.vm_m3_ack_subsys & 1u, t.vm_m3_ack_vdsp & 1u, t.vm_m3_ack_ocm & 1u,
        t.lpis_usage_status, t.lpis_hwlock83_mid,
        p.gate_rc, p.smmu_accessed, p.smmu_idr_match,
        p.smmu_idr0, p.smmu_idr1, p.smmu_idr3, p.smmu_idr5,
        p.mbox_accessed, p.mbox_ris[0], p.mbox_ris[1], p.mbox_ris[2],
        vpass, static_cast<unsigned long long>(vdone), vcrc);
    return (n > 0) ? static_cast<size_t>(n) : 0u;
}
