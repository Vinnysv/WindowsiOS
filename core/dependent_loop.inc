// SPDX-License-Identifier: GPL-2.0-or-later
/* Pointer chains cannot use the affine stream compilers. The result of
   each ordinary integer load participates in the next address. Hoist the
   dense read table base, load the tag and displacement in one LDP, and
   validate every individual access before committing it. A miss rejoins
   the ordinary translation at the first instruction of the current lap. */
static int dependent_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 8, LANES = 8 };
    if (max < 2 || e->n || e->nogroup != 2 || e->slow_mem || e->flat ||
        e->no_ijc || (e->flags & HV_BLOCK_EL1) || !hv_dense_reads() ||
        e->m->trace || e->m->stop_hook || e->m->gen_checks ||
        check_exits_always()) return 0;
    uint32_t load = code[0];
    HvMemOp op;
    if (hv_classify(load) != HV_INSN_MEMORY || hv_mem_decode(load, &op) ||
        op.kind != HV_MEM_SINGLE || !op.load || op.store || op.vec ||
        op.unpriv || op.align || op.rn == 31 || op.rt == 31) return 0;

    /* Support linked records at a fixed field offset as well as arrays
       indexed by the preceding value. Keep X and W index widths distinct. */
    uint32_t used = (1u << op.rn) | (1u << op.rt);
    if (op.mode == HV_ADDR_REG) {
        if (op.rm == 31 || (op.rt != op.rm && op.rt != op.rn)) return 0;
        used |= 1u << op.rm;
    } else if (op.mode != HV_ADDR_OFFSET || op.rt != op.rn) return 0;
    unsigned n = 1;
    uint32_t body[LIMIT], inverse = 0;
    if (max > LIMIT) max = LIMIT;
    for (; n < max; ++n) {
        uint64_t pc = e->block_va + 4ull * n;
        if ((pc >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS) ||
            pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = code[n];
        if ((w & 0xff000010u) == 0x54000000u && (w & 15) < 14) {
            if (sext(w >> 5, 19) != -(int64_t)n) return 0;
            inverse = w ^ 1u;
            break;
        }
        if ((w & 0x7c000000u) == 0x34000000u) {
            if (sext(w >> 5, (w & (1u << 25)) ? 14 : 19) != -(int64_t)n) return 0;
            used |= 1u << (w & 31);
            inverse = w ^ (1u << 24);
            break;
        }
        if (hv_classify(w) != HV_INSN_COPY || is_fp_insn(w)) return 0;
        uint32_t fields = hv_gpr_fields(w);
        if (!fields) return 0;
        for (int k = 0; k < 4; ++k)
            if (fields & (1u << k)) used |= 1u << hv_field_reg(w, k);
        body[n] = w;
    }
    const uint32_t reserved = (1u << 6) | (1u << 7) | (1u << 15) |
                              (1u << 18) | (1u << 28);
    if (!inverse || (used & reserved) || e->block_va == e->m->stop_pc ||
        e->block_va == e->m->stop_pc2) return 0;
    used |= reserved;
    int table = pick(&used);
    if (table < 0) return 0;
    uint8_t borrowed = (uint8_t)table;
    spill(e, &borrowed, 1);
    put_add_imm(e, table, 28, HV_CPU_TLB);
    uint32_t header = e->n;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
    uint32_t poll = e->n;
    put(e, 0x35000006u); /* cbnz w6, suspend */

    uint32_t miss[LANES * 2], done[LANES];
    unsigned opc = op.sign == 64 ? 2 : op.sign == 32 ? 3 : 1;
    for (unsigned i = 0; i < LANES; ++i) {
        if (op.mode == HV_ADDR_REG)
            put(e, ADD_EXT(6, op.rn, op.rm, op.ext, op.shift));
        else put_add_imm(e, 6, op.rn, op.imm);
        put(e, UBFM_X(7, 6, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
        put(e, ADD_LSL(7, table, 7, 4));
        put(e, LDP_X(7, 15, 7, 0));
        /* Valid tags are page base minus 15, hence odd. For the slot
           selected by the first byte, an exact last-byte offset in
           [0,4095] proves a matching page and no page-crossing load. */
        miss[i * 2] = e->n;
        put(e, 0x36000007u); /* tbz x7, #0, miss */
        put(e, SUB_X(7, 6, 7));
        put_add_imm(e, 7, 7, (int)op.bytes - 1 - HV_TLB_ADJ);
        put(e, UBFM_X(7, 7, HV_TLB_PAGE_BITS, 63));
        miss[i * 2 + 1] = e->n;
        put(e, CBNZ_X(7));
        put(e, (uint32_t)op.size << 30 | 0x38206800u | opc << 22 |
               15u << 16 | 6u << 5 | op.rt);
        for (unsigned j = 1; j < n; ++j) put(e, body[j]);
        done[i] = e->n;
        put(e, inverse);
    }
    put(e, B_OP);
    plink(e, e->n - 1, 0, header, 0);
    for (unsigned i = 0; i < LANES; ++i) link_here(e, done[i], 0);
    unspill(e, &borrowed, 1);
    e->cur_pc = e->block_va + 4ull * n;
    put_branch_exit(e, e->cur_pc + 4, 1);
    e->cur_pc = e->block_va;
    cold_on(e);
    link_here(e, poll, 0);
    unspill(e, &borrowed, 1);
    put_exit(e, e->block_va);
    cold_off(e);
    for (unsigned i = 0; i < LANES * 2; ++i) link_here(e, miss[i], 0);
    unspill(e, &borrowed, 1);
    return 1;
}
