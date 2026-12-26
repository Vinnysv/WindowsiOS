// SPDX-License-Identifier: GPL-2.0-or-later
/* A memory-free region has no synchronous helper exits. Assign one host
   register to each referenced guest GPR for the lifetime of the loop.
   Only the guest values of x18 and x28 require renaming, since the host
   reserves those registers. The guest SP remains the live SP. */
static void integer_restore(Emit *e, const uint8_t host[32], uint32_t dirty,
                            const uint8_t *borrowed, unsigned count) {
    for (; dirty; dirty &= dirty - 1) {
        unsigned r = __builtin_ctz(dirty);
        put(e, STR_X(host[r], 28, HV_CPU_X(r)));
    }
    unspill(e, borrowed, count);
}

static unsigned integer_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 48, EXITS = 6, LANES = 4 };
    if (max < 2 || e->n || e->ngrp || e->resident || e->nogroup != 2 ||
        e->flat || e->slow_mem || e->no_ijc || e->m->trace ||
        e->m->stop_hook || e->m->gen_checks || check_exits_always()) return 0;

    /* All paths run forward until the common latch. Hence all internal
       skips have the same displacement after renaming. A branch to an
       earlier instruction other than the entry needs a different poll. */
    uint32_t words[LIMIT], used = 0, written = 0;
    uint8_t fields[LIMIT];
    int32_t dest[LIMIT];
    unsigned n = 0;
    int unconditional = 0;
    for (; n < max && n < LIMIT; ++n) {
        uint64_t pc = e->block_va + 4ull * n;
        if ((pc & ~((1ull << HV_TLB_PAGE_BITS) - 1)) != e->page ||
            pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = words[n] = code[n];
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_COPY && !is_fp_insn(w)) {
            uint32_t f = fields[n] = hv_gpr_fields(w);
            if (!f) return 0;
            for (int k = 0; k < 4; ++k)
                if (f & (1u << k)) used |= 1u << hv_field_reg(w, k);
            if (f & HV_FIELD_RD) written |= 1u << (w & 31);
            dest[n] = n;
            continue;
        }
        if (kind != HV_INSN_BRANCH) return 0;
        fields[n] = 0;
        if ((w & 0xfc000000u) == B_OP) {
            if (sext(w, 26) != -(int64_t)n) return 0;
            unconditional = 1;
            break;
        }
        int bits = 19;
        if ((w & 0x7c000000u) == 0x34000000u) {
            /* CBZ, CBNZ, TBZ, TBNZ read their register in bits 4:0. */
            if (w & (1u << 25)) bits = 14;
            fields[n] = HV_FIELD_RD;
            used |= 1u << (w & 31);
        } else if ((w & 0xff000010u) != 0x54000000u || (w & 15) >= 14) return 0;
        dest[n] = (int32_t)n + (int32_t)sext(w >> 5, bits);
        if (!dest[n]) break;
        if (dest[n] > 0 && dest[n] <= (int32_t)n) return 0;
    }
    const uint32_t special = (1u << 6) | (1u << 7) | (1u << 15) | (1u << 18) | (1u << 28);
    uint32_t mapped = used & special;
    if (!n || n == max || n == LIMIT || !mapped) return 0;
    uint8_t exits[EXITS], host[32], borrowed[3];
    unsigned nexits = 0, count = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (dest[i] >= 0 && dest[i] <= (int32_t)n) continue;
        if (nexits == EXITS) return 0;
        exits[nexits++] = i;
    }
    for (uint32_t todo = mapped; todo; todo &= todo - 1) {
        unsigned r = __builtin_ctz(todo);
        if (is_free(r)) host[r] = r;
        else {
            int replacement = pick(&used);
            if (replacement < 0) return 0;
            host[r] = borrowed[count++] = replacement;
        }
    }
    int poll = pick(&used);
    if (poll < 0) return 0;
    borrowed[count++] = poll;
    for (unsigned i = 0; i <= n; ++i) {
        for (int k = 0; k < 4; ++k) {
            if (!(fields[i] & (1u << k))) continue;
            int r = hv_field_reg(words[i], k);
            if (mapped & (1u << r)) words[i] = hv_field_set(words[i], k, host[r]);
        }
    }

    /* Load all mapped values once, including destinations whose first
       definition may be skipped, and partial writes such as MOVK/BFM. */
    spill(e, borrowed, count);
    for (uint32_t todo = mapped; todo; todo &= todo - 1) {
        unsigned r = __builtin_ctz(todo);
        put(e, LDR_X(host[r], 28, HV_CPU_X(r)));
    }
    uint32_t header = e->n;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | poll);
    put(e, 0x35000000u | poll);

    /* Poll at least once per 48 guest instructions. Each intermediate
       conditional latch branches out on termination. Continue by falling
       through into the next copy, with NZCV and all registers still live. */
    unsigned lanes = unconditional ? 1 : n < 12 ? LANES : n < 24 ? 2 : 1;
    uint32_t starts[LANES];
    for (unsigned lane = 0; lane < lanes; ++lane) {
        starts[lane] = e->n;
        for (unsigned j = 0; j < n; ++j) put(e, words[j]);
        if (lane + 1 == lanes) {
            put(e, words[n]);
            plink(e, e->n - 1, 0, header, 0);
        } else {
            uint32_t invert = (words[n] & 0xff000000u) == 0x54000000u ? 1 : 1u << 24;
            put(e, words[n] ^ invert);
        }
    }
    uint32_t dirty = mapped & written;
    if (!unconditional) {
        for (unsigned lane = 0; lane + 1 < lanes; ++lane) link_here(e, starts[lane] + n, 0);
        integer_restore(e, host, dirty, borrowed, count);
        e->cur_pc = e->block_va + 4ull * n;
        put_branch_exit(e, e->cur_pc + 4, 1);
    }
    /* Keep side cleanup in the same part as the body so TBZ/TBNZ always
       reach it. Chain only after all guest registers have been restored. */
    for (unsigned k = 0; k < nexits; ++k) {
        unsigned i = exits[k];
        for (unsigned lane = 0; lane < lanes; ++lane) link_here(e, starts[lane] + i, 0);
        integer_restore(e, host, dirty, borrowed, count);
        e->cur_pc = e->block_va + 4ull * i;
        put_branch_exit(e, e->block_va + 4ull * (uint64_t)dest[i], 1);
    }
    cold_on(e);
    link_here(e, header + 1, 0);
    integer_restore(e, host, dirty, borrowed, count);
    put_exit(e, e->block_va);
    cold_off(e);
    return n + 1;
}
