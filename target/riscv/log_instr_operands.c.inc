/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * RISC-V register operands and branch kind for the ChampSim trace formats.
 *
 * ChampSim models an instruction by the registers it reads and writes and
 * infers branch kinds from them (see the champsim emitters in
 * accel/tcg/log_instr.c). Rather than calling a logging helper from every
 * trans_* function, the instruction encoding is decoded here, once, at
 * translation time, and the result is passed to the existing per-instruction
 * log helper as a 64-bit constant (QLI_OP_REG packing, qemu/log_instr.h).
 *
 * Integer and capability registers share one register file and one
 * numbering, so both are recorded as LOG_REG_TYPE_GPR; x0 is not recorded
 * (ChampSim treats register 0 as "none" anyway). Vector registers are not
 * modelled.
 */

typedef struct {
    uint64_t ops;
    int nsrc;
    int ndst;
} RVLogOps;

static void rvlog_src(RVLogOps *o, LogRegType type, int reg)
{
    if ((type == LOG_REG_TYPE_GPR && reg == 0) || o->nsrc >= QLI_OPS_NUM_SRC) {
        return;
    }
    o->ops |= QLI_OP_REG(type, reg) << QLI_OPS_SRC_SHIFT(o->nsrc++);
}

static void rvlog_dst(RVLogOps *o, LogRegType type, int reg)
{
    if ((type == LOG_REG_TYPE_GPR && reg == 0) || o->ndst >= QLI_OPS_NUM_DST) {
        return;
    }
    o->ops |= QLI_OP_REG(type, reg) << QLI_OPS_DST_SHIFT(o->ndst++);
}

static void rvlog_branch(RVLogOps *o, qemu_log_branch_type_t type)
{
    o->ops &= ~(0xffull << QLI_OPS_BRANCH_SHIFT);
    o->ops |= (uint64_t)(type + 1) << QLI_OPS_BRANCH_SHIFT;
}

#define RVLOG_X(o, dir, r) rvlog_##dir(o, LOG_REG_TYPE_GPR, r)
#define RVLOG_F(o, dir, r) rvlog_##dir(o, LOG_REG_TYPE_FPR, r)

/* jal / c.jal / c.j: link register ra makes it a call. */
static void rvlog_jal(DisasContext *ctx, RVLogOps *o, int rd)
{
    if (rd == xRA) {
        RVLOG_X(o, dst, rd);
        rvlog_branch(o, pred_capmode(ctx) ? BRANCH_CJAL : BRANCH_DIRECT_CALL);
    } else {
        rvlog_branch(o, BRANCH_DIRECT_JUMP);
    }
}

/* jalr and its compressed / capability forms. */
static void rvlog_jalr(DisasContext *ctx, RVLogOps *o, int rd, int rs1)
{
    RVLOG_X(o, src, rs1);
    if (rd == xRA) {
        RVLOG_X(o, dst, rd);
        rvlog_branch(o, pred_capmode(ctx) ? BRANCH_CJALR
                                          : BRANCH_INDIRECT_CALL);
    } else if (rd == 0 && rs1 == xRA) {
        rvlog_branch(o, BRANCH_RETURN);
    } else {
        rvlog_branch(o, BRANCH_INDIRECT);
    }
}

/* OP-FP (0x53): register files depend on the operation. */
static void rvlog_op_fp(RVLogOps *o, uint32_t insn, int rd, int rs1, int rs2)
{
    switch (extract32(insn, 27, 5)) {
    case 0x00: case 0x01: case 0x02: case 0x03: /* fadd fsub fmul fdiv */
    case 0x04: case 0x05:                       /* fsgnj fmin/fmax */
        RVLOG_F(o, src, rs1);
        RVLOG_F(o, src, rs2);
        RVLOG_F(o, dst, rd);
        break;
    case 0x08: case 0x0b:                       /* fcvt.f.f fsqrt */
        RVLOG_F(o, src, rs1);
        RVLOG_F(o, dst, rd);
        break;
    case 0x14:                                  /* feq flt fle */
        RVLOG_F(o, src, rs1);
        RVLOG_F(o, src, rs2);
        RVLOG_X(o, dst, rd);
        break;
    case 0x18: case 0x1c:                       /* fcvt.x.f fmv.x.f fclass */
        RVLOG_F(o, src, rs1);
        RVLOG_X(o, dst, rd);
        break;
    case 0x1a: case 0x1e:                       /* fcvt.f.x fmv.f.x */
        RVLOG_X(o, src, rs1);
        RVLOG_F(o, dst, rd);
        break;
    default:
        break;
    }
}

#ifdef TARGET_CHERI_RISCV_V9
/* xcheri custom-2 opcode (0x5b). */
static void rvlog_xcheri(DisasContext *ctx, RVLogOps *o, uint32_t insn,
                         int rd, int rs1, int rs2)
{
    int f3 = extract32(insn, 12, 3);
    int f7 = extract32(insn, 25, 7);

    if (f3 != 0) {                       /* caddi, csetboundsimm */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, dst, rd);
        return;
    }
    switch (f7) {
    case 0x7f:                           /* single source, rs2 = sub-op */
        switch (rs2) {
        case 0x0c:                       /* jalr_cap */
        case 0x14:                       /* jalr_pcc */
            rvlog_jalr(ctx, o, rd, rs1);
            break;
        case 0x0e: case 0x10:            /* cclear, fpclear: mask operand */
            break;
        default:
            RVLOG_X(o, src, rs1);
            RVLOG_X(o, dst, rd);
            break;
        }
        break;
    case 0x7e:                           /* cinvoke: jump to cs1, write c31 */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        RVLOG_X(o, dst, 31);
        rvlog_branch(o, BRANCH_INDIRECT);
        break;
    case 0x7d:                           /* explicit loads, rs2 = sub-op */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, dst, rd);
        break;
    case 0x7c:                           /* explicit stores, rd = sub-op */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        if (rd & 0x10) {                 /* sc.*: result in rs2 */
            RVLOG_X(o, dst, rs2);
        }
        break;
    case 0x01:                           /* cspecialrw: rs2 = SCR number */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, dst, rd);
        break;
    default:
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        RVLOG_X(o, dst, rd);
        break;
    }
}
#endif

static void rvlog_insn32(DisasContext *ctx, RVLogOps *o, uint32_t insn)
{
    int rd = extract32(insn, 7, 5);
    int rs1 = extract32(insn, 15, 5);
    int rs2 = extract32(insn, 20, 5);
    int f3 = extract32(insn, 12, 3);
    int f7 = extract32(insn, 25, 7);

    switch (extract32(insn, 0, 7)) {
    case 0x37: /* LUI */
    case 0x17: /* AUIPC / AUIPCC */
        RVLOG_X(o, dst, rd);
        break;
    case 0x6f: /* JAL */
        rvlog_jal(ctx, o, rd);
        break;
    case 0x67: /* JALR */
        rvlog_jalr(ctx, o, rd, rs1);
        break;
    case 0x63: /* BRANCH */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        rvlog_branch(o, BRANCH_CONDITIONAL);
        break;
    case 0x03: /* LOAD */
    case 0x13: /* OP-IMM */
    case 0x1b: /* OP-IMM-32 */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, dst, rd);
        break;
    case 0x0f: /* MISC-MEM: fences, lq/lc, cbo.* */
        if (f3 != 0 && f3 != 1) {
            RVLOG_X(o, src, rs1);
            RVLOG_X(o, dst, rd);
        }
        break;
    case 0x23: /* STORE */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        break;
    case 0x33: /* OP */
#ifdef TARGET_CHERI_RISCV_STD
        if (f7 == 0x08 && f3 == 0) {
            /* gc* / cram / sentry: rs2 is a sub-op */
            RVLOG_X(o, src, rs1);
            RVLOG_X(o, dst, rd);
            break;
        }
#endif
        /* fall through */
    case 0x3b: /* OP-32 */
        RVLOG_X(o, src, rs1);
        RVLOG_X(o, src, rs2);
        RVLOG_X(o, dst, rd);
        break;
    case 0x2f: /* AMO, lr, sc, amoswap.c */
        RVLOG_X(o, src, rs1);
        if (extract32(insn, 27, 5) != 0x02) {   /* not lr */
            RVLOG_X(o, src, rs2);
        }
        RVLOG_X(o, dst, rd);
        break;
    case 0x07: /* LOAD-FP */
        RVLOG_X(o, src, rs1);
        if (f3 >= 1 && f3 <= 4) {               /* flh flw fld flq */
            RVLOG_F(o, dst, rd);
        }
        break;
    case 0x27: /* STORE-FP */
        RVLOG_X(o, src, rs1);
        if (f3 >= 1 && f3 <= 4) {
            RVLOG_F(o, src, rs2);
        }
        break;
    case 0x43: case 0x47: case 0x4b: case 0x4f: /* fmadd fmsub fnmsub fnmadd */
        RVLOG_F(o, src, rs1);
        RVLOG_F(o, src, rs2);
        RVLOG_F(o, src, extract32(insn, 27, 5));
        RVLOG_F(o, dst, rd);
        break;
    case 0x53: /* OP-FP */
        rvlog_op_fp(o, insn, rd, rs1, rs2);
        break;
    case 0x57: /* OP-V: only vsetvl{i} touch integer registers */
        if (f3 == 7) {
            if (!extract32(insn, 31, 1)) {              /* vsetvli */
                RVLOG_X(o, src, rs1);
            } else if (!extract32(insn, 30, 1)) {       /* vsetvl */
                RVLOG_X(o, src, rs1);
                RVLOG_X(o, src, rs2);
            }                                           /* vsetivli: imm */
            RVLOG_X(o, dst, rd);
        }
        break;
    case 0x73: /* SYSTEM */
        switch (f3) {
        case 0:
            if (f7 == 0x09 || f7 == 0x11 || f7 == 0x31) {
                /* sfence.vma, hfence.vvma, hfence.gvma */
                RVLOG_X(o, src, rs1);
                RVLOG_X(o, src, rs2);
            }
            break;
        case 1: case 2: case 3: /* csrrw csrrs csrrc */
            RVLOG_X(o, src, rs1);
            RVLOG_X(o, dst, rd);
            break;
        case 4: /* hypervisor loads / stores */
            RVLOG_X(o, src, rs1);
            if (f7 & 1) {
                RVLOG_X(o, src, rs2);
            } else {
                RVLOG_X(o, dst, rd);
            }
            break;
        default: /* csrr*i */
            RVLOG_X(o, dst, rd);
            break;
        }
        break;
#ifdef TARGET_CHERI_RISCV_V9
    case 0x5b:
        rvlog_xcheri(ctx, o, insn, rd, rs1, rs2);
        break;
#endif
    default:
        break;
    }
}

static void rvlog_insn16(DisasContext *ctx, RVLogOps *o, uint32_t insn)
{
    int f3 = extract32(insn, 13, 3);
    int rd = extract32(insn, 7, 5);          /* also rs1 */
    int rs2 = extract32(insn, 2, 5);
    int rdp = 8 + extract32(insn, 2, 3);     /* rd' / rs2' */
    int rs1p = 8 + extract32(insn, 7, 3);    /* rs1' / rd' */
    bool rv32 = get_xl(ctx) == MXL_RV32;
    bool capmode = pred_capmode(ctx);
    /* f3 001/101: fld/fsd, or lc/sc on RV64 in capability mode */
    bool d_is_int = capmode && !rv32;
    /* f3 011/111: ld/sd on RV64, flw/fsw (lc/sc in capmode) on RV32 */
    bool w_is_int = !rv32 || capmode;

    switch (extract32(insn, 0, 2)) {
    case 0:
        switch (f3) {
        case 0: /* c.addi4spn */
            RVLOG_X(o, src, xSP);
            RVLOG_X(o, dst, rdp);
            break;
        case 1: case 3: /* loads */
            RVLOG_X(o, src, rs1p);
            if (f3 == 1 ? d_is_int : w_is_int) {
                RVLOG_X(o, dst, rdp);
            } else {
                RVLOG_F(o, dst, rdp);
            }
            break;
        case 2: /* c.lw */
            RVLOG_X(o, src, rs1p);
            RVLOG_X(o, dst, rdp);
            break;
        case 4: /* Zcb byte/half loads and stores */
            RVLOG_X(o, src, rs1p);
            if (extract32(insn, 11, 1)) {
                RVLOG_X(o, src, rdp);
            } else {
                RVLOG_X(o, dst, rdp);
            }
            break;
        case 5: case 7: /* stores */
            RVLOG_X(o, src, rs1p);
            if (f3 == 5 ? d_is_int : w_is_int) {
                RVLOG_X(o, src, rdp);
            } else {
                RVLOG_F(o, src, rdp);
            }
            break;
        case 6: /* c.sw */
            RVLOG_X(o, src, rs1p);
            RVLOG_X(o, src, rdp);
            break;
        }
        break;
    case 1:
        switch (f3) {
        case 0: /* c.addi */
            RVLOG_X(o, src, rd);
            RVLOG_X(o, dst, rd);
            break;
        case 1: /* c.addiw (RV64), c.jal (RV32) */
            if (rv32) {
                rvlog_jal(ctx, o, xRA);
            } else {
                RVLOG_X(o, src, rd);
                RVLOG_X(o, dst, rd);
            }
            break;
        case 2: /* c.li */
            RVLOG_X(o, dst, rd);
            break;
        case 3: /* c.addi16sp, c.lui */
            if (rd == xSP) {
                RVLOG_X(o, src, xSP);
            }
            RVLOG_X(o, dst, rd);
            break;
        case 4: /* arithmetic on rd' */
            RVLOG_X(o, src, rs1p);
            if (extract32(insn, 10, 2) == 3 &&
                !(extract32(insn, 12, 1) && extract32(insn, 5, 2) == 3)) {
                /* register-register forms (not the Zcb unary ones) */
                RVLOG_X(o, src, rdp);
            }
            RVLOG_X(o, dst, rs1p);
            break;
        case 5: /* c.j */
            rvlog_jal(ctx, o, 0);
            break;
        case 6: case 7: /* c.beqz c.bnez */
            RVLOG_X(o, src, rs1p);
            rvlog_branch(o, BRANCH_CONDITIONAL);
            break;
        }
        break;
    case 2:
        switch (f3) {
        case 0: /* c.slli */
            RVLOG_X(o, src, rd);
            RVLOG_X(o, dst, rd);
            break;
        case 1: case 3: /* stack-pointer loads */
            RVLOG_X(o, src, xSP);
            if (f3 == 1 ? d_is_int : w_is_int) {
                RVLOG_X(o, dst, rd);
            } else {
                RVLOG_F(o, dst, rd);
            }
            break;
        case 2: /* c.lwsp */
            RVLOG_X(o, src, xSP);
            RVLOG_X(o, dst, rd);
            break;
        case 4:
            if (rs2 == 0) {
                if (rd == 0) {
                    break;                          /* c.ebreak */
                }
                /* c.jr / c.jalr (cjr / cjalr in capability mode) */
                rvlog_jalr(ctx, o, extract32(insn, 12, 1) ? xRA : 0, rd);
            } else if (extract32(insn, 12, 1)) {    /* c.add */
                RVLOG_X(o, src, rd);
                RVLOG_X(o, src, rs2);
                RVLOG_X(o, dst, rd);
            } else {                                /* c.mv / c.cmv */
                RVLOG_X(o, src, rs2);
                RVLOG_X(o, dst, rd);
            }
            break;
        case 5: case 7: /* stack-pointer stores (and Zcmp, approximately) */
            RVLOG_X(o, src, xSP);
            if (f3 == 5 ? d_is_int : w_is_int) {
                RVLOG_X(o, src, rs2);
            } else {
                RVLOG_F(o, src, rs2);
            }
            break;
        case 6: /* c.swsp */
            RVLOG_X(o, src, xSP);
            RVLOG_X(o, src, rs2);
            break;
        }
        break;
    }
}

/* Packed operands of the instruction @insn (@len bytes) for qemu_log_instr. */
static uint64_t riscv_log_operands(DisasContext *ctx, uint32_t insn, int len)
{
    RVLogOps o = { 0 };

    if (len == 2) {
        rvlog_insn16(ctx, &o, insn);
    } else {
        rvlog_insn32(ctx, &o, insn);
    }
    return o.ops;
}
