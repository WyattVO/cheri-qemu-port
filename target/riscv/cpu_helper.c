/*
 * RISC-V CPU helpers for qemu.
 *
 * Copyright (c) 2016-2017 Sagar Karandikar, sagark@eecs.berkeley.edu
 * Copyright (c) 2017-2018 SiFive, Inc.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "system/cpus.h"
#include "internals.h"
#include "pmu.h"
#include "exec/cputlb.h"
#include "accel/tcg/probe.h"
#include "exec/tlb-flags.h"
#include "exec/log_instr.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "system/memory.h"
#include "instmap.h"
#include "tcg/tcg-op.h"
#include "accel/tcg/cpu-ops.h"
#include "trace.h"
#include "semihosting/common-semi.h"
#include "system/cpu-timers.h"
#include "exec/icount.h"
#include "disas/disas.h"
#include "helper_utils.h"
#ifdef TARGET_CHERI
#include "cheri-helper-utils.h"
#include "cheri_tagmem.h"
#endif

#ifdef TARGET_CHERI
#define COPY_SPECIAL_REG(env, dst, cheri_dst, src, cheri_src)   \
    do {                                                        \
        (env)->cheri_dst = (env)->cheri_src;                    \
    } while (false)
#else
#define COPY_SPECIAL_REG(env, dst, cheri_dst, src, cheri_src)   \
    do {                                                        \
        (env)->dst = (env)->src;                                \
    } while (false)
#endif
#include "cpu_bits.h"
#include "debug.h"
#include "pmp.h"
#include "qemu/plugin.h"

int riscv_env_mmu_index(CPURISCVState *env, bool ifetch)
{
#ifdef CONFIG_USER_ONLY
    return 0;
#else
    bool virt = env->virt_enabled;
    int mode = env->priv;

    /* All priv -> mmu_idx mapping are here */
    if (!ifetch) {
        uint64_t status = env->mstatus;

        if (mode == PRV_M && get_field(status, MSTATUS_MPRV)) {
            mode = get_field(env->mstatus, MSTATUS_MPP);
            virt = get_field(env->mstatus, MSTATUS_MPV) &&
                   (mode != PRV_M);
            if (virt) {
                status = env->vsstatus;
            }
        }
        if (mode == PRV_S && get_field(status, MSTATUS_SUM)) {
            mode = MMUIdx_S_SUM;
        }
    }

    return mode | (virt ? MMU_2STAGE_BIT : 0);
#endif
}

bool cpu_get_fcfien(CPURISCVState *env)
{
    /* no cfi extension, return false */
    if (!env_archcpu(env)->cfg.ext_zicfilp) {
        return false;
    }

    switch (env->priv) {
    case PRV_U:
        if (riscv_has_ext(env, RVS)) {
            return env->senvcfg & SENVCFG_LPE;
        }
        return env->menvcfg & MENVCFG_LPE;
#ifndef CONFIG_USER_ONLY
    case PRV_S:
        if (env->virt_enabled) {
            return env->henvcfg & HENVCFG_LPE;
        }
        return env->menvcfg & MENVCFG_LPE;
    case PRV_M:
        return env->mseccfg & MSECCFG_MLPE;
#endif
    default:
        g_assert_not_reached();
    }
}

bool cpu_get_bcfien(CPURISCVState *env)
{
    /* no cfi extension, return false */
    if (!env_archcpu(env)->cfg.ext_zicfiss) {
        return false;
    }

    switch (env->priv) {
    case PRV_U:
        /*
         * If S is not implemented then shadow stack for U can't be turned on
         * It is checked in `riscv_cpu_validate_set_extensions`, so no need to
         * check here or assert here
         */
        return env->senvcfg & SENVCFG_SSE;
#ifndef CONFIG_USER_ONLY
    case PRV_S:
        if (env->virt_enabled) {
            return env->henvcfg & HENVCFG_SSE;
        }
        return env->menvcfg & MENVCFG_SSE;
    case PRV_M: /* M-mode shadow stack is always off */
        return false;
#endif
    default:
        g_assert_not_reached();
    }
}

bool riscv_env_smode_dbltrp_enabled(CPURISCVState *env, bool virt)
{
#ifdef CONFIG_USER_ONLY
    return false;
#else
    if (virt) {
        return (env->henvcfg & HENVCFG_DTE) != 0;
    } else {
        return (env->menvcfg & MENVCFG_DTE) != 0;
    }
#endif
}


RISCVPmPmm riscv_pm_get_pmm(CPURISCVState *env)
{
#ifndef CONFIG_USER_ONLY
    int priv_mode = cpu_address_mode(env);

    if (get_field(env->mstatus, MSTATUS_MPRV) &&
        get_field(env->mstatus, MSTATUS_MXR)) {
        return PMM_FIELD_DISABLED;
    }

    /* Get current PMM field */
    switch (priv_mode) {
    case PRV_M:
        if (riscv_cpu_cfg(env)->ext_smmpm) {
            return get_field(env->mseccfg, MSECCFG_PMM);
        }
        break;
    case PRV_S:
        if (riscv_cpu_cfg(env)->ext_smnpm) {
            if (get_field(env->mstatus, MSTATUS_MPV)) {
                return get_field(env->henvcfg, HENVCFG_PMM);
            } else {
                return get_field(env->menvcfg, MENVCFG_PMM);
            }
        }
        break;
    case PRV_U:
        if (riscv_has_ext(env, RVS)) {
            if (riscv_cpu_cfg(env)->ext_ssnpm) {
                return get_field(env->senvcfg, SENVCFG_PMM);
            }
        } else {
            if (riscv_cpu_cfg(env)->ext_smnpm) {
                return get_field(env->menvcfg, MENVCFG_PMM);
            }
        }
        break;
    default:
        g_assert_not_reached();
    }
    return PMM_FIELD_DISABLED;
#else
    return PMM_FIELD_DISABLED;
#endif
}

RISCVPmPmm riscv_pm_get_virt_pmm(CPURISCVState *env)
{
#ifndef CONFIG_USER_ONLY
    int priv_mode = cpu_address_mode(env);

    if (priv_mode == PRV_U) {
        return get_field(env->hstatus, HSTATUS_HUPMM);
    } else {
        if (get_field(env->hstatus, HSTATUS_SPVP)) {
            return get_field(env->henvcfg, HENVCFG_PMM);
        } else {
            return get_field(env->senvcfg, SENVCFG_PMM);
        }
    }
#else
    return PMM_FIELD_DISABLED;
#endif
}

bool riscv_cpu_virt_mem_enabled(CPURISCVState *env)
{
#ifndef CONFIG_USER_ONLY
    int satp_mode = 0;
    int priv_mode = cpu_address_mode(env);

    if (riscv_cpu_mxl(env) == MXL_RV32) {
        satp_mode = get_field(env->satp, SATP32_MODE);
    } else {
        satp_mode = get_field(env->satp, SATP64_MODE);
    }

    return ((satp_mode != VM_1_10_MBARE) && (priv_mode != PRV_M));
#else
    return false;
#endif
}

uint32_t riscv_pm_get_pmlen(RISCVPmPmm pmm)
{
    switch (pmm) {
    case PMM_FIELD_DISABLED:
        return 0;
    case PMM_FIELD_PMLEN7:
        return 7;
    case PMM_FIELD_PMLEN16:
        return 16;
    default:
        g_assert_not_reached();
    }
}

#ifndef CONFIG_USER_ONLY

/*
 * The HS-mode is allowed to configure priority only for the
 * following VS-mode local interrupts:
 *
 * 0  (Reserved interrupt, reads as zero)
 * 1  Supervisor software interrupt
 * 4  (Reserved interrupt, reads as zero)
 * 5  Supervisor timer interrupt
 * 8  (Reserved interrupt, reads as zero)
 * 13 (Reserved interrupt)
 * 14 "
 * 15 "
 * 16 "
 * 17 "
 * 18 "
 * 19 "
 * 20 "
 * 21 "
 * 22 "
 * 23 "
 */

static const int hviprio_index2irq[] = {
    0, 1, 4, 5, 8, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23 };
static const int hviprio_index2rdzero[] = {
    1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

int riscv_cpu_hviprio_index2irq(int index, int *out_irq, int *out_rdzero)
{
    if (index < 0 || ARRAY_SIZE(hviprio_index2irq) <= index) {
        return -EINVAL;
    }

    if (out_irq) {
        *out_irq = hviprio_index2irq[index];
    }

    if (out_rdzero) {
        *out_rdzero = hviprio_index2rdzero[index];
    }

    return 0;
}

/*
 * Default priorities of local interrupts are defined in the
 * RISC-V Advanced Interrupt Architecture specification.
 *
 * ----------------------------------------------------------------
 *  Default  |
 *  Priority | Major Interrupt Numbers
 * ----------------------------------------------------------------
 *  Highest  | 47, 23, 46, 45, 22, 44,
 *           | 43, 21, 42, 41, 20, 40
 *           |
 *           | 11 (0b),  3 (03),  7 (07)
 *           |  9 (09),  1 (01),  5 (05)
 *           | 12 (0c)
 *           | 10 (0a),  2 (02),  6 (06)
 *           |
 *           | 39, 19, 38, 37, 18, 36,
 *  Lowest   | 35, 17, 34, 33, 16, 32
 * ----------------------------------------------------------------
 */
static const uint8_t default_iprio[64] = {
    /* Custom interrupts 48 to 63 */
    [63] = IPRIO_MMAXIPRIO,
    [62] = IPRIO_MMAXIPRIO,
    [61] = IPRIO_MMAXIPRIO,
    [60] = IPRIO_MMAXIPRIO,
    [59] = IPRIO_MMAXIPRIO,
    [58] = IPRIO_MMAXIPRIO,
    [57] = IPRIO_MMAXIPRIO,
    [56] = IPRIO_MMAXIPRIO,
    [55] = IPRIO_MMAXIPRIO,
    [54] = IPRIO_MMAXIPRIO,
    [53] = IPRIO_MMAXIPRIO,
    [52] = IPRIO_MMAXIPRIO,
    [51] = IPRIO_MMAXIPRIO,
    [50] = IPRIO_MMAXIPRIO,
    [49] = IPRIO_MMAXIPRIO,
    [48] = IPRIO_MMAXIPRIO,

    /* Custom interrupts 24 to 31 */
    [31] = IPRIO_MMAXIPRIO,
    [30] = IPRIO_MMAXIPRIO,
    [29] = IPRIO_MMAXIPRIO,
    [28] = IPRIO_MMAXIPRIO,
    [27] = IPRIO_MMAXIPRIO,
    [26] = IPRIO_MMAXIPRIO,
    [25] = IPRIO_MMAXIPRIO,
    [24] = IPRIO_MMAXIPRIO,

    [47] = IPRIO_DEFAULT_UPPER,
    [23] = IPRIO_DEFAULT_UPPER + 1,
    [46] = IPRIO_DEFAULT_UPPER + 2,
    [45] = IPRIO_DEFAULT_UPPER + 3,
    [22] = IPRIO_DEFAULT_UPPER + 4,
    [44] = IPRIO_DEFAULT_UPPER + 5,

    [43] = IPRIO_DEFAULT_UPPER + 6,
    [21] = IPRIO_DEFAULT_UPPER + 7,
    [42] = IPRIO_DEFAULT_UPPER + 8,
    [41] = IPRIO_DEFAULT_UPPER + 9,
    [20] = IPRIO_DEFAULT_UPPER + 10,
    [40] = IPRIO_DEFAULT_UPPER + 11,

    [11] = IPRIO_DEFAULT_M,
    [3]  = IPRIO_DEFAULT_M + 1,
    [7]  = IPRIO_DEFAULT_M + 2,

    [9]  = IPRIO_DEFAULT_S,
    [1]  = IPRIO_DEFAULT_S + 1,
    [5]  = IPRIO_DEFAULT_S + 2,

    [12] = IPRIO_DEFAULT_SGEXT,

    [10] = IPRIO_DEFAULT_VS,
    [2]  = IPRIO_DEFAULT_VS + 1,
    [6]  = IPRIO_DEFAULT_VS + 2,

    [39] = IPRIO_DEFAULT_LOWER,
    [19] = IPRIO_DEFAULT_LOWER + 1,
    [38] = IPRIO_DEFAULT_LOWER + 2,
    [37] = IPRIO_DEFAULT_LOWER + 3,
    [18] = IPRIO_DEFAULT_LOWER + 4,
    [36] = IPRIO_DEFAULT_LOWER + 5,

    [35] = IPRIO_DEFAULT_LOWER + 6,
    [17] = IPRIO_DEFAULT_LOWER + 7,
    [34] = IPRIO_DEFAULT_LOWER + 8,
    [33] = IPRIO_DEFAULT_LOWER + 9,
    [16] = IPRIO_DEFAULT_LOWER + 10,
    [32] = IPRIO_DEFAULT_LOWER + 11,
};

uint8_t riscv_cpu_default_priority(int irq)
{
    if (irq < 0 || irq > 63) {
        return IPRIO_MMAXIPRIO;
    }

    return default_iprio[irq] ? default_iprio[irq] : IPRIO_MMAXIPRIO;
};

static int riscv_cpu_pending_to_irq(CPURISCVState *env,
                                    int extirq, unsigned int extirq_def_prio,
                                    uint64_t pending, uint8_t *iprio)
{
    int irq, best_irq = RISCV_EXCP_NONE;
    unsigned int prio, best_prio = UINT_MAX;

    if (!pending) {
        return RISCV_EXCP_NONE;
    }

    irq = ctz64(pending);
    if (!((extirq == IRQ_M_EXT) ? riscv_cpu_cfg(env)->ext_smaia :
                                  riscv_cpu_cfg(env)->ext_ssaia)) {
        return irq;
    }

    pending = pending >> irq;
    while (pending) {
        prio = iprio[irq];
        if (!prio) {
            if (irq == extirq) {
                prio = extirq_def_prio;
            } else {
                prio = (riscv_cpu_default_priority(irq) < extirq_def_prio) ?
                       1 : IPRIO_MMAXIPRIO;
            }
        }
        if ((pending & 0x1) && (prio <= best_prio)) {
            best_irq = irq;
            best_prio = prio;
        }
        irq++;
        pending = pending >> 1;
    }

    return best_irq;
}

/*
 * Doesn't report interrupts inserted using mvip from M-mode firmware or
 * using hvip bits 13:63 from HS-mode. Those are returned in
 * riscv_cpu_sirq_pending() and riscv_cpu_vsirq_pending().
 */
uint64_t riscv_cpu_all_pending(CPURISCVState *env)
{
    uint32_t gein = get_field(env->hstatus, HSTATUS_VGEIN);
    uint64_t vsgein = (env->hgeip & (1ULL << gein)) ? MIP_VSEIP : 0;
    uint64_t vstip = (env->vstime_irq) ? MIP_VSTIP : 0;

    return (env->mip | vsgein | vstip) & env->mie;
}

int riscv_cpu_mirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & ~env->mideleg &
                    ~(MIP_SGEIP | MIP_VSSIP | MIP_VSTIP | MIP_VSEIP);

    return riscv_cpu_pending_to_irq(env, IRQ_M_EXT, IPRIO_DEFAULT_M,
                                    irqs, env->miprio);
}

int riscv_cpu_sirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg & ~env->hideleg;
    uint64_t irqs_f = env->mvip & env->mvien & ~env->mideleg & env->sie;

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    irqs | irqs_f, env->siprio);
}

int riscv_cpu_vsirq_pending(CPURISCVState *env)
{
    uint64_t irqs = riscv_cpu_all_pending(env) & env->mideleg & env->hideleg;
    uint64_t irqs_f_vs = env->hvip & env->hvien & ~env->hideleg & env->vsie;
    uint64_t vsbits;

    /* Bring VS-level bits to correct position */
    vsbits = irqs & VS_MODE_INTERRUPTS;
    irqs &= ~VS_MODE_INTERRUPTS;
    irqs |= vsbits >> 1;

    return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                    (irqs | irqs_f_vs), env->hviprio);
}

static int riscv_cpu_local_irq_pending(CPURISCVState *env)
{
    uint64_t irqs, pending, mie, hsie, vsie, irqs_f, irqs_f_vs;
    uint64_t vsbits, irq_delegated;
    int virq;

    /* Priority: RNMI > Other interrupt. */
    if (riscv_cpu_cfg(env)->ext_smrnmi) {
        /* If mnstatus.NMIE == 0, all interrupts are disabled. */
        if (!get_field(env->mnstatus, MNSTATUS_NMIE)) {
            return RISCV_EXCP_NONE;
        }

        if (env->rnmip) {
            return ctz64(env->rnmip); /* since non-zero */
        }
    }

    /* Determine interrupt enable state of all privilege modes */
    if (env->virt_enabled) {
        mie = 1;
        hsie = 1;
        vsie = (env->priv < PRV_S) ||
               (env->priv == PRV_S && get_field(env->mstatus, MSTATUS_SIE));
    } else {
        mie = (env->priv < PRV_M) ||
              (env->priv == PRV_M && get_field(env->mstatus, MSTATUS_MIE));
        hsie = (env->priv < PRV_S) ||
               (env->priv == PRV_S && get_field(env->mstatus, MSTATUS_SIE));
        vsie = 0;
    }

    /* Determine all pending interrupts */
    pending = riscv_cpu_all_pending(env);

    /* Check M-mode interrupts */
    irqs = pending & ~env->mideleg & -mie;
    if (irqs) {
        return riscv_cpu_pending_to_irq(env, IRQ_M_EXT, IPRIO_DEFAULT_M,
                                        irqs, env->miprio);
    }

    /* Check for virtual S-mode interrupts. */
    irqs_f = env->mvip & (env->mvien & ~env->mideleg) & env->sie;

    /* Check HS-mode interrupts */
    irqs =  ((pending & env->mideleg & ~env->hideleg) | irqs_f) & -hsie;
    if (irqs) {
        return riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                        irqs, env->siprio);
    }

    /* Check for virtual VS-mode interrupts. */
    irqs_f_vs = env->hvip & env->hvien & ~env->hideleg & env->vsie;

    /* Check VS-mode interrupts */
    irq_delegated = pending & env->mideleg & env->hideleg;

    /* Bring VS-level bits to correct position */
    vsbits = irq_delegated & VS_MODE_INTERRUPTS;
    irq_delegated &= ~VS_MODE_INTERRUPTS;
    irq_delegated |= vsbits >> 1;

    irqs = (irq_delegated | irqs_f_vs) & -vsie;
    if (irqs) {
        virq = riscv_cpu_pending_to_irq(env, IRQ_S_EXT, IPRIO_DEFAULT_S,
                                        irqs, env->hviprio);
        if (virq <= 0 || (virq > 12 && virq <= 63)) {
            return virq;
        } else {
            return virq + 1;
        }
    }

    /* Indicate no pending interrupt */
    return RISCV_EXCP_NONE;
}

bool riscv_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    uint32_t mask = CPU_INTERRUPT_HARD | CPU_INTERRUPT_RNMI;

    if (interrupt_request & mask) {
        RISCVCPU *cpu = RISCV_CPU(cs);
        CPURISCVState *env = &cpu->env;
        int interruptno = riscv_cpu_local_irq_pending(env);
        if (interruptno >= 0) {
            cs->exception_index = RISCV_EXCP_INT_FLAG | interruptno;
            riscv_cpu_do_interrupt(cs);
            return true;
        }
    }
    return false;
}

/* Return true is floating point support is currently enabled */
bool riscv_cpu_fp_enabled(CPURISCVState *env)
{
    if (env->mstatus & MSTATUS_FS) {
        if (env->virt_enabled && !(env->mstatus_hs & MSTATUS_FS)) {
            return false;
        }
        return true;
    }

    return false;
}

/* Return true is vector support is currently enabled */
bool riscv_cpu_vector_enabled(CPURISCVState *env)
{
    if (env->mstatus & MSTATUS_VS) {
        if (env->virt_enabled && !(env->mstatus_hs & MSTATUS_VS)) {
            return false;
        }
        return true;
    }

    return false;
}

void riscv_cpu_swap_hypervisor_regs(CPURISCVState *env, bool hs_mode_trap)
{
    uint64_t mstatus_mask = MSTATUS_MXR | MSTATUS_SUM |
                            MSTATUS_SPP | MSTATUS_SPIE | MSTATUS_SIE |
                            MSTATUS64_UXL | MSTATUS_VS;

    if (riscv_has_ext(env, RVF)) {
        mstatus_mask |= MSTATUS_FS;
    }
    bool current_virt = env->virt_enabled;
#if defined(TARGET_CHERI_RISCV_STD)
    mstatus_mask |= MSTATUS64_UCRG;
#endif

    /*
     * If zicfilp extension available and henvcfg.LPE = 1,
     * then apply SPELP mask on mstatus
     */
    if (env_archcpu(env)->cfg.ext_zicfilp &&
        get_field(env->henvcfg, HENVCFG_LPE)) {
        mstatus_mask |= SSTATUS_SPELP;
    }
    g_assert(riscv_has_ext(env, RVH));

    if (riscv_env_smode_dbltrp_enabled(env, current_virt)) {
        mstatus_mask |= MSTATUS_SDT;
    }

    if (current_virt) {
        /* Current V=1 and we are about to change to V=0 */
        env->vsstatus = env->mstatus & mstatus_mask;
        env->mstatus &= ~mstatus_mask;
        env->mstatus |= env->mstatus_hs;
        riscv_log_instr_csr_changed(env, CSR_VSSTATUS);
        /* mstatus may be modified again by do_interrupt */

        COPY_SPECIAL_REG(env, vstvec, vstvecc, stvec, stvecc);
        COPY_SPECIAL_REG(env, stvec, stvecc, stvec_hs, stcc_hs);
        riscv_log_instr_csr_changed(env, CSR_VSTVEC);
        riscv_log_instr_csr_changed(env, CSR_STVEC);

        COPY_SPECIAL_REG(env, vsscratch, vsscratchc, sscratch, sscratchc);
        COPY_SPECIAL_REG(env, sscratch, sscratchc, sscratch_hs, sscratchc_hs);

        riscv_log_instr_csr_changed(env, CSR_VSSCRATCH);
        riscv_log_instr_csr_changed(env, CSR_SSCRATCH);

        COPY_SPECIAL_REG(env, vsepc, vsepcc, sepc, sepcc);
        COPY_SPECIAL_REG(env, sepc, sepcc, sepc_hs, sepcc_hs);
        riscv_log_instr_csr_changed(env, CSR_VSEPC);
        riscv_log_instr_csr_changed(env, CSR_SEPC);

        env->vscause = env->scause;
        env->scause = env->scause_hs;
        riscv_log_instr_csr_changed(env, CSR_VSCAUSE);
        if (!hs_mode_trap) {
            /* scause is modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_SCAUSE);
        }

        env->vstval = env->stval;
        env->stval = env->stval_hs;
        riscv_log_instr_csr_changed(env, CSR_VSTVAL);
        if (!hs_mode_trap) {
            /* stval is modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_STVAL);
        }

#ifdef TARGET_CHERI_RISCV_STD_093
        env->vstval2 = env->stval2;
        env->stval2 = env->stval2_hs;
        if (!hs_mode_trap) {
            /* stval2 will be modified again when trapping to HS-mode */
            riscv_log_instr_csr_changed(env, CSR_STVAL2);
        }
#endif

        env->vsatp = env->satp;
        env->satp = env->satp_hs;
        riscv_log_instr_csr_changed(env, CSR_VSATP);
        riscv_log_instr_csr_changed(env, CSR_SATP);

#ifdef TARGET_CHERI
        env->vstidc = env->stidc;
        env->stidc = env->stidc_hs;
        riscv_log_instr_csr_changed(env, CSR_VSTIDC);
        riscv_log_instr_csr_changed(env, CSR_STIDC);
#else
        env->vstid = env->stid;
        env->stid = env->stid_hs;
        riscv_log_instr_csr_changed(env, CSR_VSTID);
        riscv_log_instr_csr_changed(env, CSR_STID);
#endif
    } else {
        /* Current V=0 and we are about to change to V=1 */
        /*
         * TODO(am2419): Not sure whether we should log assignments to
         * *_hs register variants.
         */
        env->mstatus_hs = env->mstatus & mstatus_mask;
        env->mstatus &= ~mstatus_mask;
        env->mstatus |= env->vsstatus;

        COPY_SPECIAL_REG(env, stvec_hs, stcc_hs, stvec, stvecc);
        COPY_SPECIAL_REG(env, stvec, stvecc, vstvec, vstvecc);
        riscv_log_instr_csr_changed(env, CSR_STVEC);

        COPY_SPECIAL_REG(env, sscratch_hs, sscratchc_hs, sscratch, sscratchc);
        COPY_SPECIAL_REG(env, sscratch, sscratchc, vsscratch, vsscratchc);

        riscv_log_instr_csr_changed(env, CSR_SSCRATCH);

        COPY_SPECIAL_REG(env, sepc_hs, sepcc_hs, sepc, sepcc);
        COPY_SPECIAL_REG(env, sepc, sepcc, vsepc, vsepcc);
        riscv_log_instr_csr_changed(env, CSR_SEPC);

        env->scause_hs = env->scause;
        env->scause = env->vscause;
        riscv_log_instr_csr_changed(env, CSR_SCAUSE);

        env->stval_hs = env->stval;
        env->stval = env->vstval;
        riscv_log_instr_csr_changed(env, CSR_STVAL);

#ifdef TARGET_CHERI_RISCV_STD_093
        env->stval2_hs = env->stval2;
        env->stval2 = env->vstval2;
        riscv_log_instr_csr_changed(env, CSR_STVAL2);
#endif

        env->satp_hs = env->satp;
        env->satp = env->vsatp;
        riscv_log_instr_csr_changed(env, CSR_SATP);
#ifdef TARGET_CHERI
        env->stidc_hs = env->stidc;
        env->stidc = env->vstidc;
        riscv_log_instr_csr_changed(env, CSR_VSTIDC);
        riscv_log_instr_csr_changed(env, CSR_STIDC);
#else
        env->stid_hs = env->stid;
        env->stid = env->vstid;
        riscv_log_instr_csr_changed(env, CSR_VSTID);
        riscv_log_instr_csr_changed(env, CSR_STID);
#endif
    }
}

target_ulong riscv_cpu_get_geilen(CPURISCVState *env)
{
    if (!riscv_has_ext(env, RVH)) {
        return 0;
    }

    return env->geilen;
}

void riscv_cpu_set_geilen(CPURISCVState *env, target_ulong geilen)
{
    if (!riscv_has_ext(env, RVH)) {
        return;
    }

    if (geilen > (TARGET_LONG_BITS - 1)) {
        return;
    }

    env->geilen = geilen;
}

void riscv_cpu_set_rnmi(RISCVCPU *cpu, uint32_t irq, bool level)
{
    CPURISCVState *env = &cpu->env;
    CPUState *cs = CPU(cpu);
    bool release_lock = false;

    if (!bql_locked()) {
        release_lock = true;
        bql_lock();
    }

    if (level) {
        env->rnmip |= 1 << irq;
        cpu_interrupt(cs, CPU_INTERRUPT_RNMI);
    } else {
        env->rnmip &= ~(1 << irq);
        cpu_reset_interrupt(cs, CPU_INTERRUPT_RNMI);
    }

    if (release_lock) {
        bql_unlock();
    }
}

int riscv_cpu_claim_interrupts(RISCVCPU *cpu, uint64_t interrupts)
{
    CPURISCVState *env = &cpu->env;
    if (env->miclaim & interrupts) {
        return -1;
    } else {
        env->miclaim |= interrupts;
        return 0;
    }
}

void riscv_cpu_interrupt(CPURISCVState *env)
{
    uint64_t gein, vsgein = 0, vstip = 0, irqf = 0;
    CPUState *cs = env_cpu(env);

    BQL_LOCK_GUARD();

    if (env->virt_enabled) {
        gein = get_field(env->hstatus, HSTATUS_VGEIN);
        vsgein = (env->hgeip & (1ULL << gein)) ? MIP_VSEIP : 0;
        irqf = env->hvien & env->hvip & env->vsie;
    } else {
        irqf = env->mvien & env->mvip & env->sie;
    }

    vstip = env->vstime_irq ? MIP_VSTIP : 0;

    if (env->mip | vsgein | vstip | irqf) {
        cpu_interrupt(cs, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
    }
}

uint64_t riscv_cpu_update_mip(CPURISCVState *env, uint64_t mask, uint64_t value)
{
    uint64_t old = env->mip;

    /* No need to update mip for VSTIP */
    mask = ((mask == MIP_VSTIP) && env->vstime_irq) ? 0 : mask;

    BQL_LOCK_GUARD();

    env->mip = (env->mip & ~mask) | (value & mask);

    riscv_cpu_interrupt(env);

    return old;
}

void riscv_cpu_set_rdtime_fn(CPURISCVState *env, uint64_t (*fn)(void *),
                             void *arg)
{
    env->rdtime_fn = fn;
    env->rdtime_fn_arg = arg;
}

void riscv_cpu_set_aia_ireg_rmw_fn(CPURISCVState *env, uint32_t priv,
                                   int (*rmw_fn)(void *arg,
                                                 target_ulong reg,
                                                 target_ulong *val,
                                                 target_ulong new_val,
                                                 target_ulong write_mask),
                                   void *rmw_fn_arg)
{
    if (priv <= PRV_M) {
        env->aia_ireg_rmw_fn[priv] = rmw_fn;
        env->aia_ireg_rmw_fn_arg[priv] = rmw_fn_arg;
    }
}

static void riscv_ctr_freeze(CPURISCVState *env, uint64_t freeze_mask,
                             bool virt)
{
    uint64_t ctl = virt ? env->vsctrctl : env->mctrctl;

    assert((freeze_mask & (~(XCTRCTL_BPFRZ | XCTRCTL_LCOFIFRZ))) == 0);

    if (ctl & freeze_mask) {
        env->sctrstatus |= SCTRSTATUS_FROZEN;
    }
}

void riscv_ctr_clear(CPURISCVState *env)
{
    memset(env->ctr_src, 0x0, sizeof(env->ctr_src));
    memset(env->ctr_dst, 0x0, sizeof(env->ctr_dst));
    memset(env->ctr_data, 0x0, sizeof(env->ctr_data));
}

static uint64_t riscv_ctr_priv_to_mask(target_ulong priv, bool virt)
{
    switch (priv) {
    case PRV_M:
        return MCTRCTL_M;
    case PRV_S:
        if (virt) {
            return XCTRCTL_S;
        }
        return XCTRCTL_S;
    case PRV_U:
        if (virt) {
            return XCTRCTL_U;
        }
        return XCTRCTL_U;
    }

    g_assert_not_reached();
}

static uint64_t riscv_ctr_get_control(CPURISCVState *env, target_long priv,
                                      bool virt)
{
    switch (priv) {
    case PRV_M:
        return env->mctrctl;
    case PRV_S:
    case PRV_U:
        if (virt) {
            return env->vsctrctl;
        }
        return env->mctrctl;
    }

    g_assert_not_reached();
}

/*
 * This function assumes that src privilege and target privilege are not same
 * and src privilege is less than target privilege. This includes the virtual
 * state as well.
 */
static bool riscv_ctr_check_xte(CPURISCVState *env, target_long src_prv,
                                bool src_virt)
{
    target_long tgt_prv = env->priv;
    bool res = true;

    /*
     * VS and U mode are same in terms of xTE bits required to record an
     * external trap. See 6.1.2. External Traps, table 8 External Trap Enable
     * Requirements. This changes VS to U to simplify the logic a bit.
     */
    if (src_virt && src_prv == PRV_S) {
        src_prv = PRV_U;
    } else if (env->virt_enabled && tgt_prv == PRV_S) {
        tgt_prv = PRV_U;
    }

    /* VU mode is an outlier here. */
    if (src_virt && src_prv == PRV_U) {
        res &= !!(env->vsctrctl & XCTRCTL_STE);
    }

    switch (src_prv) {
    case PRV_U:
        if (tgt_prv == PRV_U) {
            break;
        }
        res &= !!(env->mctrctl & XCTRCTL_STE);
        /* fall-through */
    case PRV_S:
        if (tgt_prv == PRV_S) {
            break;
        }
        res &= !!(env->mctrctl & MCTRCTL_MTE);
        /* fall-through */
    case PRV_M:
        break;
    }

    return res;
}

/*
 * Special cases for traps and trap returns:
 *
 * 1- Traps, and trap returns, between enabled modes are recorded as normal.
 * 2- Traps from an inhibited mode to an enabled mode, and trap returns from an
 * enabled mode back to an inhibited mode, are partially recorded.  In such
 * cases, the PC from the inhibited mode (source PC for traps, and target PC
 * for trap returns) is 0.
 *
 * 3- Trap returns from an inhibited mode to an enabled mode are not recorded.
 * Traps from an enabled mode to an inhibited mode, known as external traps,
 * receive special handling.
 * By default external traps are not recorded, but a handshake mechanism exists
 * to allow partial recording.  Software running in the target mode of the trap
 * can opt-in to allowing CTR to record traps into that mode even when the mode
 * is inhibited.  The MTE, STE, and VSTE bits allow M-mode, S-mode, and VS-mode,
 * respectively, to opt-in. When an External Trap occurs, and xTE=1, such that
 * x is the target privilege mode of the trap, will CTR record the trap. In such
 * cases, the target PC is 0.
 */
/*
 * CTR arrays are implemented as circular buffers and new entry is stored at
 * sctrstatus.WRPTR, but they are presented to software as moving circular
 * buffers. Which means, software get's the illusion that whenever a new entry
 * is added the whole buffer is moved by one place and the new entry is added at
 * the start keeping new entry at idx 0 and older ones follow.
 *
 * Depth = 16.
 *
 * buffer [0] [1] [2] [3] [4] [5] [6] [7] [8] [9] [A] [B] [C] [D] [E] [F]
 * WRPTR                                   W
 * entry   7   6   5   4   3   2   1   0   F   E   D   C   B   A   9   8
 *
 * When a new entry is added:
 * buffer [0] [1] [2] [3] [4] [5] [6] [7] [8] [9] [A] [B] [C] [D] [E] [F]
 * WRPTR                                       W
 * entry   8   7   6   5   4   3   2   1   0   F   E   D   C   B   A   9
 *
 * entry here denotes the logical entry number that software can access
 * using ctrsource, ctrtarget and ctrdata registers. So xiselect 0x200
 * will return entry 0 i-e buffer[8] and 0x201 will return entry 1 i-e
 * buffer[7]. Here is how we convert entry to buffer idx.
 *
 *    entry = isel - CTR_ENTRIES_FIRST;
 *    idx = (sctrstatus.WRPTR - entry - 1) & (depth - 1);
 */
void riscv_ctr_add_entry(CPURISCVState *env, target_long src, target_long dst,
    enum CTRType type, target_ulong src_priv, bool src_virt)
{
    bool tgt_virt = env->virt_enabled;
    uint64_t src_mask = riscv_ctr_priv_to_mask(src_priv, src_virt);
    uint64_t tgt_mask = riscv_ctr_priv_to_mask(env->priv, tgt_virt);
    uint64_t src_ctrl = riscv_ctr_get_control(env, src_priv, src_virt);
    uint64_t tgt_ctrl = riscv_ctr_get_control(env, env->priv, tgt_virt);
    uint64_t depth, head;
    bool ext_trap = false;

    /*
     * Return immediately if both target and src recording is disabled or if
     * CTR is in frozen state.
     */
    if ((!(src_ctrl & src_mask) && !(tgt_ctrl & tgt_mask)) ||
        env->sctrstatus & SCTRSTATUS_FROZEN) {
        return;
    }

    /*
     * With RAS Emul enabled, only allow Indirect, direct calls, Function
     * returns and Co-routine swap types.
     */
    if (tgt_ctrl & XCTRCTL_RASEMU &&
        type != CTRDATA_TYPE_INDIRECT_CALL &&
        type != CTRDATA_TYPE_DIRECT_CALL &&
        type != CTRDATA_TYPE_RETURN &&
        type != CTRDATA_TYPE_CO_ROUTINE_SWAP) {
        return;
    }

    if (type == CTRDATA_TYPE_EXCEPTION || type == CTRDATA_TYPE_INTERRUPT) {
        /* Case 2 for traps. */
        if (!(src_ctrl & src_mask)) {
            src = 0;
        } else if (!(tgt_ctrl & tgt_mask)) {
            /* Check if target priv-mode has allowed external trap recording. */
            if (!riscv_ctr_check_xte(env, src_priv, src_virt)) {
                return;
            }

            ext_trap = true;
            dst = 0;
        }
    } else if (type == CTRDATA_TYPE_EXCEP_INT_RET) {
        /*
         * Case 3 for trap returns.  Trap returns from inhibited mode are not
         * recorded.
         */
        if (!(src_ctrl & src_mask)) {
            return;
        }

        /* Case 2 for trap returns. */
        if (!(tgt_ctrl & tgt_mask)) {
            dst = 0;
        }
    }

    /* Ignore filters in case of RASEMU mode or External trap. */
    if (!(tgt_ctrl & XCTRCTL_RASEMU) && !ext_trap) {
        /*
         * Check if the specific type is inhibited. Not taken branch filter is
         * an enable bit and needs to be checked separatly.
         */
        bool check = tgt_ctrl & BIT_ULL(type + XCTRCTL_INH_START);
        if ((type == CTRDATA_TYPE_NONTAKEN_BRANCH && !check) ||
            (type != CTRDATA_TYPE_NONTAKEN_BRANCH && check)) {
            return;
        }
    }

    head = get_field(env->sctrstatus, SCTRSTATUS_WRPTR_MASK);

    depth = 16 << get_field(env->sctrdepth, SCTRDEPTH_MASK);
    if (tgt_ctrl & XCTRCTL_RASEMU && type == CTRDATA_TYPE_RETURN) {
        head = (head - 1) & (depth - 1);

        env->ctr_src[head] &= ~CTRSOURCE_VALID;
        env->sctrstatus =
            set_field(env->sctrstatus, SCTRSTATUS_WRPTR_MASK, head);
        return;
    }

    /* In case of Co-routine SWAP we overwrite latest entry. */
    if (tgt_ctrl & XCTRCTL_RASEMU && type == CTRDATA_TYPE_CO_ROUTINE_SWAP) {
        head = (head - 1) & (depth - 1);
    }

    env->ctr_src[head] = src | CTRSOURCE_VALID;
    env->ctr_dst[head] = dst & ~CTRTARGET_MISP;
    env->ctr_data[head] = set_field(0, CTRDATA_TYPE_MASK, type);

    head = (head + 1) & (depth - 1);

    env->sctrstatus = set_field(env->sctrstatus, SCTRSTATUS_WRPTR_MASK, head);
}

void riscv_cpu_set_mode(CPURISCVState *env, target_ulong newpriv, bool virt_en)
{
    g_assert(newpriv <= PRV_M && newpriv != PRV_RESERVED);

    if (newpriv != env->priv || env->virt_enabled != virt_en) {
        if (icount_enabled()) {
            riscv_itrigger_update_priv(env);
        }

        riscv_pmu_update_fixed_ctrs(env, newpriv, virt_en);
    }

    /* tlb_flush is unnecessary as mode is contained in mmu_idx */
    env->priv = newpriv;
    env->xl = cpu_recompute_xl(env);

    /*
     * Clear the load reservation - otherwise a reservation placed in one
     * context/process can be used by another, resulting in an SC succeeding
     * incorrectly. Version 2.2 of the ISA specification explicitly requires
     * this behaviour, while later revisions say that the kernel "should" use
     * an SC instruction to force the yielding of a load reservation on a
     * preemptive context switch. As a result, do both.
     */
    env->load_res = -1;

    if (riscv_has_ext(env, RVH)) {
        /* Flush the TLB on all virt mode changes. */
        if (env->virt_enabled != virt_en) {
            tlb_flush(env_cpu(env));
        }

        env->virt_enabled = virt_en;
        if (virt_en) {
            /*
             * The guest external interrupts from an interrupt controller are
             * delivered only when the Guest/VM is running (i.e. V=1). This
             * means any guest external interrupt which is triggered while the
             * Guest/VM is not running (i.e. V=0) will be missed on QEMU
             * resulting in guest with sluggish response to serial console
             * input and other I/O events.
             *
             * To solve this, we check and inject interrupt after setting V=1.
             */
            riscv_cpu_update_mip(env, 0, 0);
        }
    }

#ifdef CONFIG_TCG_LOG_INSTR
    qemu_log_instr_cpu_mode_t mode;

    switch (newpriv) {
    case PRV_M:
        mode = RISCV_LOG_INSTR_CPU_M;
        break;
    case PRV_S:
        mode = RISCV_LOG_INSTR_CPU_S;
        break;
    default:
        mode = RISCV_LOG_INSTR_CPU_U;
    }
    qemu_log_instr_mode_switch(env, mode, cpu_get_recent_pc(env));
#endif
}

#ifdef CONFIG_RVFI_DII
extern bool rvfi_debug_output;
#endif

#ifndef RISCV_PTE_TRAPPY
/*
 * The PTW logic below supports trapping on any subset of PTE_A, PTE_D, PTE_CD
 * being clear during an access that would have them be set.  The RISC-V spec
 * says that PTE_A and PTE_D always go together, and it's probably most sensible
 * that PTE_CD implies PTE_A and PTE_D.  So, sensible values for this constant
 * are 0, (PTE_A | PTE_D), or (PTE_A | PTE_D | PTE_CD).
 */
#define RISCV_PTE_TRAPPY 0
#endif

/*
 * get_physical_address_pmp - check PMP permission for this physical address
 *
 * Match the PMP region and check permission for this physical address and it's
 * TLB page. Returns 0 if the permission checking was successful
 *
 * @env: CPURISCVState
 * @prot: The returned protection attributes
 * @addr: The physical address to be checked permission
 * @access_type: The type of MMU access
 * @mode: Indicates current privilege level.
 */
static int get_physical_address_pmp(CPURISCVState *env, int *prot, hwaddr addr,
                                    int size, MMUAccessType access_type,
                                    int mode)
{
    pmp_priv_t pmp_priv;
    bool pmp_has_privs;

    if (!riscv_cpu_cfg(env)->pmp) {
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    }

    pmp_has_privs = pmp_hart_has_privs(env, addr, size,
                                       access_type_to_pmp_priv(access_type),
                                       &pmp_priv, mode);
    if (!pmp_has_privs) {
        *prot = 0;
        return TRANSLATE_PMP_FAIL;
    }

    *prot = pmp_priv_to_page_prot(pmp_priv);

    return TRANSLATE_SUCCESS;
}

static void pte_print(target_ulong pte, int level)
{
    qemu_log_mask(
        CPU_LOG_MMU, "PTE - " TARGET_FMT_lx " %s%s%s%s%s%s%s%s%s%s %d\n", pte,
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        pte & PTE_CRG ? "CRG" : "", pte & PTE_CW ? "CW" : "",
#else
        "", "",
#endif
        pte & PTE_R ? "R" : "", pte & PTE_W ? "W" : "", pte & PTE_X ? "X" : "",
        pte & PTE_A ? "A" : "", pte & PTE_U ? "U" : "", pte & PTE_D ? "D" : "",
        pte & PTE_A ? "A" : "", pte & PTE_V ? "V" : "", level);
}

/* Returns 'true' if a svukte address check is needed */
static bool do_svukte_check(CPURISCVState *env, bool first_stage,
                             int mode, bool virt)
{
    /* Svukte extension depends on Sv39. */
    if (!(env_archcpu(env)->cfg.ext_svukte ||
        !first_stage ||
        VM_1_10_SV39 != get_field(env->satp, SATP64_MODE))) {
        return false;
    }

    /*
     * Check hstatus.HUKTE if the effective mode is switched to VU-mode by
     * executing HLV/HLVX/HSV in U-mode.
     * For other cases, check senvcfg.UKTE.
     */
    if (env->priv == PRV_U && !env->virt_enabled && virt) {
        if (!get_field(env->hstatus, HSTATUS_HUKTE)) {
            return false;
        }
    } else if (!get_field(env->senvcfg, SENVCFG_UKTE)) {
        return false;
    }

    /*
     * Svukte extension is qualified only in U or VU-mode.
     *
     * Effective mode can be switched to U or VU-mode by:
     *   - M-mode + mstatus.MPRV=1 + mstatus.MPP=U-mode.
     *   - Execute HLV/HLVX/HSV from HS-mode + hstatus.SPVP=0.
     *   - U-mode.
     *   - VU-mode.
     *   - Execute HLV/HLVX/HSV from U-mode + hstatus.HU=1.
     */
    if (mode != PRV_U) {
        return false;
    }

    return true;
}

static bool check_svukte_addr(CPURISCVState *env, vaddr addr)
{
    /* svukte extension excludes RV32 */
    uint32_t sxlen = 32 * riscv_cpu_sxl(env);
    uint64_t high_bit = addr & (1UL << (sxlen - 1));
    return !high_bit;
}

/*
 * get_physical_address - get the physical address for this virtual address
 *
 * Do a page table walk to obtain the physical address corresponding to a
 * virtual address. Returns 0 if the translation was successful
 *
 * Adapted from Spike's mmu_t::translate and mmu_t::walk
 *
 * @env: CPURISCVState
 * @physical: This will be set to the calculated physical address
 * @prot: The returned protection attributes
 * @addr: The virtual address or guest physical address to be translated
 * @fault_pte_addr: If not NULL, this will be set to fault pte address
 *                  when a error occurs on pte address translation.
 *                  This will already be shifted to match htval.
 * @access_type: The type of MMU access
 * @mmu_idx: Indicates current privilege level
 * @first_stage: Are we in first stage translation?
 *               Second stage is used for hypervisor guest translation
 * @two_stage: Are we going to perform two stage translation
 * @is_debug: Is this access from a debugger or the monitor?
 */
static int get_physical_address(CPURISCVState *env, hwaddr *physical,
                                int *ret_prot, vaddr addr,
                                target_ulong *fault_pte_addr,
                                int access_type, int mmu_idx,
                                bool first_stage, bool two_stage,
                                bool is_debug, bool is_probe)
{
    /*
     * NOTE: the env->pc value visible here will not be
     * correct, but the value visible to the exception handler
     * (riscv_cpu_do_interrupt) is correct
     */
    MemTxResult res;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    int mode = mmuidx_priv(mmu_idx);
    bool virt = mmuidx_2stage(mmu_idx);
    bool use_background = false;
    hwaddr ppn;

    int napot_bits = 0;
    target_ulong napot_mask;
    bool is_sstack_idx = ((mmu_idx & MMU_IDX_SS_WRITE) == MMU_IDX_SS_WRITE);
    bool sstack_page = false;

    if (do_svukte_check(env, first_stage, mode, virt) &&
        !check_svukte_addr(env, addr)) {
        return TRANSLATE_FAIL;
    }

    /*
     * Check if we should use the background registers for the two
     * stage translation. We don't need to check if we actually need
     * two stage translation as that happened before this function
     * was called. Background registers will be used if the guest has
     * forced a two stage translation to be on (in HS or M mode).
     */
    if (!env->virt_enabled && two_stage) {
        use_background = true;
    }

    if (mode == PRV_M || !riscv_cpu_cfg(env)->mmu) {
        *physical = addr;
        *ret_prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    }

    *ret_prot = 0;

    hwaddr base;
    int levels, ptidxbits, ptesize, vm, widened;

    if (first_stage == true) {
        if (use_background) {
            if (riscv_cpu_mxl(env) == MXL_RV32) {
                base = (hwaddr)get_field(env->vsatp, SATP32_PPN) << PGSHIFT;
                vm = get_field(env->vsatp, SATP32_MODE);
            } else {
                base = (hwaddr)get_field(env->vsatp, SATP64_PPN) << PGSHIFT;
                vm = get_field(env->vsatp, SATP64_MODE);
            }
        } else {
            if (riscv_cpu_mxl(env) == MXL_RV32) {
                base = (hwaddr)get_field(env->satp, SATP32_PPN) << PGSHIFT;
                vm = get_field(env->satp, SATP32_MODE);
            } else {
                base = (hwaddr)get_field(env->satp, SATP64_PPN) << PGSHIFT;
                vm = get_field(env->satp, SATP64_MODE);
            }
        }
        widened = 0;
    } else {
        if (riscv_cpu_mxl(env) == MXL_RV32) {
            base = (hwaddr)get_field(env->hgatp, SATP32_PPN) << PGSHIFT;
            vm = get_field(env->hgatp, SATP32_MODE);
        } else {
            base = (hwaddr)get_field(env->hgatp, SATP64_PPN) << PGSHIFT;
            vm = get_field(env->hgatp, SATP64_MODE);
        }
        widened = 2;
    }

    switch (vm) {
    case VM_1_10_SV32:
      levels = 2; ptidxbits = 10; ptesize = 4; break;
    case VM_1_10_SV39:
      levels = 3; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_SV48:
      levels = 4; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_SV57:
      levels = 5; ptidxbits = 9; ptesize = 8; break;
    case VM_1_10_MBARE:
        *physical = addr;
        *ret_prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TRANSLATE_SUCCESS;
    default:
      g_assert_not_reached();
    }

    CPUState *cs = env_cpu(env);
    int va_bits = PGSHIFT + levels * ptidxbits + widened;
    int sxlen = 16 << riscv_cpu_sxl(env);
    int sxlen_bytes = sxlen / 8;

    if (first_stage == true) {
        target_ulong mask, masked_msbs;

        if (sxlen > (va_bits - 1)) {
            mask = (1L << (sxlen - (va_bits - 1))) - 1;
        } else {
            mask = 0;
        }
        masked_msbs = (addr >> (va_bits - 1)) & mask;

        if (masked_msbs != 0 && masked_msbs != mask) {
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: top bits not a sign extension\n",
                          __func__);
            return TRANSLATE_FAIL;
        }
    } else {
        if (vm != VM_1_10_SV32 && addr >> va_bits != 0) {
            return TRANSLATE_FAIL;
        }
    }

    bool pbmte = env->menvcfg & MENVCFG_PBMTE;
    bool svade = riscv_cpu_cfg(env)->ext_svade;
    bool svadu = riscv_cpu_cfg(env)->ext_svadu;
    bool adue = svadu ? env->menvcfg & MENVCFG_ADUE : !svade;
    bool svrsw60t59b = riscv_cpu_cfg(env)->ext_svrsw60t59b;

    if (first_stage && two_stage && env->virt_enabled) {
        pbmte = pbmte && (env->henvcfg & HENVCFG_PBMTE);
        adue = adue && (env->henvcfg & HENVCFG_ADUE);
    }

    int ptshift = (levels - 1) * ptidxbits;
    target_ulong pte;
    hwaddr pte_addr;
    int i;

 restart:
    for (i = 0; i < levels; i++, ptshift -= ptidxbits) {
        target_ulong idx;
        if (i == 0) {
            idx = (addr >> (PGSHIFT + ptshift)) &
                           ((1 << (ptidxbits + widened)) - 1);
        } else {
            idx = (addr >> (PGSHIFT + ptshift)) &
                           ((1 << ptidxbits) - 1);
        }

        /* check that physical address of PTE is legal */

        if (two_stage && first_stage) {
            int vbase_prot;
            hwaddr vbase;

            /* Do the second stage translation on the base PTE address. */
            int vbase_ret = get_physical_address(env, &vbase, &vbase_prot,
                                                 base, NULL, MMU_DATA_LOAD,
                                                 MMUIdx_U, false, true,
                                                 is_debug, false);

            if (vbase_ret != TRANSLATE_SUCCESS) {
                if (fault_pte_addr) {
                    *fault_pte_addr = (base + idx * ptesize) >> 2;
                }
                return TRANSLATE_G_STAGE_FAIL;
            }

            pte_addr = vbase + idx * ptesize;
        } else {
            pte_addr = base + idx * ptesize;
        }

        int pmp_prot;
        int pmp_ret = get_physical_address_pmp(env, &pmp_prot, pte_addr,
                                               sxlen_bytes,
                                               MMU_DATA_LOAD, PRV_S);
        if (pmp_ret != TRANSLATE_SUCCESS) {
            return TRANSLATE_PMP_FAIL;
        }
#ifdef CONFIG_RVFI_DII
        /* As for other accesses, TestRIG only has memory in its RAM range. */
        if (env->rvfi_dii_have_injected_insn &&
            (pte_addr < RVFI_DII_RAM_START ||
             pte_addr + sxlen_bytes > RVFI_DII_RAM_END)) {
            return TRANSLATE_PMP_FAIL;
        }
#endif

        if (riscv_cpu_mxl(env) == MXL_RV32) {
            pte = address_space_ldl(cs->as, pte_addr, attrs, &res);
        } else {
            pte = address_space_ldq(cs->as, pte_addr, attrs, &res);
        }
        pte_print(pte, i);
        if (res != MEMTX_OK) {
            qemu_log_mask(
                CPU_LOG_MMU,
                "%s Translate fail: could not load pte at " HWADDR_FMT_plx "\n",
                __func__, pte_addr);
            return TRANSLATE_FAIL;
        }

        if (riscv_cpu_sxl(env) == MXL_RV32) {
            ppn = pte >> PTE_PPN_SHIFT;
        } else {
            if (pte & PTE_RESERVED(svrsw60t59b)) {
                qemu_log_mask(CPU_LOG_MMU | LOG_GUEST_ERROR,
                              "%s: reserved bits set in PTE: "
                              "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                              __func__, pte_addr, pte);
                return TRANSLATE_FAIL;
            }

#if !defined(TARGET_CHERI_RISCV_V9)
            if (!pbmte && (pte & PTE_PBMT)) {
                /* Reserved without Svpbmt. */
                qemu_log_mask(LOG_GUEST_ERROR, "%s: PBMT bits set in PTE, "
                              "and Svpbmt extension is disabled: "
                              "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                              __func__, pte_addr, pte);
                return TRANSLATE_FAIL;
            }

            if (!riscv_cpu_cfg(env)->ext_svnapot && (pte & PTE_N)) {
                /* Reserved without Svnapot extension */
                qemu_log_mask(LOG_GUEST_ERROR, "%s: N bit set in PTE, "
                              "and Svnapot extension is disabled: "
                              "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                              __func__, pte_addr, pte);
                return TRANSLATE_FAIL;
            }
#endif

            ppn = (pte & (target_ulong)PTE_PPN_MASK) >> PTE_PPN_SHIFT;
        }

        if (!(pte & PTE_V)) {
            /* Invalid PTE */
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: V not set\n",
                          __func__);
            return TRANSLATE_FAIL;
        }

        if (pte & (PTE_R | PTE_W | PTE_X)) {
            goto leaf;
        }

        /* Inner PTE, continue walking */
#if defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
        if (pte & PTE_CW) {
            qemu_log_mask(CPU_LOG_MMU | LOG_GUEST_ERROR,
                          "%s: Reserved CW bit set in PTE: "
                          "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                          __func__, pte_addr, pte);
            return TRANSLATE_FAIL;
        }
#endif
        if (pte & (PTE_D | PTE_A | PTE_U | PTE_ATTR)) {
            /* D, A, and U bits are reserved in non-leaf/inner PTEs */
            qemu_log_mask(CPU_LOG_MMU | LOG_GUEST_ERROR,
                          "%s: D, A, or U bits set in non-leaf PTE: "
                          "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                          __func__, pte_addr, pte);
            return TRANSLATE_FAIL;
        }
        /* Inner PTE, continue walking */
        base = ppn << PGSHIFT;
    }

    /* No leaf pte at any translation level. */
    qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: no leaf PTE found (fall through)\n", __func__);
    return TRANSLATE_FAIL;

 leaf:
    if (ppn & ((1ULL << ptshift) - 1)) {
        /* Misaligned PPN */
        qemu_log_mask(CPU_LOG_MMU | LOG_GUEST_ERROR,
                      "%s: PPN bits in PTE is misaligned: "
                      "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                      __func__, pte_addr, pte);
        return TRANSLATE_FAIL;
    }

    target_ulong vpn = addr >> PGSHIFT;

#if !defined(TARGET_CHERI_RISCV_V9)
    if (riscv_cpu_cfg(env)->ext_svnapot && (pte & PTE_N)) {
        napot_bits = ctzl(ppn) + 1;
        if ((i != (levels - 1)) || (napot_bits != 4)) {
            return TRANSLATE_FAIL;
        }
        napot_mask = (1 << napot_bits) - 1;
        ppn = (ppn & ~napot_mask) | (vpn & napot_mask);
    }

    if (!pbmte && (pte & PTE_PBMT)) {
        /* Reserved without Svpbmt. */
        qemu_log_mask(LOG_GUEST_ERROR, "%s: PBMT bits set in PTE, "
                      "and Svpbmt extension is disabled: "
                      "addr: 0x%" HWADDR_PRIx " pte: 0x" TARGET_FMT_lx "\n",
                      __func__, pte_addr, pte);
        return TRANSLATE_FAIL;
    }
#endif

    target_ulong rwx = pte & (PTE_R | PTE_W | PTE_X);
    /* Check for reserved combinations of RWX flags. */
    switch (rwx) {
    case PTE_W | PTE_X:
        qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: Reserved WRX 011\n",
                      __func__);
        return TRANSLATE_FAIL;
    case PTE_W:
        /* if bcfi enabled, PTE_W is not reserved and shadow stack page */
        if (cpu_get_bcfien(env) && first_stage) {
            sstack_page = true;
            /*
             * if ss index, read and write allowed. else if not a probe
             * then only read allowed
             */
            rwx = is_sstack_idx ? (PTE_R | PTE_W) : (is_probe ? 0 :  PTE_R);
            break;
        }
        qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: Reserved WRX 100\n",
                      __func__);
        return TRANSLATE_FAIL;
    case PTE_R:
        /*
         * no matter what's the `access_type`, shadow stack access to readonly
         * memory are always store page faults. During unwind, loads will be
         * promoted as store fault.
         */
        if (is_sstack_idx) {
            return TRANSLATE_FAIL;
        }
        break;
    }

#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
    if ((pte & (PTE_CR | PTE_CRG)) == PTE_CRG) {
        /* Reserved CHERI-extended PTE flags: no CR but CRG */
        return TRANSLATE_CHERI_FAIL;
    }
    if ((pte & (PTE_CR | PTE_CRM | PTE_CRG)) == (PTE_CR | PTE_CRG)) {
        /* Reserved CHERI-extended PTE flags: CR and no CRM but CRG */
        return TRANSLATE_CHERI_FAIL;
    }
#endif

    int prot = 0;
    bool mxr = false;
    if (rwx & PTE_R) {
        prot |= PAGE_READ;
    }
    if (rwx & PTE_W) {
        prot |= PAGE_WRITE;
    }
    if (rwx & PTE_X) {

        /*
         * Use mstatus for first stage or for the second stage without
         * virt_enabled (MPRV+MPV)
         */
        if (first_stage || !env->virt_enabled) {
            mxr = get_field(env->mstatus, MSTATUS_MXR);
        }

        /* MPRV+MPV case, check VSSTATUS */
        if (first_stage && two_stage && !env->virt_enabled) {
            mxr |= get_field(env->vsstatus, MSTATUS_MXR);
        }

        /*
         * Setting MXR at HS-level overrides both VS-stage and G-stage
         * execute-only permissions
         */
        if (env->virt_enabled) {
            mxr |= get_field(env->mstatus_hs, MSTATUS_MXR);
        }

        if (mxr) {
            prot |= PAGE_READ;
        }
        prot |= PAGE_EXEC;
    }

    if (pte & PTE_U) {
        if (mode != PRV_U) {
            if (!mmuidx_sum(mmu_idx)) {
                qemu_log_mask(CPU_LOG_MMU,
                              "%s Translate fail: U set but no SUM in S/M mode\n",
                              __func__);
                return TRANSLATE_FAIL;
            }
            /* SUM allows only read+write, not execute. */
            prot &= PAGE_READ | PAGE_WRITE;
        }
    } else if (mode != PRV_S) {
        /* Supervisor PTE flags when not S mode */
        qemu_log_mask(CPU_LOG_MMU,
                      "%s Translate fail: user accessing non user page\n",
                      __func__);
        return TRANSLATE_FAIL;
    }

    int access_prot = 0;
    if (access_type == MMU_DATA_LOAD || access_type == MMU_DATA_CAP_LOAD) {
        access_prot = PAGE_READ;
    } else if (access_type == MMU_DATA_STORE || access_type == MMU_DATA_CAP_STORE) {
        access_prot = PAGE_WRITE;
    } else if (access_type == MMU_INST_FETCH) {
        access_prot = PAGE_EXEC;
    }

    if (!(prot & access_prot)) {
        /* Access check failed */
        if (access_prot == PAGE_READ) {
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: read access check failed\n", __func__);
        } else if (access_prot == PAGE_WRITE) {
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: write access check failed\n", __func__);
        } else {
            qemu_log_mask(CPU_LOG_MMU, "%s Translate fail: X bit not set\n", __func__);
        }
        return sstack_page ? TRANSLATE_PMP_FAIL : TRANSLATE_FAIL;
    }

#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
    if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_CW)
#if defined(TARGET_CHERI_RISCV_STD_093)
               && riscv_cpu_cfg(env)->cheri_pte
#endif
    ) {
        /* CW inhibited */
        qemu_log_mask(CPU_LOG_MMU,
                      "%s Translate fail: CW bit not set on level %d\n",
                      __func__, i);
        return TRANSLATE_CHERI_FAIL;
    }
#endif

    target_ulong updated_pte = pte;

    /*
     * If ADUE is enabled, set accessed and dirty bits.
     * Otherwise raise an exception if necessary.
     */
    if (adue) {
        updated_pte |= PTE_A;
        if (access_type == MMU_DATA_STORE) {
            updated_pte |= PTE_D;
        }
#if defined(TARGET_CHERI)
        else if (access_type == MMU_DATA_CAP_STORE) {
            updated_pte |= PTE_D;
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
            updated_pte |= PTE_CD;
#endif
        }
#endif
    } else {
        if (!(pte & PTE_A)) {
            return TRANSLATE_FAIL;
        }
        if (access_type == MMU_DATA_STORE && !(pte & PTE_D)) {
            return TRANSLATE_FAIL;
        }
#if defined(TARGET_CHERI)
        if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_D)) {
            return TRANSLATE_FAIL;
        }
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
        if (access_type == MMU_DATA_CAP_STORE && !(pte & PTE_CD)) {
            return TRANSLATE_CHERI_FAIL;
        }
#endif
#endif
    }

    /* Page table updates need to be atomic with MTTCG enabled */
    if (updated_pte != pte && !is_debug) {
        if (!adue) {
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
            if ((updated_pte & PTE_CD) != (pte & PTE_CD)) {
                return TRANSLATE_CHERI_FAIL;
            }
#endif
            return TRANSLATE_FAIL;
        }

        /*
         * - if accessed or dirty bits need updating, and the PTE is
         *   in RAM, then we do so atomically with a compare and swap.
         * - if the PTE is in IO space or ROM, then it can't be updated
         *   and we return TRANSLATE_FAIL.
         * - if the PTE changed by the time we went to update it, then
         *   it is no longer valid and we must re-walk the page table.
         */
        MemoryRegion *mr;
        hwaddr l = sxlen_bytes, addr1;
        mr = address_space_translate(cs->as, pte_addr, &addr1, &l,
                                     false, MEMTXATTRS_UNSPECIFIED);
        if (memory_region_is_ram(mr)) {
            target_ulong *pte_pa = qemu_map_ram_ptr(mr->ram_block, addr1);
            target_ulong old_pte;
#ifdef TARGET_CHERI
            /*
             * Under MTTCG a guest AMO on this PTE (e.g. the kernel clearing
             * CD) is a load and a store under the tag lock, so take that
             * lock too, or the AMO can undo this A/D/CD update.
             */
            void *pte_lock = cheri_tag_phys_writer_lock(cs, mr->ram_block,
                                                        addr1);
#endif
            if (riscv_cpu_sxl(env) == MXL_RV32) {
                old_pte = qatomic_cmpxchg((uint32_t *)pte_pa, cpu_to_le32(pte), cpu_to_le32(updated_pte));
                old_pte = le32_to_cpu(old_pte);
            } else {
                old_pte = qatomic_cmpxchg(pte_pa, cpu_to_le64(pte), cpu_to_le64(updated_pte));
                old_pte = le64_to_cpu(old_pte);
            }
#ifdef TARGET_CHERI
            cheri_tag_writer_release(pte_lock);
#endif
            if (old_pte != pte) {
                goto restart;
            }
            pte = updated_pte;
        } else {
            /*
             * Misconfigured PTE in ROM (AD bits are not preset) or
             * PTE is in IO space and can't be updated atomically.
             */
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: PTE in IO space\n",
                          __func__);
            return TRANSLATE_FAIL;
        }
    }

    *physical = ((ppn | (vpn & ((1ULL << ptshift) - 1))) << PGSHIFT) |
                (addr & ~TARGET_PAGE_MASK);

    /* set permissions on the TLB entry */
    if ((pte & PTE_R) || ((pte & PTE_X) && mxr)) {
        prot |= PAGE_READ;
    }
    if ((pte & PTE_X)) {
        prot |= PAGE_EXEC;
    }
    /* add write permission on stores or if the page is already dirty,
       so that we TLB miss on later writes to update the dirty bit */
    if ((pte & PTE_W) &&
        (access_type == MMU_DATA_STORE ||
         access_type == MMU_DATA_CAP_STORE || (pte & PTE_D))) {
        prot |= PAGE_WRITE;
    }

#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
    if ((pte & PTE_CR) == 0) {
        if ((pte & PTE_CRM) == 0) {
            prot |= PAGE_LC_CLEAR;
        } else {
            prot |= PAGE_LC_TRAP;
        }
    } else {
        if (pte & PTE_CRM) {
            /* Cap-loads checked against [SU]GCLG in CCSR using PTE_U */
            target_ulong gclgmask =
                (pte & PTE_U) ? SCCSR_UGCLG : SCCSR_SGCLG;
            bool gclg = (env->sccsr & gclgmask) != 0;
            bool lclg = (pte & PTE_CRG) != 0;

            if (gclg != lclg) {
                prot |= PAGE_LC_TRAP;
            }
        }
    }
    if ((pte & PTE_CW) == 0 ||
        (((pte & PTE_CD) == 0) && access_type != MMU_DATA_CAP_STORE)) {
        prot |= PAGE_SC_TRAP;
    }
#elif defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
    bool pte_crg = (pte & PTE_CRG);
    bool status_ucrg = (env->mstatus & SSTATUS64_UCRG);
    /* TODO: Probably shouldn't update the TLB if we are trapping */
    if (riscv_cpu_cfg(env)->cheri_pte) {
        if (!(pte & PTE_CW)) {
            /* CW inhibited */
            prot |= PAGE_LC_CLEAR;
        } else if ((pte & PTE_U) && (status_ucrg != pte_crg)) {
            prot |= PAGE_LC_TRAP;
        }

        if (!(pte & PTE_CW)) {
            if (pte_crg) {
                /*
                 * Page fault or update. Trap for now, when we merge in
                 * upstream with svadu support we will update this.
                 */
                prot |= PAGE_SC_TRAP;
            } else {
                /* No cw or crg, so trap. */
                prot |= PAGE_SC_TRAP;
            }
        }
    }
#endif

    *ret_prot = prot;
    return TRANSLATE_SUCCESS;
}

static void rvfi_dii_update_mem_addr(CPURISCVState *env,
                                     MMUAccessType access_type, vaddr addr)
{
#if defined(CONFIG_RVFI_DII)
    /*
     * For non-ifetch, we log the mem_addr here to match sail which logs it
     * for all accesses that go down to the physical level (i.e. the ones
     * that passed CHERI and MMU checks) even if they fail then.
     */
    if (access_type != MMU_INST_FETCH) {
        env->rvfi_dii_trace.MEM.rvfi_mem_addr = addr;
        env->rvfi_dii_trace.available_fields |= RVFI_MEM_DATA;
    }
#endif
}

#if defined(CONFIG_RVFI_DII)
/*
 * The Sail model reports physical addresses in rvfi_mem_addr, but QEMU traces
 * the virtual address when it generates the access. Translate it when the
 * instruction completes, using the TLB entry the access itself filled: the
 * instruction may have rewritten the page table it went through (e.g. a store
 * to its own PTE), so a fresh page walk could give a different address.
 */
void riscv_rvfi_dii_translate_mem_addr(CPURISCVState *env)
{
    int mmu_idx = riscv_env_mmu_index(env, false);
    vaddr addr = env->rvfi_dii_trace.MEM.rvfi_mem_addr;
    MMUAccessType type = env->rvfi_dii_trace.MEM.rvfi_mem_wmask ?
                         MMU_DATA_STORE : MMU_DATA_LOAD;
    CPUTLBEntryFull *full;
    void *host;

    if (!(env->rvfi_dii_trace.available_fields & RVFI_MEM_DATA) ||
        env->rvfi_dii_trace.INST.rvfi_trap || mmuidx_priv(mmu_idx) == PRV_M) {
        return;
    }
    if (!(probe_access_full(env, addr, 0, type, mmu_idx, true, &host, &full,
                            0) & TLB_INVALID_MASK)) {
        env->rvfi_dii_trace.MEM.rvfi_mem_addr =
            full->phys_addr | (addr & ~TARGET_PAGE_MASK);
    }
}
#endif

static void raise_mmu_exception(CPURISCVState *env, target_ulong address,
                                MMUAccessType access_type, bool pmp_violation,
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
                                bool cheri_violation,
#endif
                                bool first_stage, bool two_stage,
                                bool two_stage_indirect)
{
    CPUState *cs = env_cpu(env);

#if defined(TARGET_CHERI_RISCV_STD_093) && !defined(TARGET_RISCV32)
    /*
     * The 0.9.3 spec also defines both CHERI+normal page fault and reporting
     * a value of 2 for that case. However, detecting both cases requires
     * more invasive changes that will go away once we no longer support 0.9.3.
     */
    env->last_cap_cause = cheri_violation ? 1 : 0;
#endif

    switch (access_type) {
    case MMU_INST_FETCH:
        if (pmp_violation) {
            cs->exception_index = RISCV_EXCP_INST_ACCESS_FAULT;
        } else if (env->virt_enabled && !first_stage) {
            cs->exception_index = RISCV_EXCP_INST_GUEST_PAGE_FAULT;
        } else {
            cs->exception_index = RISCV_EXCP_INST_PAGE_FAULT;
        }
        break;
    case MMU_DATA_LOAD:
#if defined(TARGET_CHERI)
    case MMU_DATA_CAP_LOAD:
#endif
        if (pmp_violation) {
            cs->exception_index = RISCV_EXCP_LOAD_ACCESS_FAULT;
        } else if (two_stage && !first_stage) {
            cs->exception_index = RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT;
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        } else if (cheri_violation) {
#ifdef TARGET_CHERI_RISCV_STD_093
            cs->exception_index = RISCV_EXCP_LOAD_PAGE_FAULT;
#else
            cs->exception_index = RISCV_EXCP_LOAD_CAP_PAGE_FAULT;
#endif
#endif
        } else {
            cs->exception_index = RISCV_EXCP_LOAD_PAGE_FAULT;
        }
        break;
    case MMU_DATA_STORE:
#if defined(TARGET_CHERI)
    case MMU_DATA_CAP_STORE:
#endif
        if (pmp_violation) {
            cs->exception_index = RISCV_EXCP_STORE_AMO_ACCESS_FAULT;
        } else if (two_stage && !first_stage) {
            cs->exception_index = RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT;
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
        } else if (cheri_violation) {
#ifdef TARGET_CHERI_RISCV_STD_093
            cs->exception_index = RISCV_EXCP_STORE_PAGE_FAULT;
#else
            cs->exception_index = RISCV_EXCP_STORE_AMO_CAP_PAGE_FAULT;
#endif
#endif
        } else {
            cs->exception_index = RISCV_EXCP_STORE_PAGE_FAULT;
        }
        break;
    default:
        g_assert_not_reached();
    }
    if (pmp_violation) {
        /* CHERI and MMU checks passed, so we update mem_addr to match sail. */
        rvfi_dii_update_mem_addr(env, access_type, address);
    }
    env->badaddr = address;
    env->two_stage_lookup = two_stage;
    env->two_stage_indirect_lookup = two_stage_indirect;
}

#ifdef TARGET_RISCV64
/* Physical address in a PTE (bits CHERI uses above the PPN are masked). */
static inline hwaddr riscv_pte_to_pa(target_ulong pte)
{
    return ((pte & (target_ulong)PTE_PPN_MASK) >> PTE_PPN_SHIFT)
           << TARGET_PAGE_BITS;
}

/* Report each 4 KiB page of the (super)page leaf @pte at @va. */
static void riscv_user_leaf(target_ulong pte, int level, target_ulong va,
                            riscv_user_page_cb cb, void *opaque)
{
    hwaddr pa = riscv_pte_to_pa(pte);
    target_ulong npages = (target_ulong)1 << (9 * level);

    if (!(pte & PTE_U)) {
        return;
    }
    for (target_ulong p = 0; p < npages; p++) {
        cb(opaque, va + p * TARGET_PAGE_SIZE, pa + p * TARGET_PAGE_SIZE);
    }
}

static void riscv_walk_user_ptes(CPUState *cs, hwaddr table, int level,
                                 target_ulong va_base, int first, int count,
                                 riscv_user_page_cb cb, void *opaque)
{
    int shift = TARGET_PAGE_BITS + 9 * level;

    for (int i = first; i < first + count; i++) {
        target_ulong pte = address_space_ldq(cs->as, table + i * 8,
                                             MEMTXATTRS_UNSPECIFIED, NULL);
        target_ulong va = va_base | ((target_ulong)i << shift);

        if (!(pte & PTE_V)) {
            continue;
        }
        if (pte & (PTE_R | PTE_W | PTE_X)) {
            riscv_user_leaf(pte, level, va, cb, opaque);
        } else if (level > 0) {
            riscv_walk_user_ptes(cs, riscv_pte_to_pa(pte), level - 1, va,
                                 0, 1 << 9, cb, opaque);
        }
    }
}

/*
 * Call @cb for every 4 KiB user page (PTE_U leaf at any level; superpages
 * are split into 4 KiB pages) mapped by the current satp, in ascending VA
 * order. Only the lower (user) half of the address space is walked. Used by
 * the SimPoint capability snapshot. Returns false if paging is off or the
 * translation mode is not supported.
 */
bool riscv_cpu_for_each_user_page(CPURISCVState *env, riscv_user_page_cb cb,
                                  void *opaque)
{
    CPUState *cs = env_cpu(env);
    int levels;

    switch (get_field(env->satp, SATP64_MODE)) {
    case VM_1_10_SV39:
        levels = 3;
        break;
    case VM_1_10_SV48:
        levels = 4;
        break;
    case VM_1_10_SV57:
        levels = 5;
        break;
    default:
        return false;
    }
    /* User half: root entries whose VA has the sign bit clear. */
    riscv_walk_user_ptes(cs, (hwaddr)(env->satp & SATP64_PPN)
                                 << TARGET_PAGE_BITS,
                         levels - 1, 0, 0, 1 << 8, cb, opaque);
    return true;
}
#endif /* TARGET_RISCV64 */

hwaddr riscv_cpu_get_phys_page_debug(CPUState *cs, vaddr addr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    hwaddr phys_addr;
    int prot;
    int mmu_idx = riscv_env_mmu_index(&cpu->env, false);

    if (get_physical_address(env, &phys_addr, &prot, addr, NULL, 0, mmu_idx,
                             true, env->virt_enabled, true, false)) {
        return -1;
    }

    if (env->virt_enabled) {
        if (get_physical_address(env, &phys_addr, &prot, phys_addr, NULL,
                                 0, MMUIdx_U, false, true, true, false)) {
            return -1;
        }
    }

    return phys_addr & TARGET_PAGE_MASK;
}

void riscv_cpu_do_transaction_failed(CPUState *cs, hwaddr physaddr,
                                     vaddr addr, unsigned size,
                                     MMUAccessType access_type,
                                     int mmu_idx, MemTxAttrs attrs,
                                     MemTxResult response, uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;

    if (access_type == MMU_DATA_STORE) {
        cs->exception_index = RISCV_EXCP_STORE_AMO_ACCESS_FAULT;
    } else if (access_type == MMU_DATA_LOAD) {
        cs->exception_index = RISCV_EXCP_LOAD_ACCESS_FAULT;
    } else {
        cs->exception_index = RISCV_EXCP_INST_ACCESS_FAULT;
    }

    env->badaddr = addr;
    env->two_stage_lookup = mmuidx_2stage(mmu_idx);
    /* CHERI and MMU checks passed, so we update mem_addr to match sail. */
    rvfi_dii_update_mem_addr(env, mmu_idx, addr);
    env->two_stage_indirect_lookup = false;
    cpu_loop_exit_restore(cs, retaddr);
}

void riscv_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                   MMUAccessType access_type, int mmu_idx,
                                   uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    switch (access_type) {
    case MMU_INST_FETCH:
        cs->exception_index = RISCV_EXCP_INST_ADDR_MIS;
        break;
    case MMU_DATA_LOAD:
        cs->exception_index = RISCV_EXCP_LOAD_ADDR_MIS;
        /* shadow stack mis aligned accesses are access faults */
        if (mmu_idx & MMU_IDX_SS_WRITE) {
            cs->exception_index = RISCV_EXCP_LOAD_ACCESS_FAULT;
        }
        break;
    case MMU_DATA_STORE:
        cs->exception_index = RISCV_EXCP_STORE_AMO_ADDR_MIS;
        /* shadow stack mis aligned accesses are access faults */
        if (mmu_idx & MMU_IDX_SS_WRITE) {
            cs->exception_index = RISCV_EXCP_STORE_AMO_ACCESS_FAULT;
        }
        break;
    default:
        g_assert_not_reached();
    }
    env->badaddr = addr;
    env->two_stage_lookup = mmuidx_2stage(mmu_idx);
    env->two_stage_indirect_lookup = false;
    cpu_loop_exit_restore(cs, retaddr);
}

static inline int rvfi_dii_check_addr(CPURISCVState *env, int ret, hwaddr *pa,
                                      vaddr address, int size, int *prot,
                                      MMUAccessType access_type)
{
#ifdef CONFIG_RVFI_DII
    // For RVFI-DII we have to reject all memory accesses outside of the RAM
    // region (even if there is a valid ROM there)
    // However, we still have to allow MMU_INST_FETCH accesess since they are
    // triggered by tb_find().
    if (env->rvfi_dii_have_injected_insn && ret == TRANSLATE_SUCCESS) {
        if (access_type == MMU_INST_FETCH) {
            // Avoid filling the QEMU guest->host TLB with read/write entries
            // for the faked instr fetch translation
            *prot &= PAGE_EXEC;
        } else if (*pa < RVFI_DII_RAM_START ||
                   (*pa + size) > RVFI_DII_RAM_END) {
            if (rvfi_debug_output) {
                fprintf(stderr,
                        "Rejecting memory access to " HWADDR_FMT_plx
                        " since it is outside the RVFI-DII range",
                        address);
            }
            qemu_log_mask(CPU_LOG_MMU,
                          "%s Translate fail: va=" HWADDR_FMT_plx
                          " pa=" HWADDR_FMT_plx
                          " is outside the RVFI-DII range\n",
                          __func__, address, *pa);
            return TRANSLATE_PMP_FAIL;
        }
    }
#endif
    return ret;
}

static void pmu_tlb_fill_incr_ctr(RISCVCPU *cpu, MMUAccessType access_type)
{
    enum riscv_pmu_event_idx pmu_event_type;

    switch (access_type) {
    case MMU_INST_FETCH:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_ITLB_PREFETCH_MISS;
        break;
    case MMU_DATA_LOAD:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_DTLB_READ_MISS;
        break;
    case MMU_DATA_STORE:
        pmu_event_type = RISCV_PMU_EVENT_CACHE_DTLB_WRITE_MISS;
        break;
    default:
        return;
    }

    riscv_pmu_incr_ctr(cpu, pmu_event_type);
}

bool riscv_cpu_tlb_fill(CPUState *cs, vaddr address, int size,
                        MMUAccessType access_type, int mmu_idx,
                        bool probe, uintptr_t retaddr)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    vaddr im_address;
    hwaddr pa = 0;
    int prot, prot2, prot_pmp, prot_lc_preserve, prot_sc_preserve;
    bool pmp_violation = false;
    bool first_stage_error = true;
    bool two_stage_lookup = mmuidx_2stage(mmu_idx);
    bool two_stage_indirect_error = false;
    int ret = TRANSLATE_FAIL;
    int mode = mmuidx_priv(mmu_idx);
    /* default TLB page size */
    hwaddr tlb_size = TARGET_PAGE_SIZE;

#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
    prot_lc_preserve = PAGE_LC_TRAP | PAGE_LC_CLEAR;
    prot_sc_preserve = PAGE_SC_TRAP;
#else
    prot_lc_preserve = 0;
    prot_sc_preserve = 0;
#endif

    env->guest_phys_fault_addr = 0;

    qemu_log_mask(CPU_LOG_MMU, "%s ad %" VADDR_PRIx " rw %d mmu_idx %d\n",
                  __func__, address, access_type, mmu_idx);

    pmu_tlb_fill_incr_ctr(cpu, access_type);
    if (two_stage_lookup) {
        /* Two stage lookup */
        ret = get_physical_address(env, &pa, &prot, address,
                                   &env->guest_phys_fault_addr, access_type,
                                   mmu_idx, true, true, false, probe);

        /*
         * A G-stage exception may be triggered during two state lookup.
         * And the env->guest_phys_fault_addr has already been set in
         * get_physical_address().
         */
        if (ret == TRANSLATE_G_STAGE_FAIL) {
            first_stage_error = false;
            two_stage_indirect_error = true;
        }

        qemu_log_mask(CPU_LOG_MMU,
                      "%s 1st-stage address=%" VADDR_PRIx " ret %d physical "
                      HWADDR_FMT_plx " prot %d\n",
                      __func__, address, ret, pa, prot);
        ret = rvfi_dii_check_addr(env, ret, &pa, address, size, &prot, access_type);

        if (ret == TRANSLATE_SUCCESS) {
            /* Second stage lookup */
            im_address = pa;

            ret = get_physical_address(env, &pa, &prot2, im_address, NULL,
                                       access_type, MMUIdx_U, false, true,
                                       false, probe);

            qemu_log_mask(CPU_LOG_MMU,
                          "%s 2nd-stage address=%" VADDR_PRIx
                          " ret %d physical "
                          HWADDR_FMT_plx " prot %d\n",
                          __func__, im_address, ret, pa, prot2);

            /*
             * CHERI's load-side caveats are enforced only on the guest
             * tables at the moment.  Because we are about to AND the two
             * prot words together, *set* both caveats in prot2 so that
             * either bit will be preserved from prot.
             *
             * XXX Eventually we probably want to permit the hypervisor to be
             * able to force tag clearing or trapping.  That probably looks
             * something like this (but details are subject to change):
             *
             *   Host     Guest    Action on tagged load
             *   -------- -------- ---------------------
             *
             *   Clear    _        Clear tag
             *   _        Clear    Clear tag
             *
             *   Accept   Accept   Accept
             *   Accept   Trap     Supervisor (VS/S) fault
             *
             *   Trap     _        Hypervisor (HS) fault
             *
             * The rest of the bits are AND-ed together as before, and
             * get_physical_address already handles the store-side CHERI
             * extensions.
             */
            prot &= prot2 | prot_lc_preserve;

            if (ret == TRANSLATE_SUCCESS) {
                ret = get_physical_address_pmp(env, &prot_pmp, pa,
                                               size, access_type, mode);
                tlb_size = pmp_get_tlb_size(env, pa);

                qemu_log_mask(CPU_LOG_MMU,
                              "%s PMP address=" HWADDR_FMT_plx " ret %d prot"
                              " %d tlb_size %" HWADDR_PRIu "\n",
                              __func__, pa, ret, prot_pmp, tlb_size);

                /* PMP has no CHERI permissions; preserve trap/clear */
                prot &= prot_pmp | prot_lc_preserve | prot_sc_preserve;
            } else {
                /*
                 * Guest physical address translation failed, this is a HS
                 * level exception
                 */
                first_stage_error = false;
                if (ret != TRANSLATE_PMP_FAIL) {
                    env->guest_phys_fault_addr = (im_address |
                                                  (address &
                                                   (TARGET_PAGE_SIZE - 1))) >> 2;
                }
            }
        }
    } else {
        /* Single stage lookup */
        ret = get_physical_address(env, &pa, &prot, address, NULL,
                                   access_type, mmu_idx, true, false, false,
                                   probe);
        ret = rvfi_dii_check_addr(env, ret, &pa, address, size, &prot, access_type);

        qemu_log_mask(CPU_LOG_MMU,
                      "%s address=%" VADDR_PRIx " ret %d physical "
                      HWADDR_FMT_plx " prot %d\n",
                      __func__, address, ret, pa, prot);

        if (ret == TRANSLATE_SUCCESS) {
            ret = get_physical_address_pmp(env, &prot_pmp, pa,
                                           size, access_type, mode);
            tlb_size = pmp_get_tlb_size(env, pa);

            qemu_log_mask(CPU_LOG_MMU,
                          "%s PMP address=" HWADDR_FMT_plx " ret %d prot"
                          " %d tlb_size %" HWADDR_PRIu "\n",
                          __func__, pa, ret, prot_pmp, tlb_size);

            /* PMP has no CHERI permissions; preserve trap/clear */
            prot &= prot_pmp | prot_lc_preserve | prot_sc_preserve;
        }
    }

    if (ret == TRANSLATE_PMP_FAIL) {
        pmp_violation = true;
    }

    if (ret == TRANSLATE_SUCCESS) {
        MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
#ifdef TARGET_CHERI
        attrs.tag_setting = access_type == MMU_DATA_CAP_STORE;
#endif
        tlb_set_page_with_attrs(cs, address & ~(tlb_size - 1), pa & ~(tlb_size - 1),
                                attrs, prot, mmu_idx, tlb_size);
        return true;
    } else if (probe) {
        return false;
    } else {
        int wp_access = 0;

        if (access_type == MMU_DATA_LOAD) {
            wp_access |= BP_MEM_READ;
        } else if (access_type == MMU_DATA_STORE) {
            wp_access |= BP_MEM_WRITE;
        }

        /*
         * If a watchpoint isn't found for 'addr' this will
         * be a no-op and we'll resume the mmu_exception path.
         * Otherwise we'll throw a debug exception and execution
         * will continue elsewhere.
         */
        cpu_check_watchpoint(cs, address, size, MEMTXATTRS_UNSPECIFIED,
                             wp_access, retaddr);

        raise_mmu_exception(env, address, access_type, pmp_violation,
#if defined(TARGET_CHERI) && !defined(TARGET_RISCV32)
                            ret == TRANSLATE_CHERI_FAIL,
#endif
                            first_stage_error, two_stage_lookup,
                            two_stage_indirect_error);
        cpu_loop_exit_restore(cs, retaddr);
    }

    return true;
}

static target_ulong riscv_transformed_insn(CPURISCVState *env,
                                           target_ulong insn,
                                           target_ulong taddr)
{
    target_ulong xinsn = 0;
    target_ulong access_rs1 = 0, access_imm = 0, access_size = 0;

    /*
     * Only Quadrant 0 and Quadrant 2 of RVC instruction space need to
     * be uncompressed. The Quadrant 1 of RVC instruction space need
     * not be transformed because these instructions won't generate
     * any load/store trap.
     */

    if ((insn & 0x3) != 0x3) {
        /* Transform 16bit instruction into 32bit instruction */
        switch (GET_C_OP(insn)) {
        case OPC_RISC_C_OP_QUAD0: /* Quadrant 0 */
            switch (GET_C_FUNC(insn)) {
            case OPC_RISC_C_FUNC_FLD_LQ:
                if (riscv_cpu_xlen(env) != 128) { /* C.FLD (RV32/64) */
                    xinsn = OPC_RISC_FLD;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_LW: /* C.LW */
                xinsn = OPC_RISC_LW;
                xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                access_rs1 = GET_C_RS1S(insn);
                access_imm = GET_C_LW_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FLW_LD:
                if (riscv_cpu_xlen(env) == 32) { /* C.FLW (RV32) */
                    xinsn = OPC_RISC_FLW;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LW_IMM(insn);
                    access_size = 4;
                } else { /* C.LD (RV64/RV128) */
                    xinsn = OPC_RISC_LD;
                    xinsn = SET_RD(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_LD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_FSD_SQ:
                if (riscv_cpu_xlen(env) != 128) { /* C.FSD (RV32/64) */
                    xinsn = OPC_RISC_FSD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SD_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_SW: /* C.SW */
                xinsn = OPC_RISC_SW;
                xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                access_rs1 = GET_C_RS1S(insn);
                access_imm = GET_C_SW_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FSW_SD:
                if (riscv_cpu_xlen(env) == 32) { /* C.FSW (RV32) */
                    xinsn = OPC_RISC_FSW;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SW_IMM(insn);
                    access_size = 4;
                } else { /* C.SD (RV64/RV128) */
                    xinsn = OPC_RISC_SD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2S(insn));
                    access_rs1 = GET_C_RS1S(insn);
                    access_imm = GET_C_SD_IMM(insn);
                    access_size = 8;
                }
                break;
            default:
                break;
            }
            break;
        case OPC_RISC_C_OP_QUAD2: /* Quadrant 2 */
            switch (GET_C_FUNC(insn)) {
            case OPC_RISC_C_FUNC_FLDSP_LQSP:
                if (riscv_cpu_xlen(env) != 128) { /* C.FLDSP (RV32/64) */
                    xinsn = OPC_RISC_FLD;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_LWSP: /* C.LWSP */
                xinsn = OPC_RISC_LW;
                xinsn = SET_RD(xinsn, GET_C_RD(insn));
                access_rs1 = 2;
                access_imm = GET_C_LWSP_IMM(insn);
                access_size = 4;
                break;
            case OPC_RISC_C_FUNC_FLWSP_LDSP:
                if (riscv_cpu_xlen(env) == 32) { /* C.FLWSP (RV32) */
                    xinsn = OPC_RISC_FLW;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LWSP_IMM(insn);
                    access_size = 4;
                } else { /* C.LDSP (RV64/RV128) */
                    xinsn = OPC_RISC_LD;
                    xinsn = SET_RD(xinsn, GET_C_RD(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_LDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_FSDSP_SQSP:
                if (riscv_cpu_xlen(env) != 128) { /* C.FSDSP (RV32/64) */
                    xinsn = OPC_RISC_FSD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            case OPC_RISC_C_FUNC_SWSP: /* C.SWSP */
                xinsn = OPC_RISC_SW;
                xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                access_rs1 = 2;
                access_imm = GET_C_SWSP_IMM(insn);
                access_size = 4;
                break;
            case 7:
                if (riscv_cpu_xlen(env) == 32) { /* C.FSWSP (RV32) */
                    xinsn = OPC_RISC_FSW;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SWSP_IMM(insn);
                    access_size = 4;
                } else { /* C.SDSP (RV64/RV128) */
                    xinsn = OPC_RISC_SD;
                    xinsn = SET_RS2(xinsn, GET_C_RS2(insn));
                    access_rs1 = 2;
                    access_imm = GET_C_SDSP_IMM(insn);
                    access_size = 8;
                }
                break;
            default:
                break;
            }
            break;
        default:
            break;
        }

        /*
         * Clear Bit1 of transformed instruction to indicate that
         * original insruction was a 16bit instruction
         */
        xinsn &= ~((target_ulong)0x2);
    } else {
        /* Transform 32bit (or wider) instructions */
        switch (MASK_OP_MAJOR(insn)) {
        case OPC_RISC_ATOMIC:
            xinsn = insn;
            access_rs1 = GET_RS1(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_LOAD:
        case OPC_RISC_FP_LOAD:
            xinsn = SET_I_IMM(insn, 0);
            access_rs1 = GET_RS1(insn);
            access_imm = GET_IMM(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_STORE:
        case OPC_RISC_FP_STORE:
            xinsn = SET_S_IMM(insn, 0);
            access_rs1 = GET_RS1(insn);
            access_imm = GET_STORE_IMM(insn);
            access_size = 1 << GET_FUNCT3(insn);
            break;
        case OPC_RISC_SYSTEM:
            if (MASK_OP_SYSTEM(insn) == OPC_RISC_HLVHSV) {
                xinsn = insn;
                access_rs1 = GET_RS1(insn);
                access_size = 1 << ((GET_FUNCT7(insn) >> 1) & 0x3);
                access_size = 1 << access_size;
            }
            break;
        default:
            break;
        }
    }

    if (access_size) {
        xinsn = SET_RS1(xinsn, (taddr - (gpr_int_value(env, access_rs1) + access_imm)) &
                               (access_size - 1));
    }

    return xinsn;
}

#ifdef TARGET_CHERI
/* TODO(am2419): do we log PCC as a changed register? */
#define riscv_update_pc_for_exc_handler(env, src_cap, new_pc)           \
    do {                                                                \
        cheri_update_pcc_for_exc_handler(&env->pcc, src_cap, new_pc);   \
        qemu_log_instr_dbg_cap(env, "PCC", &env->pcc);                  \
    } while (false)
#else
/*
 * TODO(am2419): We don't have a register ID for pc, move to a separate
 * logging helper that maps hwreg id to names for extra registers.
 * TODO(am2419): do we log PCC as a changed register?
 */
#define riscv_update_pc_for_exc_handler(env, src_cap, new_pc)                  \
    do {                                                                       \
        riscv_update_pc(env, new_pc, env->xl,                                  \
                        /*can_be_unrepresentable=*/true);                      \
        qemu_log_instr_dbg_reg(env, "pc", new_pc);                             \
    } while (false)
#endif /* TARGET_CHERI */

static target_ulong promote_load_fault(target_ulong orig_cause)
{
    switch (orig_cause) {
    case RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT:
        return RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT;

    case RISCV_EXCP_LOAD_ACCESS_FAULT:
        return RISCV_EXCP_STORE_AMO_ACCESS_FAULT;

    case RISCV_EXCP_LOAD_PAGE_FAULT:
        return RISCV_EXCP_STORE_PAGE_FAULT;
    }

    /* if no promotion, return original cause */
    return orig_cause;
}

static void riscv_do_nmi(CPURISCVState *env, target_ulong cause, bool virt)
{
    env->mnstatus = set_field(env->mnstatus, MNSTATUS_NMIE, false);
    env->mnstatus = set_field(env->mnstatus, MNSTATUS_MNPV, virt);
    env->mnstatus = set_field(env->mnstatus, MNSTATUS_MNPP, env->priv);
    env->mncause = cause;
    env->mnepc = PC_ADDR(env);
    SET_SPECIAL_REG(env, pc, pcc, env->rnmi_irqvec);

    if (cpu_get_fcfien(env)) {
        env->mnstatus = set_field(env->mnstatus, MNSTATUS_MNPELP, env->elp);
    }

    /* Trapping to M mode, virt is disabled */
    riscv_cpu_set_mode(env, PRV_M, false);
}

/*
 * Handle Traps
 *
 * Adapted from Spike's processor_t::take_trap.
 *
 */
void riscv_cpu_do_interrupt(CPUState *cs)
{
    RISCVCPU *cpu = RISCV_CPU(cs);
    CPURISCVState *env = &cpu->env;
    bool virt = env->virt_enabled;
    bool write_gva = false;
    cheri_debug_assert(pc_is_current(env));
    bool always_storeamo = (env->excp_uw2 & RISCV_UW2_ALWAYS_STORE_AMO);
    bool vsmode_exc;
    uint64_t s;
    int mode;

    /*
     * cs->exception is 32-bits wide unlike mcause which is XLEN-bits wide
     * so we mask off the MSB and separate into trap type and cause.
     */
    bool async = !!(cs->exception_index & RISCV_EXCP_INT_FLAG);
    target_ulong cause = cs->exception_index & RISCV_EXCP_INT_MASK;
    uint64_t deleg = async ? env->mideleg : env->medeleg;
    bool s_injected = env->mvip & (1ULL << cause) & env->mvien &&
        !(env->mip & (1ULL << cause));
    bool vs_injected = env->hvip & (1ULL << cause) & env->hvien &&
        !(env->mip & (1ULL << cause));
    bool smode_double_trap = false;
    uint64_t hdeleg = async ? env->hideleg : env->hedeleg;
    const bool prev_virt = env->virt_enabled;
    const target_ulong prev_priv = env->priv;
    uint64_t last_pc = cpu_get_recent_pc(env);
    target_ulong tval = 0;
    target_ulong tinst = 0;
    target_ulong htval = 0;
    target_ulong mtval2 = 0;
#ifdef TARGET_CHERI_RISCV_STD_093
    target_ulong cheri_exc_info = 0;
#endif
    target_ulong src = 0;
    int sxlen = 0;
    int mxlen = 16 << riscv_cpu_mxl(env);
    bool nnmi_excep = false;

    if (cpu->cfg.ext_smrnmi && env->rnmip && async) {
        riscv_do_nmi(env, cause | ((target_ulong)1U << (mxlen - 1)),
                     env->virt_enabled);
        return;
    }

    if (!async) {
        /* set tval to badaddr for traps with address information */
        switch (cause) {
#ifdef CONFIG_TCG
        case RISCV_EXCP_SEMIHOST:
            do_common_semihosting(cs);
            riscv_update_pc(env, PC_ADDR(env) + 4, env->xl,
                            /*can_be_unrepresentable=*/false);
            qemu_plugin_vcpu_hostcall_cb(cs, last_pc);
            return;
#endif
        case RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT:
        case RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT:
        case RISCV_EXCP_LOAD_ADDR_MIS:
        case RISCV_EXCP_STORE_AMO_ADDR_MIS:
        case RISCV_EXCP_LOAD_ACCESS_FAULT:
        case RISCV_EXCP_STORE_AMO_ACCESS_FAULT:
        case RISCV_EXCP_LOAD_PAGE_FAULT:
        case RISCV_EXCP_STORE_PAGE_FAULT:
#if defined(TARGET_CHERI_RISCV_V9) && !defined(TARGET_RISCV32)
        case RISCV_EXCP_LOAD_CAP_PAGE_FAULT:
        case RISCV_EXCP_STORE_AMO_CAP_PAGE_FAULT:
#endif
            if (always_storeamo) {
                cause = promote_load_fault(cause);
            }
            write_gva = env->two_stage_lookup;
            tval = env->badaddr;
            if (env->two_stage_indirect_lookup) {
                /*
                 * special pseudoinstruction for G-stage fault taken while
                 * doing VS-stage page table walk.
                 */
                tinst = (riscv_cpu_xlen(env) == 32) ? 0x00002000 : 0x00003000;
            } else {
                /*
                 * The "Addr. Offset" field in transformed instruction is
                 * non-zero only for misaligned access.
                 */
                tinst = riscv_transformed_insn(env, env->bins, tval);
            }
            break;
        case RISCV_EXCP_INST_GUEST_PAGE_FAULT:
        case RISCV_EXCP_INST_ADDR_MIS:
        case RISCV_EXCP_INST_ACCESS_FAULT:
        case RISCV_EXCP_INST_PAGE_FAULT:
            write_gva = env->two_stage_lookup;
            tval = env->badaddr;
            if (env->two_stage_indirect_lookup) {
                /*
                 * special pseudoinstruction for G-stage fault taken while
                 * doing VS-stage page table walk.
                 */
                tinst = (riscv_cpu_xlen(env) == 32) ? 0x00002000 : 0x00003000;
            }
            break;
        case RISCV_EXCP_ILLEGAL_INST:
        case RISCV_EXCP_VIRT_INSTRUCTION_FAULT:
            tval = env->bins;
            break;
#ifdef TARGET_CHERI
        case RISCV_EXCP_CHERI:
            qemu_log_instr_or_mask_msg(
                env, CPU_LOG_INT, "Got CHERI trap %s, caused by register %d\n",
                cheri_cause_str(env->last_cap_cause), env->last_cap_index);
            tcg_debug_assert(env->last_cap_cause < 32);
            tcg_debug_assert(env->last_cap_index < 64);
#ifdef TARGET_CHERI_RISCV_STD_093
            tcg_debug_assert(env->last_cap_type <= CapEx093_Type_Last);
            /* Remap cap causes to the 0.9.3 values. */
            cheri_exc_info = cheri093_cap_cause(env->last_cap_cause);
            tcg_debug_assert(cheri_exc_info <= CapEx093_Last);
            tval = env->badaddr;
            cheri_exc_info |= env->last_cap_type << 16;
            env->last_cap_type = CapEx093_Type_None;
#else
            tval = env->last_cap_cause | env->last_cap_index << 5;
#endif
            env->last_cap_cause = -1;
            env->last_cap_index = -1;
            break;
#endif
        case RISCV_EXCP_BREAKPOINT:
            tval = env->badaddr;
            if (cs->watchpoint_hit) {
                tval = cs->watchpoint_hit->hitaddr;
                cs->watchpoint_hit = NULL;
            }
            break;
        case RISCV_EXCP_SW_CHECK:
            tval = env->sw_check_code;
            break;
        default:
            break;
        }
        /* ecall is dispatched as one cause so translate based on mode */
        if (cause == RISCV_EXCP_U_ECALL) {
            assert(env->priv <= 3);

            if (env->priv == PRV_M) {
                cause = RISCV_EXCP_M_ECALL;
            } else if (env->priv == PRV_S && env->virt_enabled) {
                cause = RISCV_EXCP_VS_ECALL;
            } else if (env->priv == PRV_S && !env->virt_enabled) {
                cause = RISCV_EXCP_S_ECALL;
            } else if (env->priv == PRV_U) {
                cause = RISCV_EXCP_U_ECALL;
            }
        }
    }

    trace_riscv_trap(env->mhartid, async, cause, PC_ADDR(env), tval,
                     riscv_cpu_get_trap_name(cause, async));

    qemu_log_mask(CPU_LOG_INT,
                  "%s: hart:"TARGET_FMT_ld", async:%d, cause:"TARGET_FMT_lx", "
                  "epc:0x"TARGET_FMT_lx", tval:0x"TARGET_FMT_lx", desc=%s\n",
                  __func__, env->mhartid, async, cause, PC_ADDR(env), tval,
                  riscv_cpu_get_trap_name(cause, async));

    mode = env->priv <= PRV_S && cause < 64 &&
        (((deleg >> cause) & 1) || s_injected || vs_injected) ? PRV_S : PRV_M;

    vsmode_exc = env->virt_enabled && cause < 64 &&
        (((hdeleg >> cause) & 1) || vs_injected);

    /*
     * Check double trap condition only if already in S-mode and targeting
     * S-mode
     */
    if (cpu->cfg.ext_ssdbltrp && env->priv == PRV_S && mode == PRV_S) {
        bool dte = (env->menvcfg & MENVCFG_DTE) != 0;
        bool sdt = (env->mstatus & MSTATUS_SDT) != 0;
        /* In VS or HS */
        if (riscv_has_ext(env, RVH)) {
            if (vsmode_exc) {
                /* VS -> VS, use henvcfg instead of menvcfg*/
                dte = (env->henvcfg & HENVCFG_DTE) != 0;
            } else if (env->virt_enabled) {
                /* VS -> HS, use mstatus_hs */
                sdt = (env->mstatus_hs & MSTATUS_SDT) != 0;
            }
        }
        smode_double_trap = dte && sdt;
        if (smode_double_trap) {
            mode = PRV_M;
        }
    }

    if (mode == PRV_S) {
        /* handle the trap in S-mode */
        /* save elp status */
        if (cpu_get_fcfien(env)) {
            env->mstatus = set_field(env->mstatus, MSTATUS_SPELP, env->elp);
        }

        if (riscv_has_ext(env, RVH)) {
            if (vsmode_exc) {
                /* Trap to VS mode */
                /*
                 * See if we need to adjust cause. Yes if its VS mode interrupt
                 * no if hypervisor has delegated one of hs mode's interrupt
                 */
                if (async && (cause == IRQ_VS_TIMER || cause == IRQ_VS_SOFT ||
                              cause == IRQ_VS_EXT)) {
                    cause = cause - 1;
                }
                write_gva = false;
            } else if (env->virt_enabled) {
                /* Trap into HS mode, from virt */
                riscv_cpu_swap_hypervisor_regs(env, /*hs_mode_trap*/true);
                env->hstatus = set_field(env->hstatus, HSTATUS_SPVP,
                                         env->priv);
                env->hstatus = set_field(env->hstatus, HSTATUS_SPV, true);

                htval = env->guest_phys_fault_addr;

                virt = false;
            } else {
                /* Trap into HS mode */
                env->hstatus = set_field(env->hstatus, HSTATUS_SPV, false);
                htval = env->guest_phys_fault_addr;
            }
            env->hstatus = set_field(env->hstatus, HSTATUS_GVA, write_gva);
        }
        riscv_log_instr_csr_changed(env, CSR_HSTATUS);

        s = env->mstatus;
        s = set_field(s, MSTATUS_SPIE, get_field(s, MSTATUS_SIE));
        s = set_field(s, MSTATUS_SPP, env->priv);
        s = set_field(s, MSTATUS_SIE, 0);
        if (riscv_env_smode_dbltrp_enabled(env, virt)) {
            s = set_field(s, MSTATUS_SDT, 1);
        }
        env->mstatus = s;
        riscv_log_instr_csr_changed(env, CSR_MSTATUS);
        sxlen = 16 << riscv_cpu_sxl(env);
        env->scause = cause | ((target_ulong)async << (sxlen - 1));
        riscv_log_instr_csr_changed(env, CSR_SCAUSE);

        COPY_SPECIAL_REG(env, sepc, sepcc, pc, pcc);
        riscv_log_instr_csr_changed(env, CSR_SEPC);
        env->stval = tval;
        riscv_log_instr_csr_changed(env, CSR_STVAL);
        env->htval = htval;
        riscv_log_instr_csr_changed(env, CSR_HTVAL);
        env->htinst = tinst;
#ifdef TARGET_CHERI_RISCV_STD_093
        if (cause == RISCV_EXCP_CHERI) {
            env->stval2 = cheri_exc_info;
            riscv_log_instr_csr_changed(env, CSR_STVAL2);
        } else if (cause == RISCV_EXCP_LOAD_PAGE_FAULT ||
                   cause == RISCV_EXCP_STORE_PAGE_FAULT) {
            /* 0.9.3 reports 0/1/2 in mtval2 to report CHERI page faults */
            assert(env->last_cap_cause == 0 || env->last_cap_cause == 1);
            env->stval2 = env->last_cap_cause;
        }
#endif

        target_ulong stvec = GET_SPECIAL_REG_ADDR(env, stvec, stvecc);
        target_ulong new_pc = (stvec >> 2 << 2) +
            ((async && (stvec & 3) == 1) ? cause * 4 : 0);
        riscv_update_pc_for_exc_handler(env, &env->stvecc, new_pc);
        riscv_cpu_set_mode(env, PRV_S, virt);

        src = GET_SPECIAL_REG_ADDR(env, sepc, sepcc);
    } else {
        /*
         * If the hart encounters an exception while executing in M-mode
         * with the mnstatus.NMIE bit clear, the exception is an RNMI exception.
         */
        nnmi_excep = cpu->cfg.ext_smrnmi &&
                     !get_field(env->mnstatus, MNSTATUS_NMIE) &&
                     !async;

        /* handle the trap in M-mode */
        /* save elp status */
        if (cpu_get_fcfien(env)) {
            if (nnmi_excep) {
                env->mnstatus = set_field(env->mnstatus, MNSTATUS_MNPELP,
                                          env->elp);
            } else {
                env->mstatus = set_field(env->mstatus, MSTATUS_MPELP, env->elp);
            }
        }

        if (riscv_has_ext(env, RVH)) {
            if (env->virt_enabled) {
                riscv_cpu_swap_hypervisor_regs(env, /*hs_mode_trap*/false);
            }
            env->mstatus = set_field(env->mstatus, MSTATUS_MPV,
                                     env->virt_enabled);
            if (env->virt_enabled && tval) {
                env->mstatus = set_field(env->mstatus, MSTATUS_GVA, 1);
            }

            mtval2 = env->guest_phys_fault_addr;

            /* Trapping to M mode, virt is disabled */
            virt = false;
        }
        /*
         * If the hart encounters an exception while executing in M-mode,
         * with the mnstatus.NMIE bit clear, the program counter is set to
         * the RNMI exception trap handler address.
         */
        nnmi_excep = cpu->cfg.ext_smrnmi &&
                     !get_field(env->mnstatus, MNSTATUS_NMIE) &&
                     !async;

        s = env->mstatus;
        s = set_field(s, MSTATUS_MPIE, get_field(s, MSTATUS_MIE));
        s = set_field(s, MSTATUS_MPP, env->priv);
        s = set_field(s, MSTATUS_MIE, 0);
        if (cpu->cfg.ext_smdbltrp) {
            if (env->mstatus & MSTATUS_MDT) {
                assert(env->priv == PRV_M);
                if (!cpu->cfg.ext_smrnmi || nnmi_excep) {
                    cpu_abort(CPU(cpu), "M-mode double trap\n");
                } else {
                    riscv_do_nmi(env, cause, false);
                    return;
                }
            }

            s = set_field(s, MSTATUS_MDT, 1);
        }
        env->mstatus = s;
        riscv_log_instr_csr_changed(env, CSR_MSTATUS);
        env->mcause = cause | ((target_ulong)async << (mxlen - 1));
        if (smode_double_trap) {
            env->mtval2 = env->mcause;
            env->mcause = RISCV_EXCP_DOUBLE_TRAP;
        } else {
            env->mtval2 = mtval2;
        }
        riscv_log_instr_csr_changed(env, CSR_MCAUSE);

        COPY_SPECIAL_REG(env, mepc, mepcc, pc, pcc);
        riscv_log_instr_csr_changed(env, CSR_MEPC);
        env->mtval = tval;
        riscv_log_instr_csr_changed(env, CSR_MTVAL);
        env->mtinst = tinst;
#ifdef TARGET_CHERI_RISCV_STD_093
        /*
         * We do not set the mtval2 to guest_phys_fault_add in the
         * cheri exception case and report cause/type instead.
         */
        if (cause == RISCV_EXCP_CHERI) {
            env->mtval2 = cheri_exc_info;
        } else if (cause == RISCV_EXCP_LOAD_PAGE_FAULT ||
                   cause == RISCV_EXCP_STORE_PAGE_FAULT) {
            /* 0.9.3 reports 0/1/2 in mtval2 to report CHERI page faults */
            assert(env->last_cap_cause == 0 || env->last_cap_cause == 1);
            env->mtval2 = env->last_cap_cause;
        }
#endif
        riscv_log_instr_csr_changed(env, CSR_MTVAL2);

        target_ulong new_pc;
        if (nnmi_excep) {
            new_pc = env->rnmi_excpvec;
        } else {
            target_ulong mtvec = GET_SPECIAL_REG_ADDR(env, mtvec, mtvecc);
            new_pc = (mtvec >> 2 << 2) +
                ((async && (mtvec & 3) == 1) ? cause * 4 : 0);

            /*
             * This checks that the exception handler is at the same address that
             * caused the exception and the exception is related to reading an
             * instruction. We know up front that going into the handler will
             * trigger the same exception again.
             */
            if ((cause == RISCV_EXCP_INST_ACCESS_FAULT ||
                 cause == RISCV_EXCP_ILLEGAL_INST) &&
#ifdef CONFIG_RVFI_DII
                /*
                 * Under RVFI-DII the next instruction is injected, not
                 * fetched from the handler, so this is not a loop.
                 */
                !rvfi_client_fd &&
#endif
#ifdef TARGET_CHERI
                cap_exactly_equal(&env->pcc, &env->mtvecc)) {
#else
                (env->pc == new_pc)) {
#endif
                error_report("*** infinite exception loop detected ***");
                exit(EXIT_FAILURE);
            }
        }

        riscv_update_pc_for_exc_handler(env, &env->mtvecc, new_pc);
        riscv_cpu_set_mode(env, PRV_M, virt);
        src = GET_SPECIAL_REG_ADDR(env, mepc, mepcc);
    }

    if (riscv_cpu_cfg(env)->ext_smctr || riscv_cpu_cfg(env)->ext_ssctr) {
        if (async && cause == IRQ_PMU_OVF) {
            riscv_ctr_freeze(env, XCTRCTL_LCOFIFRZ, virt);
        } else if (!async && cause == RISCV_EXCP_BREAKPOINT) {
            riscv_ctr_freeze(env, XCTRCTL_BPFRZ, virt);
        }

        riscv_ctr_add_entry(env, src, GET_SPECIAL_REG_ADDR(env, pc, pcc),
                        async ? CTRDATA_TYPE_INTERRUPT : CTRDATA_TYPE_EXCEPTION,
                        prev_priv, prev_virt);
    }

#ifdef CONFIG_TCG_LOG_INSTR
    if (qemu_log_instr_enabled(env)) {
        if (async) {
            qemu_log_instr_interrupt(env, cause,
                GET_SPECIAL_REG_ADDR(env, pc, pcc));
        } else {
            qemu_log_instr_exception(env, cause,
                GET_SPECIAL_REG_ADDR(env, pc, pcc), tval);
        }
    }
#endif

#ifdef CONFIG_RVFI_DII
    if (unlikely(env->rvfi_dii_have_injected_insn)) {
        qemu_log_mask(CPU_LOG_INT, "%s: Got real exception %d\n", __func__,
                      cs->exception_index);
        env->rvfi_dii_trace.INST.rvfi_trap = true;
        rvfi_dii_communicate(env_cpu(env), env, true);
    }
#endif

    if (async) {
        qemu_plugin_vcpu_interrupt_cb(cs, last_pc);
    } else {
        qemu_plugin_vcpu_exception_cb(cs, last_pc);
    }
    /*
     * Interrupt/exception/trap delivery is asynchronous event and as per
     * zicfilp spec CPU should clear up the ELP state. No harm in clearing
     * unconditionally.
     */
    env->elp = false;

    /*
     * NOTE: it is not necessary to yield load reservations here. It is only
     * necessary for an SC from "another hart" to cause a load reservation
     * to be yielded. Refer to the memory consistency model section of the
     * RISC-V ISA Specification.
     */

    env->two_stage_lookup = false;
    env->two_stage_indirect_lookup = false;
}

#endif /* !CONFIG_USER_ONLY */

#ifdef TARGET_CHERI
void update_special_register(CPURISCVState *env, cap_register_t *scr,
                             const char *name, target_ulong new_value)
{
    /* The new behaviour is that SCR updates affect the address. */
    target_ulong new_cursor = new_value;
    if (!CHERI_NO_RELOCATION(env)) {
        /*
         * Legacy behaviour: with relocation enabled, updates to the SCRs update
         * the offset since updates to the architectural PC affect offset:
         * This shall be equivalent to a CSetOffset instruction, but with any
         * exception condition instead just clearing the tag of the SCR.
         */
        target_ulong current_offset = cap_get_offset(scr);
        target_ulong diff = new_value - current_offset;
        new_cursor = cap_get_cursor(scr) + diff;
    }

    if (!cap_is_unsealed(scr)) {
        error_report("Attempting to modify sealed %s: " PRINT_CAP_FMTSTR "\r\n",
                     name, PRINT_CAP_ARGS(scr));
        qemu_log_instr_extra(env, "Attempting to modify sealed %s: "
            PRINT_CAP_FMTSTR "\n", name, PRINT_CAP_ARGS(scr));
        // Clear the tag bit and update the cursor:
        cap_mark_unrepresentable(new_cursor, scr);
    } else if (!is_representable_cap_with_addr(scr, new_cursor)) {
        error_report(
            "Attempting to set unrepresentable cursor (0x" TARGET_FMT_lx
            ") on %s: " PRINT_CAP_FMTSTR "\r\n",
            new_cursor, name, PRINT_CAP_ARGS(scr));
        qemu_log_instr_extra(env, "Attempting to set unrepresentable cursor (0x"
            TARGET_FMT_lx ") on %s: " PRINT_CAP_FMTSTR "\r\n", new_cursor,
            name, PRINT_CAP_ARGS(scr));
        cap_mark_unrepresentable(new_cursor, scr);
    } else {
        scr->_cr_cursor = new_cursor;
    }
}
#endif
