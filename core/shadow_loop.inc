/* A counted native inner loop for code which observes its own pointers.
   Each memory stream owns an extra host register. Guest pointer values
   stay live for compares, stores, arithmetic and branch tests. Only a
   memory instruction's Rn changes. All pointer changes advance both
   copies, but only the original guest instruction may set NZCV.

   The enclosing translator emits the ordinary block immediately after
   this code. All guard failures reach it before any guest state changes.
   The inner body has no helper calls and no exits except the latch. */
static int shadow_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 24, BASES = 3 };
    if (e->n || e->no_ijc || e->m->trace || e->slow_mem || e->flat ||
        check_exits_always() || e->m->jit.capacity < 4096) return 0;

    /* First collect all bases, including those bumped before the first
       access. Keep the words we validated for emission. */
    Stream streams[BASES] = {0};
    HvMemOp mem[LIMIT];
    uint32_t word[LIMIT], used = 0, bases = 0, branch = 0;
    unsigned count = 0, n = 0;
    uint8_t which[LIMIT] = {0}; /* one-based stream index for memory ops */
    int extended = 0;
    for (; n < max && n < LIMIT; n++) {
        uint64_t pc = e->block_va + 4*n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = word[n] = code[n];
        if ((w & 0xff000010u) == 0x54000000u && (w & 15) < 14) {
            if (sext((w >> 5) & 0x7ffff, 19) != -(int64_t)n) return 0;
            branch = w ^ 1u;
            break;
        }
        if ((w & 0x7c000000u) == 0x34000000u) { /* CBZ, CBNZ, TBZ, TBNZ */
            int test = (w >> 25) & 1;
            if (sext((w >> 5) & (test ? 0x3fff : 0x7ffff), test ? 14 : 19) != -(int64_t)n)
                return 0;
            used |= 1u << (w & 31);
            branch = w ^ (1u << 24);
            extended = 1;
            break;
        }
        if ((e->flags & HV_BLOCK_FPOFF) && is_fp_insn(w)) return 0;
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_COPY) continue;
        HvMemOp *op = &mem[n];
        if (kind != HV_INSN_MEMORY || hv_mem_decode(w, op) || op->rn == 31 ||
            is_stolen(op->rn)) return 0;
        if (!group_op(op)) {
            if ((op->kind != HV_MEM_VEC_MULTI && op->kind != HV_MEM_VEC_SINGLE) ||
                (op->mode != HV_ADDR_BASE && op->mode != HV_ADDR_POST) ||
                op->rm != 31 || op->bytes > 64) return 0;
        }
        unsigned k = 0;
        while (k < count && streams[k].base != op->rn) k++;
        if (k == count) {
            if (count == BASES) return 0;
            streams[count++].base = op->rn;
        }
        which[n] = k+1;
        bases |= 1u << op->rn;
    }
    if (!count || !branch) return 0;

    /* Record every effect on a pointer and every general register used by
       the body. A base may be read like any other GPR, but all writes
       must be 64-bit immediate increments or fixed memory writebacks. */
    used |= bases;
    int delta[LIMIT] = {0};
    uint8_t bump[LIMIT] = {0};
    for (unsigned i = 0; i < n; i++) {
        uint32_t w = word[i];
        if (!which[i]) {
            uint32_t fields = hv_gpr_fields(w), regs = 0;
            for (int f = 0; f < 4; f++)
                if (fields & (1u << f)) regs |= 1u << hv_field_reg(w, f);
            used |= regs;
            if (!(fields & HV_FIELD_RD) || !(bases & (1u << (w & 31)))) {
                if (regs & bases) extended = 1;
                continue;
            }
            if ((w & 0x9fc00000u) != 0x91000000u || ((w >> 5) & 31) != (w & 31))
                return 0;
            unsigned k = 0;
            while (k < count && (unsigned)streams[k].base != (w & 31)) k++;
            if (k == count) return 0;
            delta[i] = (int)((w >> 10) & 4095) * (w & (1u << 30) ? -1 : 1);
            bump[i] = k+1;
            streams[k].delta += delta[i];
            if ((w & (1u << 29)) || !(streams[k].read | streams[k].write)) extended = 1;
            continue;
        }
        HvMemOp *op = &mem[i];
        Stream *s = &streams[which[i]-1];
        int wb = op->mode == HV_ADDR_PRE || op->mode == HV_ADDR_POST;
        if (!op->vec) {
            uint32_t data = 1u << op->rt;
            if (op->kind == HV_MEM_PAIR) {
                if (op->load && op->rt == op->rt2) return 0;
                data |= 1u << op->rt2;
            }
            if ((op->load && (data & bases)) || (wb && (data & (1u << op->rn)))) return 0;
            if (data & bases) extended = 1;
            used |= data;
        }
        int off = s->delta + (op->mode == HV_ADDR_POST ? 0 : (int)op->imm);
        if (!(s->read | s->write) || off < s->lo) s->lo = off;
        if (!(s->read | s->write) || off + (int)op->bytes > s->hi) s->hi = off + (int)op->bytes;
        s->read |= op->load;
        s->write |= op->store;
        if (wb) {
            delta[i] = (int)op->imm;
            s->delta += delta[i];
        }
    }
    if (used & ((1u << 18) | (1u << 28))) return 0;
    uint32_t resident = used & ((1u << 6) | (1u << 7) | (1u << 15));
    unsigned batch = n <= 12 ? 16 : 8;
    for (unsigned k = 0; k < count; k++) {
        Stream *s = &streams[k];
        if (!s->delta) extended = 1;
        while (batch > 1 && s->hi - s->lo + ((int)batch-1)*abs(s->delta) > 1024) batch /= 2;
        if (batch < 4) return 0;
    }
    /* Leave the simpler fixed-stride shapes to the stream compiler. */
    if (!extended && count <= 2 && !resident) return 0;
    uint8_t reg[BASES+1];
    for (unsigned k = 0; k <= count; k++) {
        int r = pick(&used);
        if (r < 0) return 0;
        reg[k] = (uint8_t)r;
    }

    /* Prove a full batch fits in one 4 KiB translation per stream.
       Require every permission consumed, even for overlapping streams.
       No ordinary register has been displaced on a miss. */
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t miss[4*BASES];
    unsigned guards = 0;
    for (unsigned k = 0; k < count; k++) {
        Stream *s = &streams[k];
        int extra = s->delta * ((int)batch-1);
        if (extra < 0) s->lo += extra;
        else s->hi += extra;
        put_add_imm(e, 6, s->base, s->lo);
        uint32_t off = put_tlb_slot(e, 7, 6, table);
        for (int write = 0; write <= 1; write++) {
            if (write ? !s->write : !s->read) continue;
            put(e, LDR_X(15, 7, off + 8*write));
            /* Page minus 15 is odd. The invalid sentinel is even. */
            miss[guards++] = e->n;
            put(e, 0x36000000u | 15); /* tbz x15, #0, miss */
            put(e, SUB_X(15, 6, 15));
            put_add_imm(e, 15, 15, s->hi - s->lo - 1 - HV_TLB_ADJ);
            put(e, UBFM_X(15, 15, HV_TLB_PAGE_BITS, 63));
            miss[guards++] = e->n;
            put(e, CBNZ_X(15));
        }
        put(e, LDR_X(7, 7, off + 24));
        if (k+1 < count) put(e, STR_X(7, 28, HV_CPU_GADDEND + 8*k));
    }
    spill(e, reg, count+1);
    /* Consume x7 before assigning any other shadow register to it. */
    put(e, ADD_LSL(reg[count-1], streams[count-1].base, 7, 0));
    for (unsigned k = 0; k+1 < count; k++) {
        put(e, LDR_X(reg[k], 28, HV_CPU_GADDEND + 8*k));
        put(e, ADD_LSL(reg[k], streams[k].base, reg[k], 0));
    }
    for (uint32_t r = resident; r; r &= r-1) {
        int g = __builtin_ctz(r);
        put(e, LDR_X(g, 28, HV_CPU_X(g)));
    }
    unsigned budget = reg[count];
    put(e, 0x52800000u | (batch << 5) | budget); /* movz wBudget, #batch */
    uint32_t head = e->n;
    for (unsigned i = 0; i < n; i++) {
        if (which[i]) {
            unsigned k = which[i]-1;
            put(e, hv_field_set(word[i], 1, reg[k]));
            if (delta[i]) put_add_imm(e, streams[k].base, streams[k].base, delta[i]);
        } else {
            put(e, word[i]);
            if (bump[i]) put_add_imm(e, reg[bump[i]-1], reg[bump[i]-1], delta[i]);
        }
    }
    uint32_t done = e->n;
    put(e, branch); /* inverted guest condition, including original width and bit index */
    put_add_imm(e, budget, budget, -1);
    put(e, CBNZ_X(budget));
    plink(e, e->n-1, 0, head, 0);

    /* Both exits restore the same block ABI. Preserve guest flags when
       updating the batch budget, polling and restoring registers. */
    for (int leaving = 0; leaving <= 1; leaving++) {
        if (leaving) link_here(e, done, 0);
        for (uint32_t r = resident; r; r &= r-1) {
            int g = __builtin_ctz(r);
            put(e, STR_X(g, 28, HV_CPU_X(g)));
        }
        unspill(e, reg, count+1);
        if (!leaving) {
            put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
            put(e, 0x35000000u | 6);
            put_ool(e, (Ool){.kind = OOL_POLL, .pc = e->block_va});
            put(e, B_OP | ((0u-e->n) & 0x3ffffffu));
        }
    }
    e->cur_pc = e->block_va + 4*n;
    put_branch_exit(e, e->cur_pc + 4, 0);
    for (unsigned k = 0; k < guards; k++) link_here(e, miss[k], 0);
    return 1;
}
