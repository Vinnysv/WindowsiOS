// SPDX-License-Identifier: GPL-2.0-or-later
/* Keep simple forward forks and their joins in one translation. In a
   pure ALU region x6/x7/x15 can stay resident across both arms. Load the
   incoming values even for apparent definitions, since a path can skip
   them. In other regions keep canonical state at every edge and join. */
static void flow_registers(Emit *e, unsigned bits, int store) {
    while (bits) {
        unsigned r = __builtin_ctz(bits);
        bits &= bits - 1;
        put(e, store ? STR_X(r, 28, HV_CPU_X(r)) : LDR_X(r, 28, HV_CPU_X(r)));
    }
}

/* Two short arms that update the same registers by different constants
   can share an extracted condition. All arithmetic here preserves flags.
   Reject any external entry into either arm. Keep the original update
   order, including dependencies between successive destinations. */
static unsigned flow_select(Emit *e, const uint32_t *body, unsigned n, unsigned i,
                            const uint8_t *target, uint64_t *edges, unsigned scratch) {
    uint32_t test = body[i];
    if ((test & 0x7e000000u) != 0x36000000u || target[i] < i+3) return 0;
    unsigned t = target[i], skip = t-1, count = skip-i-1, join = t+count;
    if (count > 4 || join > n || (body[skip] & 0xfc000000u) != B_OP ||
        !(*edges & (1ull << skip)) || target[skip] != join) return 0;
    for (uint64_t more = *edges & ~(1ull << i); more; more &= more-1) {
        unsigned k = target[__builtin_ctzll(more)];
        if (k > i && k < join) return 0;
    }
    int delta[4];
    unsigned zero = (test >> 24) & 1 ? i+1 : t;
    unsigned one = zero == t ? i+1 : t;
    for (unsigned j=0; j<count; j++) {
        uint32_t a = body[zero+j], b = body[one+j];
        if ((a & 0x3fc00000u) != 0x11000000u ||
            ((a ^ b) & 0xbfc003ffu) || (a & 31) == 31 || ((a >> 5) & 31) == 31)
            return 0;
        int x = (a >> 10) & 4095, y = (b >> 10) & 4095;
        delta[j] = ((b >> 30) & 1 ? -y : y) - ((a >> 30) & 1 ? -x : x);
        unsigned step = abs(delta[j]);
        if (step & (step-1)) return 0;
    }
    unsigned bit = ((test >> 26) & 32) | ((test >> 19) & 31);
    put(e, UBFM_X(scratch, test & 31, bit, bit));
    for (unsigned j=0; j<count; j++) {
        uint32_t a = body[zero+j], r = a & 31;
        put(e, a);
        if (delta[j]) {
            uint32_t op = (a & 0x80000000u) | (delta[j]<0 ? 0x4b000000u : 0x0b000000u);
            put(e, op | (scratch << 16) | (__builtin_ctz((unsigned)abs(delta[j])) << 10) | r << 5 | r);
        }
    }
    *edges &= ~((1ull << i) | (1ull << skip));
    return join;
}

static unsigned flow_region(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 48, SCRATCH = (1u << 6) | (1u << 7) | (1u << 15) };
    if (max < 3 || e->n || e->ngrp || e->nogroup != 2 || e->slow_mem ||
        e->flat || e->no_ijc || e->m->trace || e->m->stop_hook ||
        e->m->gen_checks || check_exits_always()) return 0;

    uint32_t body[LIMIT], label[LIMIT + 1], site[LIMIT];
    uint8_t target[LIMIT];
    uint64_t edges = 0, joins = 0;
    unsigned n = 0, used = 0, accesses = 0;
    int plain = 1, tail = 0, latch = 0;
    if (max > LIMIT) max = LIMIT;
    for (; n < max; n++) {
        uint64_t pc = e->block_va + 4ull * n;
        if ((pc >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS) ||
            pc == e->m->stop_pc || pc == e->m->stop_pc2) break;
        uint32_t w = body[n] = code[n];
        HvInsnKind k = hv_classify(w);
        if (k == HV_INSN_BRANCH_REG) { tail = 1; break; }
        if (k == HV_INSN_BRANCH) {
            int b = (w & 0x7c000000u) == B_OP;
            int tb = (w & 0x7e000000u) == 0x36000000u;
            int cb = (w & 0x7e000000u) == 0x34000000u;
            if (!b && !cb && !tb && ((w & 0xff000010u) != 0x54000000u || (w & 15) >= 14))
                break;
            /* A forward B is internal only if an earlier edge enters
               the following arm. Never cross a call. */
            int64_t delta = b ? sext(w, 26) : sext(w >> 5, tb ? 14 : 19);
            if (b && (w >> 31)) { tail = 1; break; }
            if (n && delta == -(int64_t)n) latch = 1;
            else if (delta < 2 || delta > 16 || n + delta > max ||
                     (b && !(joins & (1ull << (n + 1))))) {
                tail = b;
                break;
            }
            if (cb || tb) used |= 1u << (w & 31);
            edges |= 1ull << n;
            target[n] = (uint8_t)(n + delta);
            if (latch) { n++; break; }
            joins |= 1ull << target[n];
            continue;
        }
        if ((e->flags & HV_BLOCK_FPOFF) && is_fp_insn(w)) break;
        if (k == HV_INSN_COPY) {
            uint32_t fields = hv_gpr_fields(w);
            for (int f = 0; f < 4; f++)
                if (fields & (1u << f)) used |= 1u << hv_field_reg(w, f);
        } else if (k == HV_INSN_MEMORY || k == HV_INSN_LOAD_LITERAL) {
            if (++accesses > 4) break;
            if (k == HV_INSN_MEMORY) {
                HvMemOp op;
                if (hv_mem_decode(w, &op) || (op.kind != HV_MEM_SINGLE && op.kind != HV_MEM_PAIR))
                    break;
                /* Let stack_region and translate_burst retain their native
                   frame and streaming paths across grouped accesses. */
                if ((e->passes & OPT_NATIVE_MISS) &&
                    (op.rn == 31 || op.vec || op.mode != HV_ADDR_OFFSET || accesses > 2))
                    return 0;
            }
            plain = 0;
        } else if (k == HV_INSN_PCREL || k == HV_INSN_PREFETCH) plain = 0;
        else break;
        if (n >= 12 && !edges) return 0;
    }
    /* A forward edge may land at the common exit but never beyond it.
       An unconditional latch cannot have an alternate fallthrough. */
    if (!joins || (joins >> (n + 1)) ||
        (latch && (body[n - 1] & 0xfc000000u) == B_OP && (joins >> n))) return 0;
    if (!tail && !latch && !(joins & ((1ull << n) - 1))) return 0;

    if (used & ((1u << 18) | (1u << 28))) plain = 0;
    if (latch && !(SCRATCH & ~used)) plain = 0;
    unsigned live = plain ? used & SCRATCH : 0;
    flow_registers(e, live, 0);
    label[0] = e->n;
    if (latch) {
        unsigned r = __builtin_ctz(SCRATCH & ~live);
        put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | r);
        uint32_t poll = e->n;
        put(e, 0x35000000u | r);
        cold_on(e);
        link_here(e, poll, 0);
        flow_registers(e, live, 1);
        put_exit(e, e->block_va);
        cold_off(e);
    }
    for (unsigned i = 0; i < n; i++) {
        e->cur_pc = e->block_va + 4ull * i;
        e->cur_i = i;
        e->u_prev = e->u_live = 0;
        /* A branch must land after the fallthrough's register flush. */
        if ((joins & (1ull << i)) && e->resident) commit_registers(e);
        if (i) label[i] = e->n;
        uint32_t w = body[i];
        if (edges & (1ull << i)) {
            if (plain && (SCRATCH & ~live)) {
                unsigned join = flow_select(e, body, n, i, target, &edges, __builtin_ctz(SCRATCH & ~live));
                if (join) {
                    while (i < join) e->after[i++] = e->n;
                    i--;
                    continue;
                }
            }
            if (e->resident) commit_registers(e);
            if (!plain && (w & 0x7c000000u) == 0x34000000u && is_stolen(w & 31)) {
                put(e, LDR_X(15, 28, slot_of(w & 31)));
                w = (w & ~31u) | 15;
            }
            site[i] = e->n;
            put(e, w);
        } else if (plain) put(e, w);
        else translate_one(e, w, e->cur_pc);
        e->after[i] = e->n;
    }
    if (e->resident) commit_registers(e);
    label[n] = e->n;
    /* Even the smallest branch range (TBZ) is 8192 words. */
    if (e->n >= 8192) { e->overflow = 1; return n; }
    for (; edges; edges &= edges - 1) {
        unsigned i = __builtin_ctzll(edges);
        patch_branch(&e->hot[site[i]], (int64_t)label[target[i]] - site[i]);
    }
    if (latch && (body[n - 1] & 0xfc000000u) == B_OP) return n;
    flow_registers(e, live, 1);
    if (tail) {
        e->cur_pc = e->block_va + 4ull * n;
        e->cur_i = n;
        translate_one(e, body[n], e->cur_pc);
        e->after[n] = e->n;
        return n + 1;
    }
    e->cur_pc = e->block_va + 4ull * (n - 1);
    put_branch_exit(e, e->cur_pc + 4, 1);
    return n;
}
