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

#pragma once

#include "hw/core/cpu.h"
#include "qemu/log_instr.h"
#include "exec/cpu-defs.h"
#define LRI_CAP_REG    1



#define LRI_HOLDS_CAP  2
#define LRI_CSR_ACCESS 4
#define LRI_GPR_ACCESS 8
/*
 * Instruction logging interface for targets.
 *
 * # Adding a new target
 * The following functions must be defined by the target and declared in cpu.h:
 * - bool cpu_in_user_mode(env)
 *   return whether the cpu is in user mode
 * - uint16_t cpu_get_asid(env, pc)
 *   return the hardware address space identifier for a particular address
 * - const char *cpu_get_mode_name(mode)
 *   return the mode name associated with a qemu_log_instr_cpu_mode_t for printing.
 *
 * - Each target should implement their own register update logging helpers that
 *   call into qemu_log_instr_gpr(), qemu_log_instr_cap() and similar interface
 *   functions.
 *   Note that the target is responsible for producing a register name to use.
 * - It is recommended to use the helper_<target>_log_instr_{gpr,cap..}() naming
 *   convention to distinguish target-specific and generic qemu_log_instr
 *   interfaces.
 * - The discipline for checking whether instruction logging is enabled is
 *   the following:
 *   + TCG helpers should be emitted after checking the cached value
 *     of DisasContextBase::log_instr_enabled.
 *   + TCG logging helpers internally must check whether logging is enabled,
 *     this is because sometimes the DisasContext is not available to check
 *     the condition above.
 *   + qemu_log_instr_* functions do not internally check whether logging is
 *     enabled. This must be done by the caller or via a macro.
 *   + Use the macro qemu_log_instr_enabled to check whether instruction logging
 *     is enabled. This can be used in `if (...)` statements without adding
 *     `unlikely(...)` built-ins.
 *
 * TODO(am2419): decide whether to inline some of these.
 */

#define _glue_args(...) , ## __VA_ARGS__

#ifdef CONFIG_TCG_LOG_INSTR
#define qemu_ctx_logging_enabled(ctx) unlikely(ctx->base.log_instr_enabled)
#define qemu_base_logging_enabled(base) unlikely(base->log_instr_enabled)
#else
#define qemu_ctx_logging_enabled(ctx) false
#define qemu_base_logging_enabled(base) false
#endif

/*
 * Helper to simplify checking for either instruction logging or
 * another loglevel enabled
 */
#define qemu_log_instr_or_mask_enabled(env, mask)       \
    ((unlikely(qemu_loglevel_mask(mask)) ||             \
      qemu_log_instr_enabled(env)) ? true : false)

/*
 * Helper to simplify emitting a message either to instruction
 * logging extra text buffer or when another loglevel is enabled
 */
#define qemu_log_instr_or_mask_msg(env, mask, msg, ...) do {            \
        if (qemu_loglevel_mask(mask)) {                                 \
            qemu_log(msg _glue_args(__VA_ARGS__));                      \
        } else if (qemu_log_instr_enabled(env)) {                       \
            qemu_log_instr_extra(env, msg _glue_args(__VA_ARGS__));     \
        }                                                               \
    } while (0)

/*
 * Helper version of qemu_log_instr_extra that checks whether logging is
 * enabled.
 */
#define qemu_maybe_log_instr_extra(env, msg, ...) do {                  \
        if (qemu_log_instr_enabled(env))                                \
            qemu_log_instr_extra(env, msg _glue_args(__VA_ARGS__));     \
    } while (0)

/*
 * Helper to append a changed register content to the extra debug info
 * for the current instruction.
 * Note that this can be ignored by the output trace format.
 */
#define qemu_log_instr_dbg_reg(env, name, value) do {                   \
        if (qemu_log_instr_enabled(env))                                \
            qemu_log_instr_extra(env, "    Write %s = " TARGET_FMT_lx "\n", \
                                 name, value);                          \
    } while (0)

/*
 * Helper to append a changed capability register content to the extra debug
 * info for the current instruction.
 * Note that this can be ignored by the output trace format.
 */
#define qemu_log_instr_dbg_cap(env, name, value)                               \
    do {                                                                       \
        if (qemu_log_instr_enabled(env))                                       \
            qemu_log_instr_extra(env, "    Write %s|" PRINT_CAP_FMTSTR "\n",   \
                                 name, PRINT_CAP_ARGS(value));                 \
    } while (0)

#ifdef CONFIG_TCG_LOG_INSTR

/* Format specifiers for TCGv and TCGv_ptr */
#if TARGET_LONG_BITS == 64
#define QLP_TCGV "d"
#else
#define QLP_TCGV "w"
#endif
#if UINTPTR_MAX == UINT32_MAX
#define QLP_TCGP "w"
#else
#define QLP_TCGP "d"
#endif

/*
 * Will generate TCG that will perform a printf to the extra logging info.
 * Prints are batched until the end of an instruction
 * TODO: This was actually designed to batch for an entire basic block, but
 * sadly the string this would append to is cleared at the end of every
 * instruction.
 *
 * The qemu_format is a string of the format ([c|w|d])*, The letter specifies
 * whether the provided arguments are constant, words (TCGv_i32) or doubles
 * (TCGv_i64). You should use provided macros QLP_ to deal with TCGv/TCGv_ptr.
 * A NULL passed to a TCGv_* argument is interpreted as a constant 0.
 * example usage: qemu_log_printf(ctx, QLP_TCGP QLP_TCGV "c", "%s, %c, %d\n",
 * myTCGv_ptr, myTCGv, 7)
 *
 * WARN: Passed pointers MUST be const and live for the duration of the
 * compiled basic block, as they are read when the prints are batched.
 *
 * WARN: This TCG should be reached either 0 or 1 times total for each
 * invocation of the guest instruction. That is, you may have a TCG branch skip
 * this generated TCG, but cannot have this in a TCG loop (although it may be
 * part of a loop written in guest instructions, in which case you will get
 * multiple prints as expected)
 */

struct DisasContextBase;
void qemu_log_gen_printf(struct DisasContextBase *ctx, const char *qemu_format,
                         const char *fmt, ...);
/* Should only be called in a place it cannot be skipped by a branch! */
void qemu_log_gen_printf_flush(struct DisasContextBase *base, bool flush_early,
                               bool force_flush);
void qemu_log_printf_create_globals(void);

/*
 * Request a flush of the TCG when changing loglevel outside of qemu_log_instr.
 * TODO(am2419): this should be removed from the interface.
 */
void qemu_log_instr_flush_tcg(bool request_stop);

/* Helper macro to check for instruction logging enabled */
#define	qemu_log_instr_enabled(env)                                     \
    unlikely(qemu_log_instr_check_enabled((env)))

/*
 * Check whether instruction tracing is enabled.
 * Note: changes to the instruction logging flags result in a call to
 * tb_flush so we can do the logging checks at translate time as well.
 */
bool qemu_log_instr_check_enabled(CPUArchState *env);

/*
 * Start instruction tracing. Note that the instruction currently being
 * executed will be replaced by a trace start event.
 */
void qemu_log_instr_start(CPUArchState *env, target_ulong pc);

/*
 * Stop instruction tracing.
 */
void qemu_log_instr_stop(CPUArchState *env, target_ulong pc);

/*
 * Log a switch inc CPU modes.
 * This will also trigger pause and resume of user-only logging activity,
 * depending whether the mode parameter is QEMU_LOG_INSTR_CPU_USER or not.
 */
void qemu_log_instr_mode_switch(CPUArchState *env,
    qemu_log_instr_cpu_mode_t mode, target_ulong pc);

/*
 * Set the given CPU per-CPU log level.
 */
void qemu_log_instr_set_level(CPUArchState *env, qemu_log_instr_loglevel_t lvl);

/*
 * Set the per-CPU log level for all the CPUs.
 */
void qemu_log_instr_allcpu_set_level(qemu_log_instr_loglevel_t lvl);

/*
 * Emit all buffered instruction logs.
 * This is only relevant when tracing in buffered mode.
 */
void qemu_log_instr_flush(CPUArchState *env);

/*
 * Drop the current buffered entry and ignore logging until next commit.
 */
void qemu_log_instr_drop(CPUArchState *env);

/*
 * Notify that we are done with this instruction and the buffer
 * can be sent to the output.
 */
void qemu_log_instr_commit(CPUArchState *env);

/*
 * Log changed general purpose register.
 */
void qemu_log_instr_reg(CPUArchState *env, const char *reg_name,
                        target_ulong value, uint32_t index, uint32_t type);

#ifdef TARGET_CHERI
#include "cheri_defs.h"

/*
 * Log changed capability register.
 */
void qemu_log_instr_cap(CPUArchState *env, const char *reg_name,
                        const cap_register_t *cr, uint32_t index,
                        uint32_t type);

/*
 * Log changed capability register with integer value.
 */
void qemu_log_instr_cap_int(CPUArchState *env, const char *reg_name,
                            target_ulong value, uint32_t index, uint32_t type);

/*
 * Log capability memory load.
 */
void qemu_log_instr_ld_cap(CPUArchState *env, target_ulong addr,
                           const cap_register_t *value);

/*
 * Log capability memory store.
 */
void qemu_log_instr_st_cap(CPUArchState *env, target_ulong addr,
                           const cap_register_t *value);

/*
 * Log the capability (register @regnum, or DDC) that authorised the
 * memory access of the current instruction. Recorded by the
 * champsimcheri format.
 */
void qemu_log_instr_mem_auth_cap(CPUArchState *env,
                                 const cap_register_t *auth,
                                 uint32_t regnum);
#endif

/*
 * Record the register operands and branch kind of the current instruction,
 * packed as described for QLI_OP_REG in qemu/log_instr.h. Used by the
 * ChampSim trace formats.
 */
void qemu_log_instr_operands(CPUArchState *env, uint64_t ops);

/*
 * Record that the current conditional branch was taken.
 */
void qemu_log_instr_branch_taken(CPUArchState *env);

/*
 * Forget the last memory access recorded for the current instruction, for
 * emulator-internal accesses that are not architectural (e.g. the
 * compare-read SC.C uses to check its reservation).
 */
void qemu_log_instr_drop_last_mem(CPUArchState *env);

/*
 * SimPoint support (-simpoints), implemented in accel/tcg/log_instr.c.
 *
 * In COUNTING mode user-mode TBs carry an inline countdown check: the TB's
 * retired-instruction count is subtracted from qemu_simpoint_countdown at TB
 * entry, and the TB exits with TB_EXIT_REQUESTED instead when that would go
 * negative; qemu_simpoint_handle_countdown_exit() then takes over.
 */
extern int32_t qemu_simpoint_countdown;
/* Built-in BBV: all ones while counting our program, else 0. */
extern uint64_t qemu_simpoint_bbv_mask;

/* SimPoint start / stop instructions (slti zero, zero, 0x3b / 0x3e). */
void qemu_log_instr_simpoint_start(CPUArchState *env, target_ulong pc);
void qemu_log_instr_simpoint_stop(CPUArchState *env, target_ulong pc);

/* Waiting for or stepping to start_pc: TBs must not be chained. */
bool qemu_simpoint_seeking_start_pc(void);
/* After each TB while stepping: keep using 1-insn TBs until start_pc. */
void qemu_simpoint_step_to_start_pc(CPUArchState *env);
/* Waiting for start_pc and it lies inside this TB? */
bool qemu_simpoint_tb_contains_start_pc(vaddr tb_pc, uint32_t tb_size);
/* Switch to 1-insn TBs to land exactly on start_pc. */
void qemu_simpoint_enter_stepping(CPUArchState *env);
/* Before a TB runs: handle reaching start_pc; true = exit and retranslate. */
bool qemu_simpoint_at_start_pc(CPUArchState *env, vaddr tb_pc);
/* After a page-table base write: filter=process pause/resume. */
void qemu_simpoint_address_space_changed(CPUArchState *env);
/* Should the TB being translated carry the inline countdown check? */
bool qemu_simpoint_tb_needs_countdown(CPUArchState *env, uint32_t cflags);
/*
 * A countdown TB is left at instruction @insn_idx, which did not complete;
 * give back what was charged from there on.
 */
void qemu_simpoint_unwind_tb(CPUState *cpu, TranslationBlock *tb,
                             int insn_idx);
/* Built-in BBV, translation time: counter cell for a TB at @pc, or NULL. */
uint64_t *qemu_simpoint_bbv_counter(uint64_t pc);
/* Built-in BBV, translation time: TB done, last insn at @last_pc. */
void *qemu_simpoint_bbv_tb_done(uint64_t last_pc);
/*
 * A TB exited with TB_EXIT_REQUESTED: if that was the SimPoint countdown,
 * handle it (refill, shorten the next TB to the boundary, or act on the
 * stop) and return true.
 */
bool qemu_simpoint_handle_countdown_exit(CPUState *cpu, TranslationBlock *tb);

/*
 * Log instruction pc and opcode.
 * Note that the insn buffer is expected to be in target byte-order.
 */
void qemu_log_instr(CPUArchState *env, target_ulong pc, const char *insn,
                    uint32_t size);

/*
 * Log Address Space IDentifier (also known as PCID).
 */
void qemu_log_instr_asid(CPUArchState *env, uint16_t asid);

/*
 * Log exception event.
 */
void qemu_log_instr_exception(CPUArchState *env, uint32_t code,
                              target_ulong vector, target_ulong faultaddr);

/*
 * Log interrupt event.
 */
void qemu_log_instr_interrupt(CPUArchState *env, uint32_t code, target_ulong vector);

/*
 * Log magic NOP event, we record a function number and 4 arguments.
 * Note that we have 6 bytes left in the cvtrace format, we may need
 * some trickery to reclaim those.
 */
void qemu_log_instr_evt(CPUArchState *env, uint16_t fn, target_ulong arg0,
                        target_ulong arg1, target_ulong arg2,
                        target_ulong arg3);

/*
 * Log extra information as a string. Some logging formats may
 * ignore this.
 */
void qemu_log_instr_extra(CPUArchState *env, const char *msg, ...);

#else /* ! CONFIG_TCG_LOG_INSTR */
static inline bool qemu_simpoint_seeking_start_pc(void) { return false; }
static inline void qemu_simpoint_step_to_start_pc(CPUArchState *env) {}
static inline bool qemu_simpoint_tb_contains_start_pc(vaddr tb_pc,
                                                      uint32_t tb_size)
{
    return false;
}
static inline void qemu_simpoint_enter_stepping(CPUArchState *env) {}
static inline bool qemu_simpoint_at_start_pc(CPUArchState *env, vaddr tb_pc)
{
    return false;
}
static inline void qemu_simpoint_address_space_changed(CPUArchState *env) {}
static inline bool qemu_simpoint_tb_needs_countdown(CPUArchState *env,
                                                    uint32_t cflags)
{
    return false;
}
static inline void qemu_simpoint_unwind_tb(CPUState *cpu,
                                           TranslationBlock *tb,
                                           int insn_idx) {}
static inline bool qemu_simpoint_handle_countdown_exit(CPUState *cpu,
                                                       TranslationBlock *tb)
{
    return false;
}
#define qemu_log_instr_operands(...)
#define qemu_log_instr_branch_taken(...)
#define qemu_log_instr_drop_last_mem(...)
#define qemu_log_instr_mem_auth_cap(...)
#define	qemu_log_instr_enabled(cpu) false
#define	qemu_log_instr_start(env, mode, pc)
#define	qemu_log_instr_stop(env, mode, pc)
#define	qemu_log_instr_mode_switch(...)
#define qemu_log_instr_flush(env)
#define	qemu_log_instr_reg(...)
#define	qemu_log_instr_cap(...)
#define	qemu_log_instr_mem(...)
#define	qemu_log_instr_instr(...)
#define	qemu_log_instr_hwtid(...)
#define	qemu_log_instr_asid(...)
#define	qemu_log_instr_exception(...)
#define	qemu_log_instr_interrupt(...)
#define	qemu_log_instr_env(...)
#define	qemu_log_instr_extra(...)
#define	qemu_log_instr_commit(...)
#define qemu_log_gen_printf(...)
#define qemu_log_gen_printf_flush(base, flush_early, force_flush)
#define qemu_log_printf_create_globals(...)
#endif /* ! CONFIG_TCG_LOG_INSTR */
