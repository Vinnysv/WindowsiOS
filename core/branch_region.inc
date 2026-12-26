/* A straight-line loop body can have several ways back to its head. Keep
   all such edges in this translation. The shared, flag-preserving poll
   sees canonical state both on first entry and on every subsequent lap.
   Conditional side exits still use the normal dispatcher/chain protocol. */
static unsigned branch_region(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 48 };
    if (max < 3 || e->n || e->ngrp || e->nogroup != 2 || e->flat || e->slow_mem ||
        e->no_ijc || e->m->trace || e->m->stop_hook || e->m->gen_checks ||
        e->m->jit.capacity < 4096 || check_exits_always()) return 0;

    /* First find the terminating B, without decoding the entire suffix of
       every ordinary block. Snapshot what we validate for emission. */
    uint32_t body[LIMIT];
    unsigned n = 0;
    for (; n < max && n < LIMIT; n++) {
        uint64_t pc = e->block_va + 4ull * n;
        if ((pc >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS) ||
            pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = body[n] = code[n];
        if ((w & 0x7c000000u) == B_OP) {
            if (n < 2 || w != (B_OP | ((0u - n) & 0x3ffffffu))) return 0;
            break;
        }
        if ((w & 0xfe000000u) == 0xd6000000u) return 0; /* indirect */
    }
    if (n == max || n == LIMIT) return 0;

    uint64_t target[LIMIT];
    uint64_t branches = 0;
    int backedge = 0;
    for (unsigned i = 0; i < n; i++) {
        uint32_t w = body[i];
        if ((e->flags & HV_BLOCK_FPOFF) && is_fp_insn(w)) return 0;
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_COPY || kind == HV_INSN_PCREL || kind == HV_INSN_MEMORY ||
            kind == HV_INSN_LOAD_LITERAL || kind == HV_INSN_PREFETCH) continue;
        if (kind != HV_INSN_BRANCH) return 0;
        int tb = (w & 0x7e000000u) == 0x36000000u;
        int cb = (w & 0x7e000000u) == 0x34000000u;
        if (!tb && !cb && ((w & 0xff000010u) != 0x54000000u || (w & 15) >= 14)) return 0;
        int64_t dest = (int64_t)i + sext((w >> 5) & (tb ? 0x3fff : 0x7ffff), tb ? 14 : 19);
        if (dest > 0 && dest <= n) return 0; /* no joins inside the body */
        if (!dest) backedge = 1;
        target[i] = e->block_va + (uint64_t)(dest * 4);
        branches |= 1ull << i;
    }
    if (!backedge) return 0;

    e->cur_pc = e->block_va;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 15);
    put(e, 0x35000000u | 15);
    put_ool(e, (Ool){.kind = OOL_POLL, .pc = e->block_va});
    for (unsigned i = 0; i <= n;) {
        e->cur_pc = e->block_va + 4ull * i;
        e->cur_i = i;
        e->u_prev = e->u_live = 0;
        uint32_t w = body[i];
        unsigned run = 1;
        if (i == n || (branches & (1ull << i))) {
            if (e->resident) commit_registers(e);
            if (i == n) {
                put(e, B_OP | ((0u - e->n) & 0x3ffffffu));
            } else {
                if ((w & 0xff000000u) != 0x54000000u && is_stolen(w & 31)) {
                    put(e, LDR_X(15, 28, slot_of(w & 31)));
                    w = (w & ~31u) | 15;
                }
                put(e, w);
                if (target[i] == e->block_va) {
                    /* LIMIT * WORDS_PER_INSN_MAX fits even TBZ's imm14.
                       Fall back to the ordinary translator on growth. */
                    if (e->n - 1 > 8192) e->overflow = 1;
                    patch_branch(&e->hot[e->n - 1], 1 - (int64_t)e->n);
                } else {
                    put_ool(e, (Ool){.kind = OOL_EXIT, .pc = target[i], .plain = 1});
                }
            }
        } else {
            unsigned burst = (e->passes & OPT_BURST) ? translate_burst(e, body + i, n - i) : 0;
            if (burst) run = burst;
            else translate_one(e, w, e->cur_pc);
        }
        i += run;
        e->after[i - 1] = e->n;
    }
    return n + 1;
}
