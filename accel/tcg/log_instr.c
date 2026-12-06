/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2020 Alfredo Mazzinghi
 *
 * This software was developed by SRI International and the University of
 * Cambridge Computer Laboratory (Department of Computer Science and
 * Technology) under DARPA contract HR0011-18-C-0016 ("ECATS"), as part of the
 * DARPA SSITH research programme.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <stdint.h>

#include "qemu/osdep.h"
#include "qemu/range.h"
#include "qemu/log.h"
#include "cpu-param.h"
#include "cpu.h"
#include "exec/cputlb.h"
#include "exec/translation-block.h"
#include "exec/page-protection.h"
#include "exec/tb-flush.h"
#include "exec/log.h"
#include "exec/helper-proto.h"
#include "exec/log_instr.h"
#include "exec/memop.h"
#include "disas/disas.h"
#include "exec/translator.h"
#include "tcg/tcg.h"
#include "tcg/tcg-op.h"
#include "internal-common.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/runstate.h"
#include <zlib.h>

/*
 * CHERI common instruction logging.
 *
 * This is the central implementation of the CPU_LOG_INSTR tracing.
 * The same functions can be used by CHERI targets to append to the instruction
 * log buffer. Once the instruction is fully processed, the target commits the
 * log buffer and depending on the instruction operations and -dfilter options
 * we either flush the buffer or drop it.
 * A central desing goal is to reliably log multiple register updates and memory
 * accesses performed by an instruction. We also want to allow to log arbitary
 * events via special no-op instructions. Extra text debug output can also be
 * appended to the instruction log info.
 *
 * The output trace format can be easily changed by implementing a new set of
 * trace_fmt_hooks.
 *
 * The CPU_LOG_INSTR flag is used as a global enable to signal that logging is
 * active. Each CPU holds a private logging state, that can be controlled
 * individually.
 *
 * TODO(am2419): how do we deal with orderding in case multiple registers are
 * updated? This is critical to recognize which value goes in which register,
 * and also how to tie multiple memory accesses to the respective
 * value/register. We could add an explicit target-specific register ID handle
 * in place of the register name. This could be used also to fetch the register
 * name and would provide an identifier to external parsers. Memory updates are
 * harder to deal with, at least in the current format, perhaps the semantic of
 * the instruction is enough to recover the ordering from a trace.
 */

#ifdef CONFIG_TCG_LOG_INSTR

// #define CONFIG_DEBUG_TCG

#ifdef CONFIG_DEBUG_TCG
#define log_assert(x) assert((x))
#else
#define log_assert(x)
#endif

#ifndef TARGET_MAX_INSN_SIZE
#error "Target does not define TARGET_MAX_INSN_SIZE in cpu-param.h"
#endif

/*
 * -dfilter ranges in common logging implementation.
 */
extern GArray *debug_regions;

/*
 * Instruction log info associated with each committed log entry.
 * This is stored in the per-cpu log cpustate.
 */
typedef struct cpu_log_instr_info {
#define cpu_log_iinfo_startzero asid
    uint16_t asid;
    int flags;
/* Entry contains a synchronous exception */
#define LI_FLAG_INTR_TRAP 1
/* Entry contains an asynchronous exception */
#define LI_FLAG_INTR_ASYNC (1 << 1)
#define LI_FLAG_INTR_MASK 0x3
/* Entry contains a CPU mode-switch and associated code */
#define LI_FLAG_MODE_SWITCH (1 << 2)

    qemu_log_instr_cpu_mode_t next_cpu_mode;
    uint32_t intr_code;
    target_ulong intr_vector;
    target_ulong intr_faultaddr;

    target_ulong pc;
    /* Generic instruction opcode buffer */
    int insn_size;
    char insn_bytes[TARGET_MAX_INSN_SIZE];

    /* Register operands and branch kind (ChampSim formats) */
    uint8_t is_branch;
    uint8_t branch_taken;
    qemu_log_branch_type_t branch_type;
    int num_src_regs;
    int num_dst_regs;
    qemu_log_reg_info src_regs[QLI_OPS_NUM_SRC];
    qemu_log_reg_info dst_regs[QLI_OPS_NUM_DST];
#ifdef TARGET_CHERI
    /* Capability that authorised the memory access (champsimcheri) */
    bool has_auth_cap;
    uint32_t auth_cap_regnum;
    cap_register_t auth_cap;
#endif
#define cpu_log_iinfo_endzero mem
    /*
     * For now we allow multiple accesses to be tied to one instruction.
     * Some architectures may have multiple memory accesses
     * in the same instruction (e.g. x86-64 pop r/m64,
     * vector/matrix instructions, load/store pair). It is unclear
     * whether we would treat these as multiple trace "entities".
     *
     * Array of log_meminfo_t
     */
    GArray *mem;
    /* Register modifications. Array of log_reginfo_t */
    GArray *regs;
    /* Extra text-only log */
    GString *txt_buffer;
} cpu_log_instr_info_t;

/*
 * Register update info.
 * This records a CPU register update occurred during an instruction.
 */
typedef struct {
    uint16_t flags;

    const char *name;
    uint16_t index;
    union {
        target_ulong gpr;
#ifdef TARGET_CHERI
        cap_register_t cap;
#endif
    };
} log_reginfo_t;

#define reginfo_is_cap(ri) (ri->flags & LRI_CAP_REG)
#define meminfo_is_cap(mi) ((mi)->flags & LMI_CAP)
#define reginfo_has_cap(ri) (reginfo_is_cap(ri) && (ri->flags & LRI_HOLDS_CAP))

/*
 * Memory access info.
 * This records a memory access occurred during an instruction.
 */
typedef struct {
    uint8_t flags;
#define LMI_LD 1
#define LMI_ST 2
#define LMI_CAP 4
    MemOp op;
    target_ulong addr;
    union {
        uint64_t value;
#ifdef TARGET_CHERI
        cap_register_t cap;
#endif
    };
} log_meminfo_t;

/*
 * Callbacks defined by a trace format implementation.
 * These are called to covert instruction tracing events to the corresponding
 * binary or text format.
 */
struct trace_fmt_hooks {
    void (*emit_header)(CPUArchState *env);
    void (*emit_start)(CPUArchState *env, target_ulong pc);
    void (*emit_stop)(CPUArchState *env, target_ulong pc);
    void (*emit_entry)(CPUArchState *env, cpu_log_instr_info_t *iinfo);
};
typedef struct trace_fmt_hooks trace_fmt_hooks_t;

/* Global trace format selector. Defaults to text tracing */
qemu_log_instr_fmt_t qemu_log_instr_format = QLI_FMT_TEXT;

/* Current format callbacks. */
static trace_fmt_hooks_t *trace_format = NULL;

/* Existing format callbacks list, indexed by qemu_log_instr_fmt_t */
static trace_fmt_hooks_t trace_formats[];

/*
 * CHERI binary trace format, originally used for MIPS only.
 * The format is limited to one entry per instruction, each
 * entry can hold at most one register modification and one
 * memory address.
 * Note that the CHERI format is the legacy MIPS format and
 * assumes big-endian byte order.
 */
typedef struct {
    uint8_t entry_type;
#define CTE_NO_REG  0   /* No register is changed. */
#define CTE_GPR     1   /* GPR change (val2) */
#define CTE_LD_GPR  2   /* Load into GPR (val2) from address (val1) */
#define CTE_ST_GPR  3   /* Store from GPR (val2) to address (val1) */
#define CTE_CAP     11  /* Cap change (val2,val3,val4,val5) */
#define CTE_LD_CAP  12  /* Load Cap (val2,val3,val4,val5) from addr (val1) */
#define CTE_ST_CAP  13  /* Store Cap (val2,val3,val4,val5) to addr (val1) */
    uint8_t exception;  /* 0=none, 1=TLB Mod, 2=TLB Load, 3=TLB Store, etc. */
#define CTE_EXCEPTION_NONE 31
    uint16_t cycles;    /* Currently not used. */
    uint32_t inst;      /* Encoded instruction. */
    uint64_t pc;        /* PC value of instruction. */
    uint64_t val1;      /* val1 is used for memory address. */
    uint64_t val2;      /* val2, val3, val4, val5 are used for reg content. */
    uint64_t val3;
    uint64_t val4;
    uint64_t val5;
    uint8_t thread;     /* Hardware thread/CPU (i.e. cpu->cpu_index ) */
    uint8_t asid;       /* Address Space ID */
} __attribute__((packed)) cheri_trace_entry_t;

/*
 * ChampSim trace formats. These must match the trace reader of
 * ChampSim(-Cheri): struct input_instr and struct cheri_instr in
 * inc/trace_instruction.h, native layout and byte order (not packed).
 */
#define CHAMPSIM_NUM_DST 2
#define CHAMPSIM_NUM_SRC 4

/* Registers ChampSim gives a meaning when it classifies branches */
#define CHAMPSIM_REG_RETURN             1
#define CHAMPSIM_REG_STACK_POINTER      6
#define CHAMPSIM_REG_FLAGS              25
#define CHAMPSIM_REG_INSTRUCTION_POINTER 26
/* Where RISC-V registers with those numbers are moved to */
#define CHAMPSIM_REMAP_SP               67
#define CHAMPSIM_REMAP_FLAGS            68
#define CHAMPSIM_REMAP_IP               66
#define CHAMPSIM_FP_REG_BASE            32

#define CHAMPSIM_CACHE_LINE             64

typedef struct {
    uint64_t ip;
    uint8_t is_branch;
    uint8_t branch_taken;
    uint8_t destination_registers[CHAMPSIM_NUM_DST];
    uint8_t source_registers[CHAMPSIM_NUM_SRC];
    uint64_t destination_memory[CHAMPSIM_NUM_DST];
    uint64_t source_memory[CHAMPSIM_NUM_SRC];
} champsim_trace_entry_t;

/* cheri_instr::cap_op */
#define CAP_OP_NONE         0x00
#define CAP_OP_AUTH         0x01
#define CAP_OP_TRANSFERRED  0x02
#define CAP_OP_PRESIMPOINT  0x04

typedef struct {
    champsim_trace_entry_t base;
    /* Authorising capability of the memory access */
    uint64_t auth_base;
    uint64_t auth_length;
    uint64_t auth_offset;
    uint32_t auth_perms;
    uint8_t auth_tag;
    /* Transferred capability (capability loaded or stored) */
    uint64_t cap_base;
    uint64_t cap_length;
    uint64_t cap_offset;
    uint32_t cap_perms;
    uint8_t cap_tag;
    uint8_t cap_op;
} champsim_cheri_trace_entry_t;

QEMU_BUILD_BUG_ON(sizeof(champsim_trace_entry_t) != 64);
QEMU_BUILD_BUG_ON(sizeof(champsim_cheri_trace_entry_t) != 128);

/* Version 3 Cheri Stream Trace header info */
#define CTE_QEMU_VERSION    (0x80U + 3)
#define CTE_QEMU_MAGIC      "CheriTraceV03"

/* Number of per-cpu ring buffer entries for ring-buffer tracing mode */
#define MIN_ENTRY_BUFFER_SIZE (1 << 16)

static unsigned long reset_entry_buffer_size = MIN_ENTRY_BUFFER_SIZE;

/*
 * Fetch the log state for a cpu.
 */
static inline cpu_log_instr_state_t *get_cpu_log_state(CPUArchState *env)
{
    return &env_cpu(env)->log_state;
}

/*
 * Fetch the given cpu current instruction info
 */
static inline cpu_log_instr_info_t *get_cpu_log_instr_info(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    return &g_array_index(cpulog->instr_info, cpu_log_instr_info_t,
        cpulog->ring_head);
}

/* Text trace format emitters */

/*
 * Emit textual trace representation of memory access
 */
static inline void emit_text_ldst(log_meminfo_t *minfo, const char *direction)
{

#ifndef TARGET_CHERI
    log_assert((minfo->flags & LMI_CAP) == 0 &&
               "Capability memory access without CHERI support");
#else
    if (minfo->flags & LMI_CAP) {
        qemu_log("    Cap Memory %s [" TARGET_FMT_lx "] = v:%d PESBT:"
                 TARGET_FMT_lx " Cursor:" TARGET_FMT_lx "\n",
                 direction, minfo->addr, minfo->cap.cr_tag,
                 CAP_cc(compress_mem)(&minfo->cap),
                 cap_get_cursor(&minfo->cap));
    } else
#endif
    {
        switch (memop_size(minfo->op)) {
        default:
            qemu_log("    Unknown memory access width\n");
            /* fallthrough */
        case 8:
            qemu_log("    Memory %s [" TARGET_FMT_lx "] = " HWADDR_FMT_plx "\n",
                     direction, minfo->addr, minfo->value);
            break;
        case 4:
            qemu_log("    Memory %s [" TARGET_FMT_lx "] = %08x\n",
                     direction, minfo->addr, (uint32_t)minfo->value);
            break;
        case 2:
            qemu_log("    Memory %s [" TARGET_FMT_lx "] = %04x\n",
                     direction, minfo->addr, (uint16_t)minfo->value);
            break;
        case 1:
            qemu_log("    Memory %s [" TARGET_FMT_lx "] = %02x\n",
                     direction, minfo->addr, (uint8_t)minfo->value);
            break;
        }
    }
}

/*
 * Emit textual trace representation of register modification
 */
static inline void emit_text_reg(log_reginfo_t *rinfo)
{
#ifndef TARGET_CHERI
    log_assert(!reginfo_is_cap(rinfo) && "Register marked as capability "
               "register whitout CHERI support");
#else
    if (reginfo_is_cap(rinfo)) {
        if (reginfo_has_cap(rinfo))
            qemu_log("    Write %s|" PRINT_CAP_FMTSTR "\n",
                     rinfo->name, PRINT_CAP_ARGS(&rinfo->cap));
        else
            qemu_log("  %s <- " TARGET_FMT_lx " (setting integer value)\n",
                     rinfo->name, rinfo->gpr);
    } else
#endif
    {
        qemu_log("    Write %s = " TARGET_FMT_lx "\n", rinfo->name,
                 rinfo->gpr);
    }
}

/*
 * Emit textual trace entry to the log.
 */
static void emit_text_entry(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    FILE *logfile;
    int i;

    /* Dump CPU-ID:ASID + address */
    qemu_log("[%d:%d] ", env_cpu(env)->cpu_index, iinfo->asid);

    /*
     * Instruction disassembly, note that we use the instruction info
     * opcode bytes, without accessing target memory here.
     */
    logfile = qemu_log_trylock();
    if (logfile) {
        target_disas_buf(logfile, env_cpu(env), iinfo->insn_bytes,
                         sizeof(iinfo->insn_bytes), iinfo->pc, 1);
    }
    qemu_log_unlock(logfile);

    /*
     * TODO(am2419): what to do with injected instructions?
     * Is the rvfi_dii_trace state valid at log commit?
     */

    /* Dump mode switching info */
    if (iinfo->flags & LI_FLAG_MODE_SWITCH)
        qemu_log("-> Switch to %s mode\n", cpu_get_mode_name(iinfo->next_cpu_mode));
    /* Dump interrupt/exception info */
    switch (iinfo->flags & LI_FLAG_INTR_MASK) {
    case LI_FLAG_INTR_TRAP:
        qemu_log("-> Exception #%u vector 0x" TARGET_FMT_lx
                 " fault-addr 0x" TARGET_FMT_lx "\n",
                 iinfo->intr_code, iinfo->intr_vector, iinfo->intr_faultaddr);
        break;
    case LI_FLAG_INTR_ASYNC:
        qemu_log("-> Interrupt #%04x vector 0x" TARGET_FMT_lx "\n",
                 iinfo->intr_code, iinfo->intr_vector);
        break;
    default:
        /* No interrupt */
        break;
    }

    /* Dump memory access */
    for (i = 0; i < iinfo->mem->len; i++) {
        log_meminfo_t *minfo = &g_array_index(iinfo->mem, log_meminfo_t, i);
        if (minfo->flags & LMI_LD) {
            emit_text_ldst(minfo, "Read");
        } else if (minfo->flags & LMI_ST) {
            emit_text_ldst(minfo, "Write");
        }
    }

    /* Dump register changes and side-effects */
    for (i = 0; i < iinfo->regs->len; i++) {
        log_reginfo_t *rinfo = &g_array_index(iinfo->regs, log_reginfo_t, i);
        emit_text_reg(rinfo);
    }

    /* Dump extra logged messages, if any */
    if (iinfo->txt_buffer->len > 0)
        qemu_log("%s", iinfo->txt_buffer->str);
}

/*
 * Emit text tracing start event.
 */
static void emit_text_start(CPUArchState *env, target_ulong pc)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (cpulog->loglevel == QEMU_LOG_INSTR_LOGLEVEL_USER) {
        qemu_log("[%u:%u] Requested user-mode only instruction logging "
                 "@ " TARGET_FMT_lx " \n",
                 env_cpu(env)->cpu_index, cpu_get_asid(env, pc), pc);
    } else {
        qemu_log("[%u:%u] Requested instruction logging @ " TARGET_FMT_lx " \n",
                 env_cpu(env)->cpu_index, cpu_get_asid(env, pc), pc);
    }
}

/*
 * Emit text tracing stop event.
 */
static void emit_text_stop(CPUArchState *env, target_ulong pc)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (cpulog->loglevel == QEMU_LOG_INSTR_LOGLEVEL_USER) {
        qemu_log("[%u:%u] Disabled user-mode only instruction logging "
                 "@ " TARGET_FMT_lx " \n",
                 env_cpu(env)->cpu_index, cpu_get_asid(env, pc), pc);
    } else {
        qemu_log("[%u:%u] Disabled instruction logging @ " TARGET_FMT_lx " \n",
                 env_cpu(env)->cpu_index, cpu_get_asid(env, pc), pc);
    }
}

/* CHERI trace V3 format emitters */

/*
 * Emit cvtrace trace trace header. This is a magic byte + string
 */
static void emit_cvtrace_header(CPUArchState *env)
{
    FILE *logfile = qemu_log_trylock();
    char buffer[sizeof(cheri_trace_entry_t)];

    buffer[0] = CTE_QEMU_VERSION;
    g_strlcpy(buffer + 1, CTE_QEMU_MAGIC, sizeof(buffer) - 2);
    fwrite(buffer, sizeof(buffer), 1, logfile);
    qemu_log_unlock(logfile);
}

/*
 * Emit cvtrace trace entry.
 * Note: this format is very MIPS-specific.
 */
static void emit_cvtrace_entry(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    FILE *logfile;
    cheri_trace_entry_t entry;
    static uint16_t cycles = 0; // TODO(am2419): this should be a per-cpu counter.
    uint32_t *insn = (uint32_t *)&iinfo->insn_bytes[0];

    entry.entry_type = CTE_NO_REG;
    entry.thread = (uint8_t)env_cpu(env)->cpu_index;
    entry.asid = (uint8_t)iinfo->asid;
    entry.pc = cpu_to_be64(iinfo->pc);
    entry.cycles = cpu_to_be16(cycles++);
    /*
     * TODO(am2419): The instruction bytes are alread in target byte-order, however
     * cheritrace does not currently expect this.
     */
    entry.inst = cpu_to_be32(*insn);
    switch (iinfo->flags & LI_FLAG_INTR_MASK) {
    case LI_FLAG_INTR_TRAP:
        entry.exception = (uint8_t)(iinfo->intr_code & 0xff);
        break;
    case LI_FLAG_INTR_ASYNC:
        entry.exception = 0;
        break;
    default:
        entry.exception = CTE_EXCEPTION_NONE;
        break;
    }

    if (iinfo->regs->len) {
        log_reginfo_t *rinfo = &g_array_index(iinfo->regs, log_reginfo_t, 0);
#ifndef TARGET_CHERI
        log_assert(!reginfo_is_cap(rinfo) && "Capability register access "
                   "without CHERI support");
#else
        if (reginfo_is_cap(rinfo)) {
            cap_register_t intcap;
            const cap_register_t *cr = &rinfo->cap;

            if (!reginfo_has_cap(rinfo)) {
                /* cvtrace expects a null capability in the integer case. */
                intcap = make_capability_from_int(env, rinfo->gpr);
                cr = &intcap;
            }
            uint64_t metadata = (((uint64_t)cr->cr_tag << 63) |
                                 ((uint64_t)cap_get_otype_signext(cr) << 32) |
                                 ((uint64_t)cap_get_all_perms(cr) << 1) |
                                 (uint64_t)(cap_is_unsealed(cr) ? 0 : 1));

            entry.entry_type = CTE_CAP;
            entry.val2 = cpu_to_be64(metadata);
            entry.val3 = cpu_to_be64(cap_get_cursor(cr));
            entry.val4 = cpu_to_be64(cap_get_base(cr));
            entry.val5 = cpu_to_be64(cap_get_length_sat(cr));
        } else
#endif
        {
            entry.entry_type = CTE_GPR;
            entry.val2 = cpu_to_be64(rinfo->gpr);
        }
    }

    if (iinfo->mem->len) {
        log_meminfo_t *minfo = &g_array_index(iinfo->mem, log_meminfo_t, 0);
#ifndef TARGET_CHERI
        log_assert((minfo->flags & LMI_CAP) == 0 && "Capability memory access "
                   "without CHERI support");
#endif
        entry.val1 = cpu_to_be64(minfo->addr);
        // Hack to avoid checking for GPR or CAP
        if (minfo->flags & LMI_LD)
            entry.entry_type += 1;
        else if (minfo->flags & LMI_ST)
            entry.entry_type += 2;
    }

    logfile = qemu_log_trylock();
    fwrite(&entry, sizeof(entry), 1, logfile);
    qemu_log_unlock(logfile);
}

static void emit_cvtrace_start(CPUArchState *env, target_ulong pc)
{
    // TODO(am2419) Emit an event for instruction logging start
}

static void emit_cvtrace_stop(CPUArchState *env, target_ulong pc)
{
    // TODO(am2419) Emit an event for instruction logging stop
}

/* ChampSim trace format emitters */

/*
 * Move RISC-V registers away from the numbers ChampSim gives a meaning to,
 * then map sp to ChampSim's stack pointer. ra (x1) already is
 * CHAMPSIM_REG_RETURN, and x0 stays 0, which ChampSim ignores.
 */
static uint8_t champsim_remap_reg(const qemu_log_reg_info *r)
{
    switch (r->type) {
    case LOG_REG_TYPE_GPR:
    case LOG_REG_TYPE_CAP:
        switch (r->reg_id) {
        case 2:
            return CHAMPSIM_REG_STACK_POINTER;
        case CHAMPSIM_REG_STACK_POINTER:
            return CHAMPSIM_REMAP_SP;
        case CHAMPSIM_REG_FLAGS:
            return CHAMPSIM_REMAP_FLAGS;
        case CHAMPSIM_REG_INSTRUCTION_POINTER:
            return CHAMPSIM_REMAP_IP;
        default:
            return r->reg_id;
        }
    case LOG_REG_TYPE_FPR:
        return r->reg_id + CHAMPSIM_FP_REG_BASE;
    default:
        return 0;
    }
}

static void champsim_fill_entry(cpu_log_instr_info_t *iinfo,
                                champsim_trace_entry_t *t)
{
    const uint8_t IP = CHAMPSIM_REG_INSTRUCTION_POINTER;
    int nsrc_mem = 0, ndst_mem = 0;

    t->ip = iinfo->pc;

    /*
     * Memory operands: loads are sources, stores destinations. An access
     * that crosses a cache line also names the second line.
     */
    for (int i = 0; i < iinfo->mem->len; i++) {
        log_meminfo_t *minfo = &g_array_index(iinfo->mem, log_meminfo_t, i);
        uint64_t addr = minfo->addr;
        uint64_t last = addr + memop_size(minfo->op) - 1;
        uint64_t line_end = last & ~(uint64_t)(CHAMPSIM_CACHE_LINE - 1);
        bool spans = (addr & ~(uint64_t)(CHAMPSIM_CACHE_LINE - 1)) != line_end;

        if (minfo->flags & LMI_LD) {
            if (nsrc_mem < CHAMPSIM_NUM_SRC) {
                t->source_memory[nsrc_mem++] = addr;
            }
            if (spans && nsrc_mem < CHAMPSIM_NUM_SRC) {
                t->source_memory[nsrc_mem++] = line_end;
            }
        } else if (minfo->flags & LMI_ST) {
            if (ndst_mem < CHAMPSIM_NUM_DST) {
                t->destination_memory[ndst_mem++] = addr;
            }
            if (spans && ndst_mem < CHAMPSIM_NUM_DST) {
                t->destination_memory[ndst_mem++] = line_end;
            }
        }
    }

    if (!iinfo->is_branch) {
        for (int i = 0; i < MIN(iinfo->num_src_regs, CHAMPSIM_NUM_SRC); i++) {
            t->source_registers[i] = champsim_remap_reg(&iinfo->src_regs[i]);
        }
        for (int i = 0; i < MIN(iinfo->num_dst_regs, CHAMPSIM_NUM_DST); i++) {
            t->destination_registers[i] =
                champsim_remap_reg(&iinfo->dst_regs[i]);
        }
        return;
    }

    /*
     * Branches: write the register pattern ChampSim classifies as this
     * branch type (see ooo_model_instr in ChampSim inc/instruction.h).
     * Only conditional branches can be not taken.
     */
    t->is_branch = 1;
    t->branch_taken = iinfo->branch_type == BRANCH_CONDITIONAL ?
                      iinfo->branch_taken : 1;
    t->destination_registers[0] = IP;
    switch (iinfo->branch_type) {
    case BRANCH_DIRECT_JUMP:
        break;
    case BRANCH_INDIRECT:
        t->source_registers[0] = champsim_remap_reg(&iinfo->src_regs[0]);
        break;
    case BRANCH_CONDITIONAL:
        t->source_registers[0] = IP;
        t->source_registers[1] = champsim_remap_reg(&iinfo->src_regs[0]);
        t->source_registers[2] = champsim_remap_reg(&iinfo->src_regs[1]);
        /*
         * REG_FLAGS marks this as a conditional branch even when it compares
         * ra or sp (which would otherwise look like a return or a stack
         * op). Nothing writes REG_FLAGS (x25 is remapped), so it adds no
         * dependency.
         */
        t->source_registers[3] = CHAMPSIM_REG_FLAGS;
        break;
    case BRANCH_DIRECT_CALL:
    case BRANCH_CJAL:
        t->destination_registers[1] = champsim_remap_reg(&iinfo->dst_regs[0]);
        t->source_registers[0] = IP;
        break;
    case BRANCH_INDIRECT_CALL:
    case BRANCH_CJALR:
        t->destination_registers[1] = champsim_remap_reg(&iinfo->dst_regs[0]);
        t->source_registers[0] = IP;
        t->source_registers[1] = champsim_remap_reg(&iinfo->src_regs[0]);
        break;
    case BRANCH_RETURN:
        t->source_registers[0] = CHAMPSIM_REG_RETURN;
        t->source_registers[1] = IP;
        break;
    default:
        /* BRANCH_OTHER: writes IP only, so read as a direct jump. */
        break;
    }
}

static void champsim_write(const void *entry, size_t size)
{
    FILE *logfile = qemu_log_trylock();

    /* NULL between SimPoint windows: the log file is closed. */
    if (logfile) {
        fwrite(entry, size, 1, logfile);
        qemu_log_unlock(logfile);
    }
}

static void emit_champsim_entry(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    champsim_trace_entry_t t = { 0 };

    champsim_fill_entry(iinfo, &t);
    champsim_write(&t, sizeof(t));
}

#ifdef TARGET_CHERI
static void champsim_fill_cap(const cap_register_t *cr, uint64_t *base,
                              uint64_t *length, uint64_t *offset,
                              uint32_t *perms, uint8_t *tag)
{
    *tag = cr->cr_tag;
    *base = cap_get_base(cr);
    *length = cap_get_length_sat(cr);
    *offset = cap_get_offset(cr);
    *perms = (uint32_t)cap_get_all_perms(cr);
}
#endif

static void emit_champsim_cheri_entry(CPUArchState *env,
                                      cpu_log_instr_info_t *iinfo)
{
    champsim_cheri_trace_entry_t t = { 0 };

    champsim_fill_entry(iinfo, &t.base);
    t.cap_op = CAP_OP_NONE;
#ifdef TARGET_CHERI
    if (iinfo->has_auth_cap) {
        champsim_fill_cap(&iinfo->auth_cap, &t.auth_base, &t.auth_length,
                          &t.auth_offset, &t.auth_perms, &t.auth_tag);
        t.cap_op |= CAP_OP_AUTH;
    }
    /* The first tagged capability loaded or stored */
    for (int i = 0; i < iinfo->mem->len; i++) {
        log_meminfo_t *minfo = &g_array_index(iinfo->mem, log_meminfo_t, i);

        if (meminfo_is_cap(minfo) && minfo->cap.cr_tag) {
            champsim_fill_cap(&minfo->cap, &t.cap_base, &t.cap_length,
                              &t.cap_offset, &t.cap_perms, &t.cap_tag);
            t.cap_op |= CAP_OP_TRANSFERRED;
            break;
        }
    }
#endif
    champsim_write(&t, sizeof(t));
}

static void emit_champsim_start(CPUArchState *env, target_ulong pc) {}
static void emit_champsim_stop(CPUArchState *env, target_ulong pc) {}

/* Core instruction logging implementation */

static inline void emit_start_event(CPUArchState *env, target_ulong pc)
{
    if ((get_cpu_log_state(env)->flags & QEMU_LOG_INSTR_FLAG_BUFFERED) == 0)
        trace_format->emit_start(env, pc);
}

static inline void emit_stop_event(CPUArchState *env, target_ulong pc)
{
    if ((get_cpu_log_state(env)->flags & QEMU_LOG_INSTR_FLAG_BUFFERED) == 0)
        trace_format->emit_stop(env, pc);
}

static inline void emit_entry_event(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (cpulog->flags & QEMU_LOG_INSTR_FLAG_BUFFERED) {
        cpulog->ring_head = (cpulog->ring_head + 1) % cpulog->instr_info->len;
        if (cpulog->ring_tail == cpulog->ring_head)
            cpulog->ring_tail = (cpulog->ring_tail + 1) % cpulog->instr_info->len;
    }
    else {
        trace_format->emit_entry(env, iinfo);
    }
}

/* Reset instruction info buffer for next instruction */
static void reset_log_buffer(cpu_log_instr_state_t *cpulog,
                             cpu_log_instr_info_t *iinfo)
{
    memset(&iinfo->cpu_log_iinfo_startzero, 0,
           ((char *)&iinfo->cpu_log_iinfo_endzero -
            (char *)&iinfo->cpu_log_iinfo_startzero));
    g_array_remove_range(iinfo->regs, 0, iinfo->regs->len);
    g_array_remove_range(iinfo->mem, 0, iinfo->mem->len);
    g_string_erase(iinfo->txt_buffer, 0, -1);
    cpulog->force_drop = false;
    cpulog->starting = false;
}


/*
 * SimPoint support (-simpoints, see qemu-options.hx).
 *
 * A SimPoint run starts at the SimPoint start instruction (slti zero, zero,
 * 0x3b, issued by "qtrace -s exec" in the guest) and goes through these
 * modes:
 *
 *  WAIT_START_PC  Every TB returns to the main loop (no chaining) and is
 *                 checked for start_pc before it runs.
 *  STEPPING       start_pc lies inside the next TB: run 1-instruction TBs
 *                 until the TB at start_pc is about to run.
 *  COUNTING       Count retired user-mode instructions without logging.
 *                 User-mode TBs subtract their instruction count from
 *                 qemu_simpoint_countdown at entry and exit to the main
 *                 loop instead when it would go negative (see translator.c
 *                 and qemu_simpoint_handle_countdown_exit()), so the next
 *                 window starts on the exact instruction. TB chaining stays
 *                 on. With bbv=FILE, TBs also add their count to a per-TB
 *                 counter cell and one BBV is written per interval.
 *  TRACING        Inside a window: user-mode logging is on and each
 *                 committed instruction is counted and written to
 *                 simpoint_<i>.trace.
 *
 * Counts are of retired user-mode instructions: an instruction that raises
 * a synchronous exception is neither counted nor traced (its retry is).
 * After the last window QEMU shuts down. The state below is global and
 * updated without locking: SimPoint runs need -smp 1.
 */
typedef enum {
    SIMPOINT_MODE_INACTIVE = 0,
    SIMPOINT_MODE_WAIT_START_PC,
    SIMPOINT_MODE_STEPPING_TO_START,
    SIMPOINT_MODE_COUNTING,
    SIMPOINT_MODE_TRACING,
} simpoint_mode_t;

typedef struct {
    simpoint_mode_t mode;
    /* Retired user instructions since start_pc (not live while COUNTING) */
    uint64_t instr_count;
    int current_idx;        /* window being traced, -1 if none */
    bool in_warmup;
    bool stop;              /* all windows done */
    bool file_open;
    /*
     * COUNTING: the instruction count at which countdown +
     * countdown_overflow reaches zero, so the current count is
     * next_stop - countdown - countdown_overflow.
     */
    uint64_t next_stop;
    uint64_t countdown_overflow;
    /*
     * filter=process: page-table root of the process that reached
     * start_pc (0 = not filtering), and whether it is switched out. While
     * paused nothing is counted or traced; in COUNTING mode the countdown is
     * parked in paused_remaining.
     */
    uint64_t program_root;
    bool paused;
    uint64_t paused_remaining;
    /* format=pc: executions so far of each listed PC (pc -> uint64_t) */
    GHashTable *pc_counts;
    uint64_t window_insns;  /* format=pc: instructions in the window */
    uint64_t windows_done;
} simpoint_state_t;

static simpoint_state_t sp_state = {
    .mode = SIMPOINT_MODE_INACTIVE,
    .current_idx = -1,
};

#define SPC (&qemu_simpoint_cfg)

int32_t qemu_simpoint_countdown = INT32_MAX;
uint64_t qemu_simpoint_bbv_mask;

static bool simpoint_pc_mode(void)
{
    return SPC->pcs != NULL;
}

static bool simpoint_bbv_mode(void)
{
    return SPC->bbv_path != NULL;
}

/* Interval or range windows (also BBV runs, which have no windows). */
static bool simpoint_window_mode(void)
{
    return SPC->starts != NULL;
}

static unsigned simpoint_num_windows(void)
{
    return simpoint_pc_mode() ? SPC->pcs->len : SPC->starts->len;
}

static uint64_t sp_start(int i)
{
    return g_array_index(SPC->starts, uint64_t, i);
}

static uint64_t sp_adjusted_start(int i)
{
    return g_array_index(SPC->adjusted_starts, uint64_t, i);
}

static uint64_t sp_end(int i)
{
    return g_array_index(SPC->ends, uint64_t, i);
}

#if defined(TARGET_CHERI) && defined(TARGET_RISCV64)
#include "cheri_tagmem.h"

/*
 * Pre-SimPoint capability snapshot (champsimcheri).
 *
 * A trace starts in the middle of the program, so the simulator's tag
 * memory starts empty. At the start of each window, write one
 * CAP_OP_PRESIMPOINT record for every tagged capability currently in the
 * running process's user memory: walk the user page table and, for each
 * mapped page with tags, decode its tagged granules. Each mapping is
 * reported at its own VA, so a physical page mapped twice appears under
 * both addresses.
 */
typedef struct {
    CPUState *cs;
    FILE *logfile;
    uint64_t pages;
    uint64_t tagged_pages;
    uint64_t caps;
} cap_snapshot_state_t;

static void cap_snapshot_page(void *opaque, target_ulong va, hwaddr pa)
{
    cap_snapshot_state_t *st = opaque;
    unsigned long tags[BITS_TO_LONGS((1 << TARGET_PAGE_BITS) / CHERI_CAP_SIZE)];
    uint8_t *host;

    st->pages++;
    if (!cheri_tag_read_phys_page(st->cs, pa, tags, &host)) {
        return;
    }
    st->tagged_pages++;
    for (int i = 0; i < (1 << TARGET_PAGE_BITS) / CHERI_CAP_SIZE; i++) {
        const uint8_t *granule = host + i * CHERI_CAP_SIZE;
        champsim_cheri_trace_entry_t t = { 0 };
        cap_register_t cr;

        if (!test_bit(i, tags)) {
            continue;
        }
        CAP_cc(decompress_mem)(ldq_p(granule +
                                             CHERI_MEM_OFFSET_METADATA),
                               ldq_p(granule + CHERI_MEM_OFFSET_CURSOR),
                               true, &cr);
        t.base.destination_memory[0] = va + i * CHERI_CAP_SIZE;
        champsim_fill_cap(&cr, &t.cap_base, &t.cap_length, &t.cap_offset,
                          &t.cap_perms, &t.cap_tag);
        t.cap_op = CAP_OP_PRESIMPOINT;
        if (st->logfile) {
            fwrite(&t, sizeof(t), 1, st->logfile);
        }
        st->caps++;
    }
}

static void simpoint_write_cap_snapshot(CPUArchState *env)
{
    cap_snapshot_state_t st = { .cs = env_cpu(env) };
    bool walked;

    if (get_field(env->satp, SATP64_MODE) == VM_1_10_MBARE) {
        /* Bare-metal guest: no user address space, nothing to snapshot. */
        warn_report("SimPoint: satp is Bare, so the pre-SimPoint capability "
                    "snapshot is empty");
        return;
    }
    st.logfile = qemu_log_trylock();
    WITH_RCU_READ_LOCK_GUARD() {
        walked = riscv_cpu_for_each_user_page(env, cap_snapshot_page, &st);
    }
    qemu_log_unlock(st.logfile);

    if (!walked) {
        /*
         * User code under CheriBSD always runs with paging on. A trace
         * without its capability header would look like "no tagged memory"
         * to the simulator, so stop rather than write one.
         */
        error_report("SimPoint: pre-SimPoint capability snapshot: user page "
                     "table not walkable (satp mode %u); stopping instead "
                     "of writing a trace without its capability header",
                     (unsigned)get_field(env->satp, SATP64_MODE));
        exit(1);
    }
    fprintf(stderr, "Pre-SimPoint capability snapshot: %" PRIu64
            " capabilities in %" PRIu64 " of %" PRIu64 " user pages\n",
            st.caps, st.tagged_pages, st.pages);
}
#else
static void simpoint_write_cap_snapshot(CPUArchState *env)
{
    warn_report_once("SimPoint: the pre-SimPoint capability snapshot is "
                     "only implemented for CHERI-RISC-V (RV64)");
}
#endif

static void global_loglevel_enable(void);
static void cpu_loglevel_switch(CPUArchState *env,
                                qemu_log_instr_loglevel_t level);

/* Write window @idx to simpoint_<idx>.trace (in the current directory). */
static void simpoint_open_trace(CPUArchState *env, int idx, bool is_warmup)
{
    g_autofree char *filename = g_strdup_printf("simpoint_%d.trace", idx);

    /*
     * Not qemu_set_log_filename_flags(): that re-runs the global
     * log-level switch, which would put every CPU in log level ALL.
     */
    global_loglevel_enable();
    qemu_log_switch_file(filename, &error_fatal);
    sp_state.file_open = true;
    fprintf(stderr, "Starting SimPoint %d (Warmup: %s), output: %s\n",
            idx, is_warmup ? "yes" : "no", filename);
    if (qemu_log_instr_format == QLI_FMT_CHAMPSIMCHERI) {
        simpoint_write_cap_snapshot(env);
    }
}

static void simpoint_close_trace(void)
{
    if (sp_state.file_open) {
        qemu_log_switch_file(NULL, NULL);
        sp_state.file_open = false;
    }
}

/* Window @current_idx ended. */
static void simpoint_end_window(void)
{
    fprintf(stderr, "Ending SimPoint %d\n", sp_state.current_idx);
    simpoint_close_trace();
    sp_state.in_warmup = false;
    sp_state.windows_done++;
    if (sp_state.windows_done >= simpoint_num_windows()) {
        sp_state.stop = true;
    }
    sp_state.current_idx = -1;
}

typedef struct {
    bool should_trace;
    bool is_warmup;
    int idx;
} interval_match_t;

/* The window (warmup included) containing instruction @count, if any. */
static interval_match_t find_active_interval(uint64_t count)
{
    interval_match_t m = { .should_trace = false, .idx = -1 };

    for (int i = 0; i < SPC->starts->len; i++) {
        if (count >= sp_adjusted_start(i) && count < sp_end(i)) {
            m.should_trace = true;
            m.idx = i;
            m.is_warmup = count < sp_start(i);
            break;
        }
    }
    return m;
}

/* One past the end of the last window (the shutdown point). */
static uint64_t simpoint_end_of_last_window(void)
{
    uint64_t last = 0;

    for (int i = 0; i < SPC->starts->len; i++) {
        last = MAX(last, sp_end(i));
    }
    return last;
}

/* Instructions left in the countdown (the parked value while paused). */
static uint64_t simpoint_countdown_remaining(void)
{
    if (sp_state.paused) {
        return sp_state.paused_remaining;
    }
    return (uint64_t)MAX(qatomic_read(&qemu_simpoint_countdown), 0) +
           sp_state.countdown_overflow;
}

/* Current user instruction count in COUNTING mode. */
static uint64_t simpoint_current_insn_count(void)
{
    return sp_state.next_stop - simpoint_countdown_remaining();
}

/*
 * Set the countdown to @remaining: up to INT32_MAX in the 32-bit counter,
 * the rest in countdown_overflow. While paused (filter=process, another
 * process is running) the value is parked instead and the live counter set
 * to INT32_MAX, so counting TBs run by other processes change nothing.
 */
static void simpoint_set_countdown(uint64_t remaining)
{
    int32_t chunk = remaining > INT32_MAX ? INT32_MAX : (int32_t)remaining;

    if (sp_state.paused) {
        sp_state.paused_remaining = remaining;
        sp_state.countdown_overflow = 0;
        qatomic_set(&qemu_simpoint_countdown, INT32_MAX);
        return;
    }
    sp_state.countdown_overflow = remaining - chunk;
    qatomic_set(&qemu_simpoint_countdown, chunk);
}

/* Subtract @n user instructions that ran without the inline check. */
static void simpoint_countdown_subtract(uint64_t n)
{
    uint64_t remaining = simpoint_countdown_remaining();

    simpoint_set_countdown(remaining > n ? remaining - n : 0);
}

static void simpoint_progress(const char *phase, uint64_t count)
{
    if (simpoint_bbv_mode() || simpoint_pc_mode()) {
        fprintf(stderr, "[simpoint] %-12s %" PRIu64 " insns (interval %"
                PRIu64 ")\n", phase, count, count / SPC->interval);
        return;
    }
    fprintf(stderr, "[simpoint] %-12s %" PRIu64 " insns (interval %" PRIu64
            " of %" PRIu64 ")\n", phase, count, count / SPC->interval,
            simpoint_end_of_last_window() / SPC->interval);
}

/* A traced window reports progress this many times. */
#define SIMPOINT_TRACE_PROGRESS_STEPS 10

/*
 * Built-in BBV collection (-simpoints bbv=FILE).
 *
 * Counting TBs add their instruction count to a per-TB counter cell in
 * generated code; the add is masked with qemu_simpoint_bbv_mask so it counts
 * nothing while not counting our program. The countdown stops exactly at
 * every interval boundary, where simpoint_bbv_dump() sums the cells by block
 * key, writes one vector and clears the counters. Interval k therefore
 * covers exactly the instructions of a SimPoint window at interval k in a
 * tracing run.
 *
 * bbvkey= selects the block key:
 *   start     the TB's first instruction (default)
 *   end       the TB's last instruction: a TB that starts mid-block (retry
 *             after a page fault) ends at the same branch as the full block
 *             and gets the same key
 *   startend  first and last instruction together
 *   all       writes all three: FILE (start), FILE.end, FILE.startend
 * Block ids are assigned when a block first appears in a written vector, new
 * blocks in PC order, so they don't depend on translation order or on blocks
 * only other processes ran.
 */
typedef struct {
    uint64_t weight;   /* instructions in the current interval (TB adds) */
    uint64_t start;    /* PC of the first instruction */
    uint64_t end;      /* PC of the last instruction */
} SimpointBBVCell;

typedef enum {
    BBV_KEY_START,
    BBV_KEY_END,
    BBV_KEY_STARTEND,
} SimpointBBVKey;

typedef struct {
    uint64_t key;
    uint64_t start, end;   /* first cell seen with this key (for .blocks) */
    uint64_t weight;
    uint32_t id;           /* 0 until first written */
} SimpointBBVBlock;

typedef struct {
    SimpointBBVKey kind;
    char *path;
    gzFile out;
    GHashTable *blocks;    /* key -> SimpointBBVBlock */
    uint32_t next_id;
} SimpointBBVOut;

static GPtrArray *bbv_cells;              /* SimpointBBVCell, never freed */
static SimpointBBVCell *bbv_translating;  /* cell of the TB being translated */
static SimpointBBVOut bbv_outs[3];
static int bbv_nouts;
static uint64_t bbv_intervals;

static bool simpoint_bbv_is_open(void)
{
    return bbv_nouts > 0 && bbv_outs[0].out;
}

uint64_t *qemu_simpoint_bbv_counter(uint64_t pc)
{
    SimpointBBVCell *c;

    bbv_translating = NULL;
    if (!simpoint_bbv_mode() || !bbv_cells) {
        return NULL;
    }
    c = g_new0(SimpointBBVCell, 1);
    c->start = c->end = pc;
    g_ptr_array_add(bbv_cells, c);
    bbv_translating = c;
    return &c->weight;
}

void *qemu_simpoint_bbv_tb_done(uint64_t last_pc)
{
    SimpointBBVCell *c = bbv_translating;

    bbv_translating = NULL;
    if (c) {
        c->end = last_pc;
    }
    return c;
}

static uint64_t simpoint_bbv_key(SimpointBBVKey kind, const SimpointBBVCell *c)
{
    switch (kind) {
    case BBV_KEY_START:
        return c->start;
    case BBV_KEY_END:
        return c->end;
    default:
        return (c->start * 0x9E3779B97F4A7C15ULL) ^ c->end;
    }
}

static gint simpoint_bbv_cmp_pc(gconstpointer a, gconstpointer b, gpointer data)
{
    const SimpointBBVBlock *x = *(SimpointBBVBlock *const *)a;
    const SimpointBBVBlock *y = *(SimpointBBVBlock *const *)b;
    SimpointBBVKey kind = GPOINTER_TO_INT(data);
    uint64_t xa = kind == BBV_KEY_END ? x->end : x->start;
    uint64_t ya = kind == BBV_KEY_END ? y->end : y->start;
    uint64_t xb = kind == BBV_KEY_END ? x->start : x->end;
    uint64_t yb = kind == BBV_KEY_END ? y->start : y->end;

    if (xa != ya) {
        return xa < ya ? -1 : 1;
    }
    return xb < yb ? -1 : xb > yb;
}

static gint simpoint_bbv_cmp_weight(gconstpointer a, gconstpointer b)
{
    const SimpointBBVBlock *x = *(SimpointBBVBlock *const *)a;
    const SimpointBBVBlock *y = *(SimpointBBVBlock *const *)b;

    if (x->weight != y->weight) {
        return x->weight > y->weight ? -1 : 1;
    }
    return x->id < y->id ? -1 : x->id > y->id;
}

static void simpoint_bbv_dump_one(SimpointBBVOut *o)
{
    g_autoptr(GPtrArray) used = g_ptr_array_new();
    g_autoptr(GPtrArray) fresh = g_ptr_array_new();
    GHashTableIter it;
    gpointer key, val;

    for (guint i = 0; i < bbv_cells->len; i++) {
        SimpointBBVCell *c = g_ptr_array_index(bbv_cells, i);
        uint64_t k;
        SimpointBBVBlock *b;

        if (!c->weight) {
            continue;
        }
        k = simpoint_bbv_key(o->kind, c);
        b = g_hash_table_lookup(o->blocks, &k);
        if (!b) {
            b = g_new0(SimpointBBVBlock, 1);
            b->key = k;
            b->start = c->start;
            b->end = c->end;
            g_hash_table_insert(o->blocks, &b->key, b);
        }
        b->weight += c->weight;
    }

    g_hash_table_iter_init(&it, o->blocks);
    while (g_hash_table_iter_next(&it, &key, &val)) {
        SimpointBBVBlock *b = val;

        if (b->weight) {
            g_ptr_array_add(used, b);
            if (!b->id) {
                g_ptr_array_add(fresh, b);
            }
        }
    }
    g_ptr_array_sort_with_data(fresh, simpoint_bbv_cmp_pc,
                               GINT_TO_POINTER(o->kind));
    for (guint i = 0; i < fresh->len; i++) {
        ((SimpointBBVBlock *)g_ptr_array_index(fresh, i))->id = ++o->next_id;
    }
    g_ptr_array_sort(used, simpoint_bbv_cmp_weight);

    gzputc(o->out, 'T');
    for (guint i = 0; i < used->len; i++) {
        SimpointBBVBlock *b = g_ptr_array_index(used, i);

        gzprintf(o->out, "%s:%u:%" PRIu64, i ? " " : "", b->id, b->weight);
        b->weight = 0;
    }
    gzputc(o->out, '\n');
    if ((bbv_intervals + 1) % 10 == 0) {
        gzflush(o->out, Z_SYNC_FLUSH);
    }
}

static void simpoint_bbv_clear_cells(void)
{
    for (guint i = 0; i < bbv_cells->len; i++) {
        ((SimpointBBVCell *)g_ptr_array_index(bbv_cells, i))->weight = 0;
    }
}

static void simpoint_bbv_dump(void)
{
    for (int i = 0; i < bbv_nouts; i++) {
        simpoint_bbv_dump_one(&bbv_outs[i]);
    }
    simpoint_bbv_clear_cells();
    bbv_intervals++;
}

/* Write the partial last interval and the block maps, close the outputs. */
static void simpoint_bbv_close(void)
{
    bool any = false;

    if (!simpoint_bbv_is_open()) {
        return;
    }
    qemu_simpoint_bbv_mask = 0;

    /*
     * The partial last interval is not a SimPoint vector, but it is written
     * to FILE.tail (same format) so whole-run block counts are exact.
     */
    for (guint i = 0; i < bbv_cells->len && !any; i++) {
        any = ((SimpointBBVCell *)g_ptr_array_index(bbv_cells, i))->weight;
    }
    for (int i = 0; any && i < bbv_nouts; i++) {
        SimpointBBVOut *o = &bbv_outs[i];
        g_autofree char *tail_path = g_strdup_printf("%s.tail", o->path);
        gzFile main_out = o->out;
        gzFile tail = gzopen(tail_path, "w");

        if (tail) {
            o->out = tail;
            simpoint_bbv_dump_one(o);
            gzclose(tail);
            o->out = main_out;
        }
    }
    simpoint_bbv_clear_cells();

    for (int i = 0; i < bbv_nouts; i++) {
        SimpointBBVOut *o = &bbv_outs[i];
        g_autofree char *map_path = g_strdup_printf("%s.blocks", o->path);
        FILE *map;
        GHashTableIter it;
        gpointer key, val;

        gzclose(o->out);
        o->out = NULL;
        map = fopen(map_path, "w");
        if (map) {
            g_hash_table_iter_init(&it, o->blocks);
            while (g_hash_table_iter_next(&it, &key, &val)) {
                SimpointBBVBlock *b = val;

                if (!b->id) {
                    continue;
                }
                if (o->kind == BBV_KEY_STARTEND) {
                    fprintf(map, "%u 0x%" PRIx64 " 0x%" PRIx64 "\n", b->id,
                            b->start, b->end);
                } else {
                    fprintf(map, "%u 0x%" PRIx64 "\n", b->id,
                            o->kind == BBV_KEY_END ? b->end : b->start);
                }
            }
            fclose(map);
        }
        fprintf(stderr, "SimPoint BBV: %" PRIu64 " intervals, %u blocks "
                "written to %s (partial last interval in %s.tail)\n",
                bbv_intervals, o->next_id, o->path, o->path);
    }
}

static void simpoint_bbv_add_out(SimpointBBVKey kind, const char *suffix)
{
    SimpointBBVOut *o = &bbv_outs[bbv_nouts++];

    o->kind = kind;
    g_free(o->path);
    o->path = g_strdup_printf("%s%s", SPC->bbv_path, suffix);
    if (!o->blocks) {
        o->blocks = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL,
                                          g_free);
    }
    g_hash_table_remove_all(o->blocks);
    o->next_id = 0;
    o->out = gzopen(o->path, "w");
    if (!o->out) {
        error_report("SimPoint BBV: cannot open %s", o->path);
        exit(1);
    }
}

static void simpoint_bbv_open(void)
{
    const char *k = SPC->bbv_key ? SPC->bbv_key : "start";

    if (simpoint_bbv_is_open()) {
        return;
    }
    if (!bbv_cells) {
        bbv_cells = g_ptr_array_new();
        atexit(simpoint_bbv_close);
    }
    bbv_intervals = 0;
    bbv_nouts = 0;
    if (!strcmp(k, "end")) {
        simpoint_bbv_add_out(BBV_KEY_END, "");
    } else if (!strcmp(k, "startend")) {
        simpoint_bbv_add_out(BBV_KEY_STARTEND, "");
    } else if (!strcmp(k, "all")) {
        simpoint_bbv_add_out(BBV_KEY_START, "");
        simpoint_bbv_add_out(BBV_KEY_END, ".end");
        simpoint_bbv_add_out(BBV_KEY_STARTEND, ".startend");
    } else {
        simpoint_bbv_add_out(BBV_KEY_START, "");
    }
}

/* The BBV adds are live exactly while counting our program. */
static void simpoint_bbv_update_mask(void)
{
    bool on = simpoint_bbv_mode() && simpoint_bbv_is_open() &&
              sp_state.mode == SIMPOINT_MODE_COUNTING && !sp_state.paused;

    qemu_simpoint_bbv_mask = on ? UINT64_MAX : 0;
}

/*
 * Set the countdown so execution stops at the next event after @count user
 * instructions: the next (warmup-adjusted) window start, the shutdown point
 * after the last window, or the next interval boundary (progress report,
 * BBV), whichever comes first. If @count is inside a window, stop at once.
 */
static void simpoint_schedule_next_stop(uint64_t count)
{
    uint64_t next_tick = (count / SPC->interval + 1) * SPC->interval;
    uint64_t target;

    if (simpoint_bbv_mode()) {
        target = next_tick;
    } else if (find_active_interval(count).should_trace) {
        target = count;
    } else {
        uint64_t last_end = simpoint_end_of_last_window();

        target = count > last_end ? count : last_end + 1;
        for (int i = 0; i < SPC->adjusted_starts->len; i++) {
            uint64_t adj = sp_adjusted_start(i);

            if (adj > count && adj < target) {
                target = adj;
            }
        }
        target = MIN(target, next_tick);
    }
    sp_state.next_stop = target;
    simpoint_set_countdown(target - count);
}

/*
 * All mode changes go through here so that CF_SIMPOINT_COUNTDOWN, and with
 * it the inline countdown, is on exactly while in COUNTING mode. The bit is
 * part of the TB lookup key, so TBs with and without the check never mix.
 */
static void simpoint_set_mode(CPUArchState *env, simpoint_mode_t mode)
{
    bool counting = mode == SIMPOINT_MODE_COUNTING && simpoint_window_mode();
    CPUState *cpu;

    if (sp_state.mode == SIMPOINT_MODE_COUNTING &&
        mode != SIMPOINT_MODE_COUNTING && simpoint_window_mode()) {
        sp_state.instr_count = simpoint_current_insn_count();
    }
    sp_state.mode = mode;

    if (counting) {
        simpoint_schedule_next_stop(sp_state.instr_count);
    } else {
        qatomic_set(&qemu_simpoint_countdown, INT32_MAX);
        sp_state.countdown_overflow = 0;
    }
    CPU_FOREACH(cpu) {
        if (counting) {
            cpu->tcg_cflags |= CF_SIMPOINT_COUNTDOWN;
        } else {
            cpu->tcg_cflags &= ~CF_SIMPOINT_COUNTDOWN;
        }
    }
    simpoint_bbv_update_mask();
}

/* Start tracing window @m (or the PC-based window scan). */
static void simpoint_start_tracing(CPUArchState *env, int idx, bool warmup)
{
    simpoint_set_mode(env, SIMPOINT_MODE_TRACING);
    if (idx >= 0) {
        simpoint_open_trace(env, idx, warmup);
    }
    sp_state.in_warmup = warmup;
    sp_state.current_idx = idx;
    global_loglevel_enable();
    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_USER);
}

/* All windows done: report and shut down. */
static void simpoint_finish(CPUArchState *env, uint64_t count)
{
    sp_state.stop = true;
    simpoint_set_mode(env, SIMPOINT_MODE_INACTIVE);
    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
    fprintf(stderr, "SimPoint tracing complete at %" PRIu64
            " instructions. Shutting down\n", count);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

/*
 * Set while do_cpu_loglevel_switch() commits the instruction that was
 * pending when user-only logging was paused. That instruction executed in
 * user mode, but by the time the deferred commit runs the CPU has already
 * trapped, so cpu_in_user_mode() says otherwise.
 */
static bool sp_deferred_user_commit;

/* Did the instruction being committed execute in user mode? */
static bool simpoint_commit_is_user(CPUArchState *env)
{
    return sp_deferred_user_commit || cpu_in_user_mode(env);
}

/*
 * Did the instruction pending commit fail to retire because of a
 * synchronous exception? Such an instruction is neither counted nor traced
 * (its retry is). Instruction-fetch faults are raised before the next
 * instruction starts, so the pending instruction (the last one of the
 * previous TB) did complete. ecall and ebreak do not retire either.
 * Interrupts are only taken between instructions.
 */
static bool simpoint_pending_insn_faulted(cpu_log_instr_info_t *iinfo)
{
    if (!(iinfo->flags & LI_FLAG_INTR_TRAP)) {
        return false;
    }
#ifdef TARGET_RISCV
    switch (iinfo->intr_code) {
    case RISCV_EXCP_INST_ACCESS_FAULT:
    case RISCV_EXCP_INST_PAGE_FAULT:
    case RISCV_EXCP_INST_GUEST_PAGE_FAULT:
        return false;
    }
#endif
    return true;
}

/* Interval / range windows: count, switch windows; true = emit it. */
static bool handle_interval_simpoints(CPUArchState *env)
{
    interval_match_t m;

    if (!simpoint_commit_is_user(env)) {
        return false;
    }
    m = find_active_interval(sp_state.instr_count);
    sp_state.instr_count++;

    if (m.should_trace) {
        if (sp_state.current_idx < 0) {
            simpoint_open_trace(env, m.idx, m.is_warmup);
            sp_state.current_idx = m.idx;
            sp_state.in_warmup = m.is_warmup;
        } else if (m.idx != sp_state.current_idx) {
            /* Adjacent windows (warmup can start right at the last end) */
            fprintf(stderr, "Switching from SimPoint %d to %d (Warmup: %s)\n",
                    sp_state.current_idx, m.idx, m.is_warmup ? "yes" : "no");
            simpoint_end_window();
            sp_state.stop = false;
            simpoint_open_trace(env, m.idx, m.is_warmup);
            sp_state.current_idx = m.idx;
            sp_state.in_warmup = m.is_warmup;
        } else if (sp_state.in_warmup && !m.is_warmup) {
            fprintf(stderr, "Ending Warmup for SimPoint %d\n", m.idx);
            sp_state.in_warmup = false;
        }

        /* Progress through the traced window (warmup included) */
        {
            uint64_t adj = sp_adjusted_start(m.idx);
            uint64_t len = sp_end(m.idx) - adj;
            uint64_t step = MAX(len / SIMPOINT_TRACE_PROGRESS_STEPS, 1);
            uint64_t done = sp_state.instr_count - adj;

            if (done % step == 0 && done < len) {
                char phase[32];

                snprintf(phase, sizeof(phase), "%s sp%d %2" PRIu64 "%%",
                         m.is_warmup ? "warmup" : "trace", m.idx,
                         done * 100 / len);
                simpoint_progress(phase, sp_state.instr_count);
            }
        }
        return true;
    }

    if (sp_state.current_idx >= 0) {
        /* This instruction is the first one past the window. */
        int finished = sp_state.current_idx;

        simpoint_end_window();
        if (sp_state.stop ||
            sp_state.instr_count > simpoint_end_of_last_window()) {
            simpoint_finish(env, sp_state.instr_count - 1);
        } else {
            simpoint_set_mode(env, SIMPOINT_MODE_COUNTING);
            cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
            fprintf(stderr, "SimPoint %d ended, counting at %" PRIu64 "\n",
                    finished, sp_state.instr_count - 1);
        }
    }
    return false;
}

/*
 * format=pc: logging stays on from start_pc and every committed user
 * instruction is checked; window i starts at the execution of PC i after it
 * has executed COUNT i times, and lasts interval instructions.
 */
static bool handle_pc_simpoints(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    uint64_t *count;
    uint64_t seen;

    if (!simpoint_commit_is_user(env)) {
        return false;
    }
    sp_state.instr_count++;

    /*
     * COUNT in the file is how many times PC had executed before the window
     * starts (0-based, as the fork's pc_counter plugin writes it), counting
     * executions inside earlier windows too.
     */
    count = g_hash_table_lookup(sp_state.pc_counts,
                                GSIZE_TO_POINTER((gsize)iinfo->pc));
    seen = count ? (*count)++ : 0;

    if (sp_state.current_idx >= 0) {
        if (++sp_state.window_insns <= SPC->interval) {
            return true;
        }
        simpoint_end_window();
        if (sp_state.stop) {
            simpoint_finish(env, sp_state.instr_count - 1);
            return false;
        }
    }

    if (!count) {
        return false;
    }
    for (int i = 0; i < SPC->pcs->len; i++) {
        simpoint_pc_entry_t *e = &g_array_index(SPC->pcs,
                                                simpoint_pc_entry_t, i);

        if (e->pc == iinfo->pc && e->execution_count == seen) {
            simpoint_open_trace(env, i, false);
            sp_state.current_idx = i;
            sp_state.window_insns = 1;
            break;
        }
    }
    return sp_state.current_idx >= 0;
}

/*
 * SimPoint handling of a committed instruction. Returns true if it must be
 * written to the trace.
 */
static bool simpoint_commit(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    switch (sp_state.mode) {
    case SIMPOINT_MODE_COUNTING:
        /*
         * A logging TB still running just after a window ended, before the
         * log-level switch takes effect. These instructions did execute and
         * such TBs carry no inline countdown, so count them here.
         */
        if (simpoint_commit_is_user(env)) {
            simpoint_countdown_subtract(1);
        }
        return false;
    case SIMPOINT_MODE_TRACING:
        if (sp_state.paused) {
            return false;
        }
        return simpoint_pc_mode() ? handle_pc_simpoints(env, iinfo)
                                  : handle_interval_simpoints(env);
    default:
        return false;
    }
}

/* Emit an entry, honouring -dfilter (instruction PC or any data address). */
static void emit_with_dfilter(CPUArchState *env, cpu_log_instr_info_t *iinfo)
{
    if (!debug_regions) {
        emit_entry_event(env, iinfo);
        return;
    }
    for (int i = 0; i < debug_regions->len; i++) {
        Range *range = &g_array_index(debug_regions, Range, i);

        if (range_contains(range, iinfo->pc)) {
            emit_entry_event(env, iinfo);
            return;
        }
        for (int j = 0; j < iinfo->mem->len; j++) {
            log_meminfo_t *minfo = &g_array_index(iinfo->mem, log_meminfo_t, j);

            if (range_contains(range, minfo->addr)) {
                emit_entry_event(env, iinfo);
                return;
            }
        }
    }
}

/* Common instruction commit implementation */
static void do_instr_commit(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    bool simpoint_run = sp_state.mode != SIMPOINT_MODE_INACTIVE;

    log_assert(cpulog != NULL && "Invalid log state");
    log_assert(iinfo != NULL && "Invalid log buffer");

    if (cpulog->force_drop)
        return;

    if (cpulog->starting) {
        cpulog->starting = false;
        emit_start_event(env, cpu_get_recent_pc(env));
        return;
    }

    /*
     * Never write a record for an instruction whose PC was not captured:
     * a logging TB still calls the commit helper after logging was switched
     * off underneath it, and the per-instruction helpers then recorded
     * nothing. In the ChampSim formats such a record would be all zeros,
     * and a SimPoint window would count it.
     */
    if (iinfo->pc == 0 && iinfo->insn_size == 0 &&
        (simpoint_run || qemu_log_instr_format == QLI_FMT_CHAMPSIM ||
         qemu_log_instr_format == QLI_FMT_CHAMPSIMCHERI)) {
        return;
    }

    if (simpoint_run || sp_state.stop) {
        if (sp_state.stop || !simpoint_commit(env, iinfo) ||
            !sp_state.file_open) {
            return;
        }
    }
    emit_with_dfilter(env, iinfo);
}

/*
 * Perform the actual work to change per-CPU log level.
 * This runs in the CPU exclusive context.
 *
 * Note:
 * If we start logging, we delay emitting the start event until the next commit.
 * This is because on the path from the exclusive context to the translation
 * loop we may get an interrupt/exception causing a switch in CPU mode, causing
 * to stop logging. This would result in a pointless start/stop sequence with
 * no instructions executed in beteween.
 */
static void do_cpu_loglevel_switch(CPUState *cpu, run_on_cpu_data data)
{
    CPUArchState *env = cpu_env(cpu);
    tcg_debug_assert(env != NULL && "Called to early?");
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    qemu_log_instr_loglevel_t prev_level = cpulog->loglevel;
    bool prev_level_active = cpulog->loglevel_active;
    qemu_log_instr_loglevel_t next_level = data.host_int;
    bool next_level_active = 0;

    /* Decide whether we have to pause/resume logging */
    switch (next_level) {
    case QEMU_LOG_INSTR_LOGLEVEL_NONE:
        next_level_active = false;
        break;
    case QEMU_LOG_INSTR_LOGLEVEL_ALL:
        next_level_active = true;
        break;
    case QEMU_LOG_INSTR_LOGLEVEL_USER:
        /*
         * Assume iinfo holds the mode switch that caused cpu_loglevel_switch
         * to be called
         */
        if (iinfo->flags & LI_FLAG_MODE_SWITCH)
            next_level_active = (iinfo->next_cpu_mode == QEMU_LOG_INSTR_CPU_USER);
        else
            next_level_active = cpu_in_user_mode(env);
        break;
    default:
        log_assert(false && "Invalid cpu instruction log level");
        warn_report("Invalid cpu %d instruction log level\r",
                    cpu->cpu_index);
    }

    /* Update level */
    cpulog->loglevel = next_level;
    cpulog->loglevel_active = next_level_active;

    /* Check if this was a no-op */
    if (next_level == prev_level && prev_level_active == next_level_active)
        return;

    /* Emit start/stop events */
    if (prev_level_active) {
        if (cpulog->starting) {
            /*
             * Nothing logged since the last start. reset_log_buffer() clears
             * 'starting'; keep it if logging stays active, or the first
             * commit would log an empty entry.
             */
            reset_log_buffer(cpulog, iinfo);
            cpulog->starting = next_level_active;
            goto update_cflags;
        }
        if (sp_state.mode != SIMPOINT_MODE_INACTIVE &&
            simpoint_pending_insn_faulted(iinfo)) {
            /*
             * The pending instruction raised an exception and did not
             * retire (page fault, CHERI fault, illegal instruction, ecall,
             * ...): a SimPoint run neither counts nor traces it.
             */
        } else {
            /*
             * With user-only logging, an active log level means the pending
             * instruction ran in user mode, even though we are switching
             * away from it now.
             */
            sp_deferred_user_commit =
                prev_level == QEMU_LOG_INSTR_LOGLEVEL_USER;
            do_instr_commit(env);
            sp_deferred_user_commit = false;
        }
        emit_stop_event(env, cpu_get_recent_pc(env));
        /* Instruction commit may have advanced to the next iinfo buffer slot */
        iinfo = get_cpu_log_instr_info(env);
        reset_log_buffer(cpulog, iinfo);
    }
    if (next_level_active) {
        cpulog->starting = true;
    }

update_cflags:
    /*
     * This function is called when tcg generates code for a dummy slti
     * instruction that changes the log level (or when qemu is started).
     * The generated code terminates the current TB. CF_LOG_INSTR is part
     * of the TB lookup key: set it for all following TBs, and in a pending
     * request for the next TB's flags.
     */
    if (next_level_active) {
        cpu->tcg_cflags |= CF_LOG_INSTR;
        if (cpu->cflags_next_tb != -1) {
            cpu->cflags_next_tb |= CF_LOG_INSTR;
        }
    } else {
        cpu->tcg_cflags &= ~CF_LOG_INSTR;
        if (cpu->cflags_next_tb != -1) {
            cpu->cflags_next_tb &= ~CF_LOG_INSTR;
        }
    }
}

static void cpu_loglevel_switch(CPUArchState *env,
    qemu_log_instr_loglevel_t level)
{
    async_safe_run_on_cpu(env_cpu(env), do_cpu_loglevel_switch,
        RUN_ON_CPU_HOST_INT(level));
}

/* Start global logging flag if it was disabled */
static void global_loglevel_enable(void)
{
    if (!qemu_loglevel_mask(CPU_LOG_INSTR))
        qemu_set_log_internal(NULL, false, qemu_loglevel | CPU_LOG_INSTR, NULL);
}

/*
 * Handle global logging switch, triggered by the qemu monitor or
 * other external events.
 * This runs in the CPU exclusive context.
 */
static void do_global_loglevel_switch(CPUState *cpu, run_on_cpu_data data)
{
    qemu_log_instr_loglevel_t level = data.host_int;

    if (level != QEMU_LOG_INSTR_LOGLEVEL_NONE)
        global_loglevel_enable();
    /*
     * TODO(am2419): To do things cleanly, we should clear the CPU_LOG_INSTR
     * flag when stopping, however to do this we would need to keep track
     * of the number of CPUs that we have disabled so far, so that we only
     * clear the flag on the last CPU.
     * qemu_set_log_internal(qemu_loglevel & (~CPU_LOG_INSTR));
     */
    do_cpu_loglevel_switch(cpu, RUN_ON_CPU_HOST_INT(level));
}

/*
 * Interface for the monitor to start and stop tracing on all CPUs.
 * Note: It is critical that when stopping we delay the stop until
 * all the CPUs have exited their TCG exec loop. This will happen when
 * the current TB is finished. If we clear the global flag immediately
 * we will end up emitting stale instructions.
 */
int qemu_log_instr_global_switch(int log_flags)
{
    CPUState *cpu;
    qemu_log_instr_loglevel_t level;

    if (log_flags & CPU_LOG_INSTR_U) {
        level = QEMU_LOG_INSTR_LOGLEVEL_USER;
        log_flags |= CPU_LOG_INSTR;
    } else if (log_flags & CPU_LOG_INSTR) {
        level = QEMU_LOG_INSTR_LOGLEVEL_ALL;
    } else {
        level = QEMU_LOG_INSTR_LOGLEVEL_NONE;
    }

    CPU_FOREACH(cpu) {
        async_safe_run_on_cpu(cpu, do_global_loglevel_switch,
            RUN_ON_CPU_HOST_INT(level));
    }

    return log_flags;
}

/*
 * Initialize instruction info entry from the ring buffer.
 */
static void qemu_log_instr_info_init(cpu_log_instr_info_t *iinfo)
{
    if (iinfo->txt_buffer == NULL)
        iinfo->txt_buffer = g_string_new(NULL);
    if (iinfo->regs == NULL)
        iinfo->regs = g_array_new(false, true, sizeof(log_reginfo_t));
    if (iinfo->mem == NULL)
        iinfo->mem = g_array_new(false, true, sizeof(log_meminfo_t));
}

/*
 * Clear an instruction info entry from the ring buffer.
 */
static void qemu_log_instr_info_destroy(gpointer data)
{
    cpu_log_instr_info_t *iinfo = data;

    g_string_free(iinfo->txt_buffer, TRUE);
    g_array_free(iinfo->regs, TRUE);
    g_array_free(iinfo->mem, TRUE);
}

/*
 * This must be called upon cpu creation.
 * Initializes the per-CPU logging state and data structures.
 *
 * Currently the instruction info ring buffer size is fixed and can not
 * be changed at runtime.
 */
void qemu_log_instr_init(CPUState *cpu)
{
    cpu_log_instr_state_t *cpulog = &cpu->log_state;
    GArray *iinfo_ring = g_array_sized_new(FALSE, TRUE,
        sizeof(cpu_log_instr_info_t), reset_entry_buffer_size);
    cpu_log_instr_info_t *iinfo = NULL;
    int i;

    g_array_set_size(iinfo_ring, reset_entry_buffer_size);
    g_array_set_clear_func(iinfo_ring, qemu_log_instr_info_destroy);

    for (i = 0; i < iinfo_ring->len; i++) {
        iinfo = &g_array_index(iinfo_ring, cpu_log_instr_info_t, i);
        qemu_log_instr_info_init(iinfo);
    }

    cpulog->loglevel = QEMU_LOG_INSTR_LOGLEVEL_NONE;
    cpulog->loglevel_active = false;
    cpulog->instr_info = iinfo_ring;
    cpulog->ring_head = 0;
    cpulog->ring_tail = 0;
    reset_log_buffer(cpulog, iinfo);

    // Make sure we are using the correct trace format.
    if (trace_format == NULL) {
        trace_format = &trace_formats[qemu_log_instr_format];
        // Only emit header on first init
        if (trace_format->emit_header)
            trace_format->emit_header(cpu_env(cpu));
    }

    /* If we are starting with instruction logging enabled, switch it on now */
    if (qemu_loglevel_mask(CPU_LOG_INSTR_U))
        do_cpu_loglevel_switch(
            cpu, RUN_ON_CPU_HOST_INT(QEMU_LOG_INSTR_LOGLEVEL_USER));
    else if (qemu_loglevel_mask(CPU_LOG_INSTR))
        do_cpu_loglevel_switch(cpu,
            RUN_ON_CPU_HOST_INT(QEMU_LOG_INSTR_LOGLEVEL_ALL));
}

static void
do_log_buffer_resize(CPUState *cpu, run_on_cpu_data data)
{
    unsigned long new_size = data.host_ulong;
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(cpu_env(cpu));
    cpu_log_instr_info_t *iinfo;
    int i;

    g_array_set_size(cpulog->instr_info, new_size);
    cpulog->ring_head = 0;
    cpulog->ring_tail = 0;
    for (i = 0; i < cpulog->instr_info->len; i++) {
        /*
         * Clear and reinitialize all the entries,
         * a bit overkill but should not be a frequent operation.
         */
        iinfo = &g_array_index(cpulog->instr_info, cpu_log_instr_info_t, i);
        qemu_log_instr_info_init(iinfo);
        reset_log_buffer(cpulog, iinfo);
    }
}

void qemu_log_instr_set_buffer_size(unsigned long new_size)
{
    CPUState *cpu;

    if (new_size < MIN_ENTRY_BUFFER_SIZE) {
        warn_report("New trace entry buffer size is too small < %zu, ignored.\n",
                    (size_t)MIN_ENTRY_BUFFER_SIZE);
        return;
    }

    /* Set this in case this is called from qemu option parsing */
    reset_entry_buffer_size = new_size;
    CPU_FOREACH(cpu) {
        async_safe_run_on_cpu(cpu, do_log_buffer_resize,
            RUN_ON_CPU_HOST_ULONG(new_size));
    }
}

/*
 * Check whether instruction logging is enabled on this CPU.
 */
bool qemu_log_instr_check_enabled(CPUArchState *env)
{
    return (qemu_loglevel_mask(CPU_LOG_INSTR) &&
            get_cpu_log_state(env)->loglevel_active);
}

/*
 * Record a change in CPU mode.
 * Any instruction calling this should exit the TB.
 * This will also trigger pause and resume of user-only logging activity.
 *
 * We flush the TCG buffer when we have to change logging level, this
 * will cause an exit from the cpu_exec() loop, the bulk of the log level
 * switching is performed in exclusive context during the TCG flush
 * initiated here.
 */
void qemu_log_instr_mode_switch(CPUArchState *env,
    qemu_log_instr_cpu_mode_t mode, target_ulong pc)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    log_assert(cpulog != NULL && "Invalid log state");
    log_assert(iinfo != NULL && "Invalid log info");

    iinfo->flags |= LI_FLAG_MODE_SWITCH;
    iinfo->next_cpu_mode = mode;

    /* If we are not logging in user-only mode, bail */
    if (!qemu_loglevel_mask(CPU_LOG_INSTR) ||
        cpulog->loglevel != QEMU_LOG_INSTR_LOGLEVEL_USER)
        return;

    /* Check if we are switching to an interesting mode */
    if ((mode == QEMU_LOG_INSTR_CPU_USER) != cpulog->loglevel_active) {
        cpu_loglevel_switch(env, cpulog->loglevel);
    }
}

void qemu_log_instr_drop(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    log_assert(cpulog != NULL && "Invalid log state");

    cpulog->force_drop = true;
}

void qemu_log_instr_commit(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    log_assert(cpulog != NULL && "Invalid log state");
    log_assert(iinfo != NULL && "Invalid log info");

    do_instr_commit(env);
    /* commit may have advanced to the next iinfo buffer slot */
    iinfo = get_cpu_log_instr_info(env);
    reset_log_buffer(cpulog, iinfo);
}

void qemu_log_instr_reg(CPUArchState *env, const char *reg_name,
                        target_ulong value, uint32_t index, uint32_t type)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    log_reginfo_t r;

    r.flags = type;
    r.index = index;
    r.name = reg_name;
    r.gpr = value;
    g_array_append_val(iinfo->regs, r);
}

void helper_qemu_log_instr_reg(CPUArchState *env, const void *reg_name,
                               target_ulong value, uint32_t index,
                               uint32_t type)
{
    if (qemu_log_instr_check_enabled(env))
        qemu_log_instr_reg(env, (const char *)reg_name, value, index, type);
}

#ifdef TARGET_CHERI
void qemu_log_instr_cap(CPUArchState *env, const char *reg_name,
                        const cap_register_t *cr, uint32_t index, uint32_t type)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    log_reginfo_t r;

    r.flags = type | LRI_CAP_REG | LRI_HOLDS_CAP;
    r.index = index;
    r.name = reg_name;
    r.cap = *cr;
    g_array_append_val(iinfo->regs, r);
}

void helper_qemu_log_instr_cap(CPUArchState *env, const void *reg_name,
                               const void *cr, uint32_t index, uint32_t type)
{
    if (qemu_log_instr_check_enabled(env))
        qemu_log_instr_cap(env, reg_name, cr, index, type);
}

void qemu_log_instr_cap_int(CPUArchState *env, const char *reg_name,
                            target_ulong value, uint32_t index, uint32_t type)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    log_reginfo_t r;

    r.flags = LRI_CAP_REG | type;
    r.index = index;
    r.name = reg_name;
    r.gpr = value;
    g_array_append_val(iinfo->regs, r);
}
#endif

static inline void qemu_log_instr_mem_int(CPUArchState *env, target_ulong addr,
                                          int flags, MemOpIdx oi,
                                          target_ulong value)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    log_meminfo_t m;

    m.flags = flags;
    m.op = get_memop(oi);
    m.addr = addr;
    m.value = value;
    g_array_append_val(iinfo->mem, m);
}

#ifdef TARGET_CHERI
/*
 * Note: logging the value here may be redundant as the capability is
 * generally loaded to a register and we get the value in the reginfo
 * as well. Need to think whether there is value to keep logging what
 * was loaded directly.
 */
static inline void qemu_log_instr_mem_cap(
    CPUArchState *env, target_ulong addr, int flags,
    const cap_register_t *value)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    log_meminfo_t m;

    m.flags = flags;
    /* A whole capability, so the ChampSim formats see its full extent. */
    m.op = CHERI_CAP_SIZE == 16 ? MO_128 : MO_64;
    m.addr = addr;
    m.cap = *value;
    g_array_append_val(iinfo->mem, m);
}

void qemu_log_instr_ld_cap(CPUArchState *env, target_ulong addr,
                           const cap_register_t *value)
{
    qemu_log_instr_mem_cap(env, addr, LMI_LD | LMI_CAP, value);
}
void qemu_log_instr_st_cap(CPUArchState *env, target_ulong addr,
                           const cap_register_t *value)
{
    qemu_log_instr_mem_cap(env, addr, LMI_ST | LMI_CAP, value);
}

void qemu_log_instr_mem_auth_cap(CPUArchState *env,
                                 const cap_register_t *auth, uint32_t regnum)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    iinfo->has_auth_cap = true;
    iinfo->auth_cap = *auth;
    iinfo->auth_cap_regnum = regnum;
}
#endif

void qemu_log_instr_drop_last_mem(CPUArchState *env)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    if (iinfo->mem->len > 0) {
        g_array_set_size(iinfo->mem, iinfo->mem->len - 1);
    }
}

void qemu_log_instr_operands(CPUArchState *env, uint64_t ops)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    unsigned branch = (ops >> QLI_OPS_BRANCH_SHIFT) & 0xff;

    iinfo->num_src_regs = 0;
    iinfo->num_dst_regs = 0;
    for (int i = 0; i < QLI_OPS_NUM_SRC; i++) {
        uint8_t b = ops >> QLI_OPS_SRC_SHIFT(i);

        if (b) {
            qemu_log_reg_info *r = &iinfo->src_regs[iinfo->num_src_regs++];
            r->type = QLI_OP_REG_TYPE(b);
            r->reg_id = QLI_OP_REG_NUM(b);
        }
    }
    for (int i = 0; i < QLI_OPS_NUM_DST; i++) {
        uint8_t b = ops >> QLI_OPS_DST_SHIFT(i);

        if (b) {
            qemu_log_reg_info *r = &iinfo->dst_regs[iinfo->num_dst_regs++];
            r->type = QLI_OP_REG_TYPE(b);
            r->reg_id = QLI_OP_REG_NUM(b);
        }
    }
    if (branch) {
        iinfo->is_branch = 1;
        iinfo->branch_type = branch - 1;
        iinfo->branch_taken = 0;
    } else {
        iinfo->is_branch = 0;
        iinfo->branch_type = NOT_BRANCH;
    }
}

void qemu_log_instr_branch_taken(CPUArchState *env)
{
    get_cpu_log_instr_info(env)->branch_taken = 1;
}

void qemu_log_instr(CPUArchState *env, target_ulong pc, const char *insn,
                    uint32_t size)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    iinfo->pc = pc;
    iinfo->insn_size = size;
    memcpy(iinfo->insn_bytes, insn, size);
}

void qemu_log_instr_asid(CPUArchState *env, uint16_t asid)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    iinfo->asid = asid;
}

void qemu_log_instr_exception(CPUArchState *env, uint32_t code,
                              target_ulong vector, target_ulong faultaddr)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    iinfo->flags |= LI_FLAG_INTR_TRAP;
    iinfo->intr_code = code;
    iinfo->intr_vector = vector;
    iinfo->intr_faultaddr = faultaddr;
}

void qemu_log_instr_interrupt(CPUArchState *env, uint32_t code,
                              target_ulong vector)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    iinfo->flags |= LI_FLAG_INTR_ASYNC;
    iinfo->intr_code = code;
    iinfo->intr_vector = vector;
}

void qemu_log_instr_evt(CPUArchState *env, uint16_t fn, target_ulong arg0,
                         target_ulong arg1, target_ulong arg2,
                         target_ulong arg3)
{
    /* iinfo->cv_buffer.entry_type = CVT_EVT; */
    /* iinfo->cv_buffer.val5 = fn; */
    /* iinfo->cv_buffer.val1 = arg0; */
    /* iinfo->cv_buffer.val2 = arg1; */
    /* iinfo->cv_buffer.val3 = arg2; */
    /* iinfo->cv_buffer.val4 = arg3; */
}

void qemu_log_instr_extra(CPUArchState *env, const char *msg, ...)
{
    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);
    va_list va;

    va_start(va, msg);
    g_string_append_vprintf(iinfo->txt_buffer, msg, va);
    va_end(va);
}

/*
 *  A printf that takes an array of argments unioned of all possible argument
 * types. Because we cant edit a VA_LIST, and we don't want the exponential blow
 * up of handling all combinations of types, we will bounce individual string
 * sections split in the fmt string to another buffer, then switch on all
 * possible types.
 */
static void g_string_append_printf_union_args(GString *string, const char *fmt,
                                              qemu_log_arg_t *args)
{

/* So Clang will not complain about the non-literal format. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#pragma GCC diagnostic ignored "-Wformat-security"

    char bounce_buf[256];

    size_t i = 0;
    bool format = false;
    char c;
    bool is_short = false, is_long = false, is_long_long = false;
    while ((c = bounce_buf[i++] = *fmt++)) {
        assert(i != sizeof(bounce_buf));
        if (!format) {
            /*
             * A safe amount under the maximum size. An (illegally) wrong format
             * will cause the assert to be hit, but is a bug on the caller's
             * part.
             */
            if (i >= (sizeof(bounce_buf) - 10)) {
                bounce_buf[i] = '\0';
                g_string_append_printf(string, bounce_buf);
                i = 0;
            }
            format = c == '%';
            is_short = is_long = is_long_long = false;
            continue;
        }
        bounce_buf[i] = '\0';
        switch (c) {
        case 'c':
            g_string_append_printf(string, bounce_buf, (args++)->charv);
            format = false;
            i = 0;
            break;
        case 'd':
        case 'i':
            if (is_long_long) {
                g_string_append_printf(string, bounce_buf, (args++)->longlongv);
            } else if (is_long) {
                g_string_append_printf(string, bounce_buf, (args++)->longv);
            } else if (is_short) {
                g_string_append_printf(string, bounce_buf, (args++)->shortv);
            } else {
                g_string_append_printf(string, bounce_buf, (args++)->intv);
            }
            format = false;
            i = 0;
            break;
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            if (is_long_long) {
                g_string_append_printf(string, bounce_buf,
                                       (args++)->ulonglongv);
            } else if (is_long) {
                g_string_append_printf(string, bounce_buf, (args++)->ulongv);
            } else if (is_short) {
                g_string_append_printf(string, bounce_buf, (args++)->ushortv);
            } else {
                g_string_append_printf(string, bounce_buf, (args++)->uintv);
            }
            format = false;
            i = 0;
            break;
        case 'e':
        case 'E':
        case 'f':
        case 'g':
        case 'G':
            if (is_long) {
                g_string_append_printf(string, bounce_buf, (args++)->doublev);
            } else {
                g_string_append_printf(string, bounce_buf, (args++)->floatv);
            }
            format = false;
            i = 0;
            break;
        case 's':
        case 'p':
            g_string_append_printf(string, bounce_buf, (args++)->ptrv);
            format = false;
            i = 0;
            break;
        case '%':
            format = false;
            break;
        case 'h':
            is_short = true;
            break;
        case 'l':
            if (is_long) {
                is_long_long = true;
            }
            is_long = true;
            break;
        default:
            break;
        }
    }

    g_string_append_printf(string, bounce_buf);

#pragma GCC diagnostic pop
}

static TCGv_i64 qemu_log_printf_valid_entries;

#define QEMU_PRINTF_LOG_OFFSET                                                 \
    ((offsetof(ArchCPU, parent_obj) - offsetof(ArchCPU, env)) +                \
     offsetof(struct CPUState, log_state.qemu_log_printf_buf))

void qemu_log_printf_create_globals(void)
{
    qemu_log_printf_valid_entries = tcg_global_mem_new_i64(
        tcg_env,
        QEMU_PRINTF_LOG_OFFSET + offsetof(qemu_log_printf_buf_t, valid_entries),
        "log_valids");
}

void qemu_log_gen_printf(DisasContextBase *base, const char *qemu_format,
                         const char *fmt, ...)
{

    if (!qemu_base_logging_enabled(base)) {
        return;
    }

    va_list args;
    va_start(args, fmt);

    size_t ndx = base->printf_used_ptr++;
    assert(
        ndx < QEMU_LOG_PRINTF_BUF_DEPTH &&
        "Increase QEMU_LOG_PRINTF_FLUSH_BARRIER or QEMU_LOG_PRINTF_BUF_DEPTH");

    size_t offset = QEMU_PRINTF_LOG_OFFSET +
                    (sizeof(qemu_log_arg_t) * (QEMU_LOG_PRINTF_ARG_MAX * ndx));

    int nargs = 0;
    char t;

    TCGv_i64 temp64 = tcg_temp_new_i64();
    TCGv_i32 temp32 = tcg_temp_new_i32();

    /* Store the format string out. */
    size_t fmt_offset = QEMU_PRINTF_LOG_OFFSET +
                        offsetof(qemu_log_printf_buf_t, fmts) +
                        (sizeof(const char *) * ndx);

#if UINTPTR_MAX == UINT32_MAX
    tcg_gen_movi_i32(temp32, (uintptr_t)fmt);
    tcg_gen_st_i32(temp32, tcg_env, fmt_offset);
#else
    tcg_gen_movi_i64(temp64, (uintptr_t)fmt);
    tcg_gen_st_i64(temp64, tcg_env, fmt_offset);
#endif

    /* Mark this entry as valid. */
    tcg_gen_movi_i64(temp64, (1ULL << ndx));
    tcg_gen_or_i64(qemu_log_printf_valid_entries, qemu_log_printf_valid_entries,
                   temp64);

    /*
     * Now process the qemu_format string and fmt string to generate tcg loads
     * and stores.
     */
    while ((t = *qemu_format++)) {
        assert(nargs != QEMU_LOG_PRINTF_ARG_MAX);
        /*
         * va_arg arguments are promoted according to standard promotion rules.
         * floats promote to doubles, types shorter than int promote to int.
         * Accessing va_arg with the wrong sign (but correct size) for
         * everything else is dancing with UB. The spec says its is OK if both
         * types could represent the value passed at runtime. However, as I am
         * only going to _store_ the value, I'm 99% certain I am still fine just
         * doing everything with one sign even when large magnitude values as
         * passed.
         */
        char c;
        bool format = false;
        bool is_short = false, is_long = false, is_long_long = false, is_signed = false;

        while ((c = *fmt++)) {
            if (!format) {
                format = c == '%';
                if (format) {
                    is_short = is_long = is_long_long = is_signed = false;
                }
                continue;
            }
            size_t arg_size = 0;
            uint64_t arg_const;
            switch (c) {
            case 'c':
                arg_size = sizeof(char);
                if (t == 'c') {
                    arg_const = (uint64_t)va_arg(args, int);
                }
                break;
            case 'd':
            case 'i':
                is_signed = true;
                QEMU_FALLTHROUGH;
            case 'u':
            case 'x':
            case 'X':
            case 'o':
                if (is_long_long) {
                    arg_size = sizeof(long long);
                    if (t == 'c') {
                        arg_const = (uint64_t)va_arg(args, long long);
                    }
                } else if (is_long) {
                    arg_size = sizeof(long);
                    if (t == 'c') {
                        arg_const = (uint64_t)va_arg(args, long);
                    }
                } else if (is_short) {
                    arg_size = sizeof(short);
                    if (t == 'c') {
                        arg_const = (uint64_t)va_arg(args, int);
                    }
                } else {
                    arg_size = sizeof(int);
                    if (t == 'c') {
                        arg_const = (uint64_t)va_arg(args, int);
                    }
                }
                format = false;
                break;
            case 'e':
            case 'E':
            case 'f':
            case 'g':
            case 'G':
                if (is_long) {
                    if (t == 'c') {
                        arg_const = (uint64_t)va_arg(args, double);
                    }
                    arg_size = sizeof(double);
                } else {
                    if (t == 'c') {
                        arg_const = (uint64_t)(float)va_arg(args, double);
                    }
                    arg_size = sizeof(float);
                }
                format = false;
                break;
            case 's':
            case 'p':
                arg_size = sizeof(void *);
                /*
                 * This does not break strict aliasing as long as only void*
                 * and char* is passed.
                 */
                if (t == 'c') {
                    arg_const = (uint64_t)va_arg(args, void *);
                }
                QEMU_FALLTHROUGH;
            case '%':
                format = false;
                break;
            case 'h':
                is_short = true;
                break;
            case 'l':
                if (is_long) {
                    is_long_long = true;
                }
                is_long = true;
                break;
            default:
                break;
            }
            if (arg_size != 0) {
                /* Use 32-bit ops. */
                if (arg_size <= 4) {
                    TCGv_i32 t32;
                    if (t == 'c') {
                        t32 = temp32;
                        tcg_gen_movi_i32(t32, (uint32_t)arg_const);
                    } else if (t == 'w') {
                        t32 = va_arg(args, TCGv_i32);
                    } else {
                        assert((t == 'd') && "bad QEMU format string");
                        t32 = temp32;
                        tcg_gen_extrl_i64_i32(t32, va_arg(args, TCGv_i64));
                    }
                    if (!t32) {
                        t32 = temp32;
                        tcg_gen_movi_i32(t32, 0);
                    }
                    switch (arg_size) {
                    case 1:
                        tcg_gen_st8_i32(t32, tcg_env, offset);
                        break;
                    case 2:
                        tcg_gen_st16_i32(t32, tcg_env, offset);
                        break;
                    case 4:
                        tcg_gen_st_i32(t32, tcg_env, offset);
                        break;
                    default:
                        g_assert_not_reached();
                    }
                } else {
                    assert(arg_size <= 8);
                    /* Use 64-bit ops. */
                    TCGv_i64 t64;
                    if (t == 'c') {
                        t64 = temp64;
                        tcg_gen_movi_i64(t64, arg_const);
                    } else if (t == 'w') {
                        t64 = temp64;
                        if (is_signed) {
                            tcg_gen_ext_i32_i64(t64, va_arg(args, TCGv_i32));
                        } else {
                            tcg_gen_extu_i32_i64(t64, va_arg(args, TCGv_i32));
                        }
                    } else {
                        assert((t == 'd') && "bad QEMU format string");
                        t64 = va_arg(args, TCGv_i64);
                    }
                    if (!t64) {
                        t64 = temp64;
                        tcg_gen_movi_i64(t64, 0);
                    }
                    tcg_gen_st_i64(t64, tcg_env, offset);
                }
                offset += sizeof(qemu_log_arg_t);
                break;
            }
        }
        assert(c != 0 && "Format strings do not match");
    }

    va_end(args);
}

void qemu_log_gen_printf_flush(DisasContextBase *base, bool flush_early,
                               bool force_flush)
{
    if (force_flush || ((base->printf_used_ptr != 0) &&
                        (flush_early || (base->printf_used_ptr >=
                                         (QEMU_LOG_PRINTF_FLUSH_BARRIER))))) {
        gen_helper_qemu_log_printf_dump(tcg_env);
        base->printf_used_ptr = 0;
    }
}

void qemu_log_instr_flush(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);
    size_t curr = cpulog->ring_tail;
    cpu_log_instr_info_t *iinfo;

    if ((cpulog->flags & QEMU_LOG_INSTR_FLAG_BUFFERED) == 0)
        return;

    while (curr != cpulog->ring_head) {
        iinfo = &g_array_index(cpulog->instr_info, cpu_log_instr_info_t, curr);
        trace_format->emit_entry(env, iinfo);
        curr = (curr + 1) % cpulog->instr_info->len;
    }
    cpulog->ring_tail = cpulog->ring_head;
}

/* Instruction logging helpers */

/* Dump out all the accumalated printf's */
void helper_qemu_log_printf_dump(CPUArchState *env)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    tcg_debug_assert((QEMU_PRINTF_LOG_OFFSET + ((uintptr_t)env)) ==
                     (uintptr_t)(&cpulog->qemu_log_printf_buf));

    uint64_t valid = cpulog->qemu_log_printf_buf.valid_entries;
    cpulog->qemu_log_printf_buf.valid_entries = 0;

    if (!qemu_log_instr_enabled(env)) {
        return;
    }

    cpu_log_instr_info_t *iinfo = get_cpu_log_instr_info(env);

    while (valid) {
        size_t ndx = ctz64(valid);
        valid ^= (1 << ndx);
        qemu_log_arg_t *args =
            cpulog->qemu_log_printf_buf.args +
            (ndx * QEMU_LOG_PRINTF_ARG_MAX);
        const char *fmt = cpulog->qemu_log_printf_buf.fmts[ndx];
        g_string_append_printf_union_args(iinfo->txt_buffer, fmt, args);
    }
}

/*
 * Enable or disable buffered logging that is triggered by the target
 * via qemu_log_instr_flush().
 */
void helper_qemu_log_instr_buffered_mode(CPUArchState *env, uint32_t enable)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (enable) {
        cpulog->flags |= QEMU_LOG_INSTR_FLAG_BUFFERED;
    } else {
        cpulog->flags &= ~QEMU_LOG_INSTR_FLAG_BUFFERED;
    }
}

/* Helper version of qemu_log_instr_flush */
void helper_qemu_log_instr_buffer_flush(CPUArchState *env)
{
    qemu_log_instr_flush(env);
}

/*
 * The generic qtrace start/stop instructions (slti zero, zero, 0x1b/0x1e/
 * 0x2b/0x2e) are not meant for SimPoint runs, which use 0x3b/0x3e. With
 * hw.qemu_trace_perthread=1 the CheriBSD kernel issues them on every context
 * switch; acting on them would turn logging off in the middle of a window or
 * on during counting.
 */
static bool simpoint_ignores_qtrace_magic(void)
{
    if (sp_state.mode == SIMPOINT_MODE_INACTIVE) {
        return false;
    }
    warn_report_once("SimPoint: ignoring qtrace start/stop instructions "
                     "during the SimPoint run (the kernel issues them on "
                     "context switches when hw.qemu_trace_perthread=1; set "
                     "it to 0, and use -simpoints filter=process to exclude "
                     "other processes)");
    return true;
}

/* Start logging all instructions on the current CPU */
void helper_qemu_log_instr_start(CPUArchState *env, target_ulong pc)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (simpoint_ignores_qtrace_magic()) {
        return;
    }
    log_assert(cpulog != NULL && "Invalid log state");
    global_loglevel_enable();

    /* If we are already started in the correct mode, bail */
    if (cpulog->loglevel == QEMU_LOG_INSTR_LOGLEVEL_ALL &&
        cpulog->loglevel_active)
        return;

    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_ALL);
}

/* Start logging user-only instructions on the current CPU */
void helper_qemu_log_instr_user_start(CPUArchState *env, target_ulong pc)
{
    cpu_log_instr_state_t *cpulog = get_cpu_log_state(env);

    if (simpoint_ignores_qtrace_magic()) {
        return;
    }
    log_assert(cpulog != NULL && "Invalid log state");
    global_loglevel_enable();

    /* If we are already in the correct mode, bail */
    if (cpulog->loglevel == QEMU_LOG_INSTR_LOGLEVEL_USER)
        return;

    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_USER);
}

/* Stop logging on the current CPU */
void helper_qemu_log_instr_stop(CPUArchState *env, target_ulong pc)
{
    if (simpoint_ignores_qtrace_magic()) {
        return;
    }
    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
}

/* SimPoint start instruction (slti zero, zero, 0x3b) */
void helper_qemu_log_instr_simpoint_start(CPUArchState *env, target_ulong pc)
{
    qemu_log_instr_simpoint_start(env, pc);
}

/* SimPoint stop instruction (slti zero, zero, 0x3e) */
void helper_qemu_log_instr_simpoint_stop(CPUArchState *env, target_ulong pc)
{
    qemu_log_instr_simpoint_stop(env, pc);
}


/*
 * SimPoint run control and the hooks called from cpu-exec.c, translator.c,
 * translate-all.c and the targets. See the comment above simpoint_state_t.
 */

/* Counting (or, for format=pc, scanning) starts here. */
static void simpoint_begin_counting(CPUArchState *env)
{
    sp_state.instr_count = 0;
    if (simpoint_pc_mode()) {
        /* format=pc checks every committed instruction: log from here on */
        simpoint_start_tracing(env, -1, false);
        return;
    }
    if (!simpoint_bbv_mode()) {
        interval_match_t m = find_active_interval(0);

        if (m.should_trace) {
            simpoint_start_tracing(env, m.idx, m.is_warmup);
            return;
        }
    }
    simpoint_set_mode(env, SIMPOINT_MODE_COUNTING);
}

void qemu_log_instr_simpoint_start(CPUArchState *env, target_ulong pc)
{
    CPUState *c;
    int ncpus = 0;

    if (sp_state.mode != SIMPOINT_MODE_INACTIVE) {
        warn_report("SimPoint start instruction while already active, "
                    "ignored");
        return;
    }
    if (!qemu_simpoint_configured()) {
        error_report("SimPoint start instruction, but no SimPoints were "
                     "given: use -simpoints file=FILE,interval=N,"
                     "start_pc=PC (or bbv=FILE). Shutting down.");
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }
    if (sp_state.stop) {
        return;     /* all windows already traced */
    }
    /* The SimPoint state is global and updated without locking. */
    CPU_FOREACH(c) {
        ncpus++;
    }
    if (ncpus != 1) {
        error_report("SimPoint runs need exactly one vCPU (-smp 1), have %d."
                     " Shutting down.", ncpus);
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }

    fprintf(stderr, "SimPoint run started (start_pc=0x%" PRIx64 ")\n",
            SPC->start_pc);
    sp_state.instr_count = 0;
    sp_state.current_idx = -1;
    sp_state.in_warmup = false;
    sp_state.file_open = false;
    sp_state.program_root = 0;
    sp_state.paused = false;
    sp_state.windows_done = 0;
    if (simpoint_pc_mode()) {
        if (!sp_state.pc_counts) {
            sp_state.pc_counts = g_hash_table_new_full(g_direct_hash,
                                                       g_direct_equal,
                                                       NULL, g_free);
        }
        g_hash_table_remove_all(sp_state.pc_counts);
        for (int i = 0; i < SPC->pcs->len; i++) {
            simpoint_pc_entry_t *e = &g_array_index(SPC->pcs,
                                                    simpoint_pc_entry_t, i);
            g_hash_table_insert(sp_state.pc_counts,
                                GSIZE_TO_POINTER((gsize)e->pc),
                                g_new0(uint64_t, 1));
        }
    }
    if (simpoint_bbv_mode()) {
        simpoint_bbv_open();
    }

    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
    if (SPC->start_pc != 0) {
        simpoint_set_mode(env, SIMPOINT_MODE_WAIT_START_PC);
    } else {
        simpoint_begin_counting(env);
    }
}

void qemu_log_instr_simpoint_stop(CPUArchState *env, target_ulong pc)
{
    if (sp_state.mode == SIMPOINT_MODE_INACTIVE) {
        return;
    }
    /* Leaving COUNTING mode syncs instr_count from the countdown. */
    simpoint_set_mode(env, SIMPOINT_MODE_INACTIVE);
    sp_state.paused = false;
    sp_state.program_root = 0;
    if (simpoint_bbv_mode()) {
        simpoint_bbv_close();
    }
    fprintf(stderr, "SimPoint run stopped (counted %" PRIu64
            " instructions)\n", sp_state.instr_count);
    if (sp_state.current_idx >= 0) {
        simpoint_end_window();
    }
    simpoint_close_trace();
    cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
}

bool qemu_simpoint_seeking_start_pc(void)
{
    return sp_state.mode == SIMPOINT_MODE_WAIT_START_PC ||
           sp_state.mode == SIMPOINT_MODE_STEPPING_TO_START;
}

bool qemu_simpoint_tb_contains_start_pc(vaddr tb_pc, uint32_t tb_size)
{
    return sp_state.mode == SIMPOINT_MODE_WAIT_START_PC &&
           tb_pc <= SPC->start_pc && SPC->start_pc < tb_pc + tb_size;
}

void qemu_simpoint_enter_stepping(CPUArchState *env)
{
    CPUState *cpu = env_cpu(env);

    fprintf(stderr, "SimPoint: start_pc 0x%" PRIx64 " is in the next TB, "
            "stepping with 1-instruction TBs\n", SPC->start_pc);
    simpoint_set_mode(env, SIMPOINT_MODE_STEPPING_TO_START);
    cpu->cflags_next_tb = (curr_cflags(cpu) & ~CF_COUNT_MASK) | 1;
}

void qemu_simpoint_step_to_start_pc(CPUArchState *env)
{
    CPUState *cpu = env_cpu(env);

    if (sp_state.mode != SIMPOINT_MODE_STEPPING_TO_START ||
        !cpu_in_user_mode(env)) {
        return;
    }
    /* Not there yet: keep using 1-instruction TBs. */
    cpu->cflags_next_tb = (curr_cflags(cpu) & ~CF_COUNT_MASK) | 1;
}

#ifdef TARGET_RISCV
/* filter=process: the traced program is identified by its page table. */
static uint64_t simpoint_page_table_root(CPUArchState *env)
{
    return (uint64_t)(env->satp & SATP64_PPN) << TARGET_PAGE_BITS;
}
#else
static uint64_t simpoint_page_table_root(CPUArchState *env)
{
    return 0;
}
#endif

bool qemu_simpoint_at_start_pc(CPUArchState *env, vaddr tb_pc)
{
    if (sp_state.mode != SIMPOINT_MODE_STEPPING_TO_START ||
        tb_pc != SPC->start_pc || !cpu_in_user_mode(env)) {
        return false;
    }
    /*
     * The TB at start_pc is about to run: switch modes before it executes,
     * so the start_pc instruction is instruction 0.
     */
    fprintf(stderr, "SimPoint: start_pc 0x%" PRIx64 " reached\n",
            SPC->start_pc);
    sp_state.paused = false;
    if (SPC->process_filter) {
        sp_state.program_root = simpoint_page_table_root(env);
        if (sp_state.program_root) {
            fprintf(stderr, "SimPoint filter: tracking the process with page "
                    "table at 0x%" PRIx64 "\n", sp_state.program_root);
        } else {
            fprintf(stderr, "SimPoint filter: paging is off at start_pc, "
                    "filter=process has no effect\n");
        }
    }
    simpoint_begin_counting(env);
    return true;
}

bool qemu_simpoint_tb_needs_countdown(CPUArchState *env, uint32_t cflags)
{
    /*
     * A TB that still logs (translated before a log-level switch lands) is
     * counted by its commits instead, so it must not also be charged.
     */
    return (cflags & CF_SIMPOINT_COUNTDOWN) && cpu_in_user_mode(env) &&
           !qemu_log_instr_enabled(env);
}

/* filter=process: our program was switched out. */
static void simpoint_pause(CPUArchState *env)
{
    uint64_t remaining = simpoint_countdown_remaining();

    sp_state.paused = true;
    simpoint_bbv_update_mask();
    if (sp_state.mode == SIMPOINT_MODE_COUNTING) {
        simpoint_set_countdown(remaining);      /* parks it */
    } else {
        cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_NONE);
    }
}

/* filter=process: our program was switched back in. */
static void simpoint_resume(CPUArchState *env)
{
    sp_state.paused = false;
    simpoint_bbv_update_mask();
    if (sp_state.mode == SIMPOINT_MODE_COUNTING) {
        simpoint_set_countdown(sp_state.paused_remaining);
    } else {
        cpu_loglevel_switch(env, QEMU_LOG_INSTR_LOGLEVEL_USER);
    }
}

void qemu_simpoint_address_space_changed(CPUArchState *env)
{
    bool ours;

    if (!SPC->process_filter || sp_state.program_root == 0 ||
        (sp_state.mode != SIMPOINT_MODE_COUNTING &&
         sp_state.mode != SIMPOINT_MODE_TRACING)) {
        return;
    }
    ours = simpoint_page_table_root(env) == sp_state.program_root;
    if (ours && sp_state.paused) {
        simpoint_resume(env);
    } else if (!ours && !sp_state.paused) {
        simpoint_pause(env);
    }
}

/*
 * The countdown reached zero: next_stop user instructions have executed.
 * Start tracing, shut down, or report progress and schedule the next stop.
 */
static void simpoint_reached_stop(CPUArchState *env)
{
    uint64_t count = sp_state.next_stop;
    interval_match_t m;

    sp_state.instr_count = count;
    if (simpoint_bbv_mode()) {
        if (count % SPC->interval == 0) {
            simpoint_bbv_dump();
            simpoint_progress("bbv", count);
        }
        simpoint_schedule_next_stop(count);
        return;
    }

    m = find_active_interval(count);
    if (m.should_trace) {
        fprintf(stderr, "SimPoint %d reached at %" PRIu64 " instructions "
                "(warmup start %" PRIu64 ", window start %" PRIu64 ")\n",
                m.idx, count, sp_adjusted_start(m.idx), sp_start(m.idx));
        simpoint_start_tracing(env, m.idx, m.is_warmup);
        /* Retranslate with logging once the log-level switch has run. */
        cpu_loop_exit(env_cpu(env));
    }
    if (count > simpoint_end_of_last_window()) {
        simpoint_finish(env, count);
        return;
    }
    if (count % SPC->interval == 0) {
        simpoint_progress("counting", count);
    }
    simpoint_schedule_next_stop(count);
}

bool qemu_simpoint_handle_countdown_exit(CPUState *cpu, TranslationBlock *tb)
{
    CPUArchState *env = cpu_env(cpu);
    int32_t countdown = qatomic_read(&qemu_simpoint_countdown);
    uint64_t remaining;

    if (!tb->simpoint_countdown ||
        (int64_t)countdown >= (int64_t)tb->simpoint_charge) {
        return false;
    }
    if (sp_state.mode != SIMPOINT_MODE_COUNTING || sp_state.paused) {
        /*
         * A stale counting TB reached through an old chain, or another
         * process used up the parked counter while ours is switched out
         * (filter=process): nothing to count, let it run.
         */
        qatomic_set(&qemu_simpoint_countdown, INT32_MAX);
        return true;
    }

    remaining = (uint64_t)MAX(countdown, 0) + sp_state.countdown_overflow;
    if (remaining >= tb->simpoint_charge) {
        /* More left in countdown_overflow: refill and retry the TB. */
        simpoint_set_countdown(remaining);
        return true;
    }
    if (remaining > 0) {
        /* The stop falls inside this TB: retranslate it to end there. */
        simpoint_set_countdown(remaining);
        cpu->cflags_next_tb = (tb_cflags(tb) & ~CF_COUNT_MASK) | remaining;
        return true;
    }
    simpoint_reached_stop(env);
    return true;
}

void qemu_simpoint_unwind_tb(CPUState *cpu, TranslationBlock *tb, int insn_idx)
{
    int n = (int)tb->simpoint_charge - insn_idx;

    /*
     * A countdown TB charged its instructions at entry but is left at
     * instruction @insn_idx, which did not complete (synchronous exception,
     * forced re-execution): give back what was charged from there on, so
     * COUNTING and the BBVs count retired instructions only.
     */
    if (n <= 0) {
        return;
    }
    qatomic_set(&qemu_simpoint_countdown,
                MIN((int64_t)qatomic_read(&qemu_simpoint_countdown) + n,
                    INT32_MAX));
    if (qemu_simpoint_bbv_mask && tb->simpoint_bbv_cell) {
        SimpointBBVCell *c = tb->simpoint_bbv_cell;

        c->weight = c->weight >= (uint64_t)n ? c->weight - n : 0;
    }
}

/* Start logging all instructions on all CPUs */
void helper_qemu_log_instr_allcpu_start(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        helper_qemu_log_instr_start(cpu_env(cpu), 0);
    }
}

/* Start logging user-only instructions on all CPUs */
void helper_qemu_log_instr_allcpu_user_start(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        helper_qemu_log_instr_user_start(cpu_env(cpu), 0);
    }
}

/* Stop logging instructions on all CPUs */
void helper_qemu_log_instr_allcpu_stop(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        helper_qemu_log_instr_stop(cpu_env(cpu), 0);
    }
}

void helper_qemu_log_instr_commit(CPUArchState *env)
{
    qemu_log_instr_commit(env);
}

void helper_qemu_log_instr_load64(CPUArchState *env, target_ulong addr,
                                  uint64_t value, MemOpIdx oi)
{
    if (qemu_log_instr_enabled(env))
        qemu_log_instr_mem_int(env, addr, LMI_LD, oi, value);
}

void helper_qemu_log_instr_store64(CPUArchState *env, target_ulong addr,
                                   uint64_t value, MemOpIdx oi)
{
    if (qemu_log_instr_enabled(env))
        qemu_log_instr_mem_int(env, addr, LMI_ST, oi, value);
}

void helper_qemu_log_instr_load32(CPUArchState *env, target_ulong addr,
                                  uint32_t value, MemOpIdx oi)
{
    if (qemu_log_instr_enabled(env))
        qemu_log_instr_mem_int(env, addr, LMI_LD, oi, (uint64_t)value);
}

void helper_qemu_log_instr_store32(CPUArchState *env, target_ulong addr,
                                   uint32_t value, MemOpIdx oi)
{
    if (qemu_log_instr_enabled(env))
        qemu_log_instr_mem_int(env, addr, LMI_ST, oi, (uint64_t)value);
}

void helper_log_value(CPUArchState *env, const void* ptr, uint64_t value)
{
    qemu_maybe_log_instr_extra(env, "%s: " HWADDR_FMT_plx "\n", ptr, value);
}

static void emit_nop_start(CPUArchState *env, target_ulong pc) {}
static void emit_nop_stop(CPUArchState *env, target_ulong pc) {}
static void emit_nop_entry(CPUArchState *env, cpu_log_instr_info_t *iinfo) {}

/*
 * Hooks for each trace format
 */
static trace_fmt_hooks_t trace_formats[] = {
    {
        .emit_header = NULL,
        .emit_start = emit_text_start,
        .emit_stop = emit_text_stop,
        .emit_entry = emit_text_entry
    },
    {
        .emit_header = emit_cvtrace_header,
        .emit_start = emit_cvtrace_start,
        .emit_stop = emit_cvtrace_stop,
        .emit_entry = emit_cvtrace_entry
    },
    {
        .emit_header = NULL,
        .emit_start = emit_nop_start,
        .emit_stop = emit_nop_stop,
        .emit_entry = emit_nop_entry
    },
    [QLI_FMT_CHAMPSIM] = {
        .emit_header = NULL,
        .emit_start = emit_champsim_start,
        .emit_stop = emit_champsim_stop,
        .emit_entry = emit_champsim_entry
    },
    [QLI_FMT_CHAMPSIMCHERI] = {
        .emit_header = NULL,
        .emit_start = emit_champsim_start,
        .emit_stop = emit_champsim_stop,
        .emit_entry = emit_champsim_cheri_entry
    },
};

#endif /* CONFIG_TCG_LOG_INSTR */
