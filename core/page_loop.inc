/* Execute a streaming loop in place until either stream runs out of mapped
   page, the guest exits, or our interrupt budget expires. The body is emitted
   once, even for a 32-iteration batch. Keep the original order of accesses,
   including overlapping copies. No host library copy or read-ahead. */

static void page_loop_restore(Emit *e, const Stream *streams, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        int r = streams[i].base;
        put(e, LDR_X(6, 28, HV_CPU_GADDEND + 8 * i));
        put(e, SUB_X(r, r, 6));
    }
}

static int page_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 24 };
    if (!max || e->n || e->no_ijc || e->m->trace || e->slow_mem || e->flat ||
        check_exits_always() || e->m->jit.capacity < 4096) return 0;
    HvInsnKind first = hv_classify(code[0]);
    if (first != HV_INSN_MEMORY && first != HV_INSN_PREFETCH &&
        (code[0] & 0xbfc00000u) != 0x91000000u &&
        (code[0] & 0x7fc00000u) != 0x71000000u) return 0;

    Stream streams[2] = {0};
    uint32_t body[LIMIT], touched = 0, backedge = 0, inverse = 0;
    /* Collect pointer changes even before the first access. A reverse
       traversal may start by decrementing one or both stream bases. */
    int delta[32] = {0};
    uint32_t bases = 0, bumped = 0, fold = ~0u;
    uint32_t fold_base[LIMIT] = {0}, fixed[LIMIT] = {0};
    unsigned count = 0, n = 0;
    int memory_only = 1, decrement = -1;
    for (; n < max && n < LIMIT; ++n) {
        uint64_t pc = e->block_va + 4 * n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2 ||
            (pc >> HV_TLB_PAGE_BITS) != (e->block_va >> HV_TLB_PAGE_BITS)) return 0;
        uint32_t w = code[n];
        if (sext((w >> 5) & 0x7ffff, 19) == -(int64_t)n) {
            if ((w & 0xff000010u) == 0x54000000u && (w & 15) < 14) {
                backedge = w;
                inverse = (w ^ 1u) & ~(0x7ffffu << 5);
                break;
            }
            if ((w & 0x7e000000u) == 0x34000000u) {
                if (is_stolen(w & 31)) return 0;
                touched |= 1u << (w & 31);
                backedge = w;
                inverse = (w ^ (1u << 24)) & ~(0x7ffffu << 5);
                break;
            }
        }
        if ((e->flags & HV_BLOCK_FPOFF) && is_fp_insn(w)) return 0;
        body[n] = w;
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_PREFETCH) {
            body[n] = 0; /* PRFM / PRFUM are hints, as in translate_one. */
            continue;
        }
        if (kind == HV_INSN_COPY) {
            unsigned r = w & 31;
            /* Permit a separate affine pointer update, but reject any other
               observation of the guest base, before or after its first use. */
            if ((w & 0xbfc00000u) == 0x91000000u && ((w >> 5) & 31) == r &&
                r != 31 && !is_stolen(r)) {
                int amount = (w >> 10) & 4095;
                delta[r] += (w & (1u << 30)) ? -amount : amount;
                bumped |= fold_base[n] = 1u << r;
                continue;
            }
            /* A pure memory loop may subtract the byte budget before
               starting its stores. Verify counter independence below. */
            unsigned dec = (w >> 10) & 4095;
            if (memory_only && decrement < 0 && (w & 0x7fc00000u) == 0x71000000u &&
                ((w >> 5) & 31) == r && r != 31 && !is_stolen(r) &&
                dec && !(dec & (dec-1))) {
                decrement = (int)n;
                continue;
            }
            memory_only = 0;
            uint32_t fields = hv_gpr_fields(w);
            for (int f = 0; f < 4; ++f) if (fields & (1u << f)) {
                unsigned reg = hv_field_reg(w, f);
                if (is_stolen(reg)) return 0;
                touched |= 1u << reg;
            }
            continue;
        }
        HvMemOp op;
        if (kind != HV_INSN_MEMORY || hv_mem_decode(w, &op) ||
            op.rn == 31 || is_stolen(op.rn)) return 0;
        if (op.kind == HV_MEM_VEC_MULTI || op.kind == HV_MEM_VEC_SINGLE) {
            if (op.mode != HV_ADDR_BASE && !(op.mode == HV_ADDR_POST && op.rm == 31))
                return 0;
        } else if (!group_op(&op)) return 0;
        if (!op.vec) {
            if (is_stolen(op.rt) || (op.kind == HV_MEM_PAIR && is_stolen(op.rt2))) return 0;
            touched |= 1u << op.rt;
            if (op.kind == HV_MEM_PAIR) touched |= 1u << op.rt2;
        }
        unsigned k = 0;
        while (k < count && streams[k].base != op.rn) ++k;
        if (k == count) {
            if (count == 2) return 0;
            bases |= 1u << op.rn;
            streams[count++].base = op.rn;
        }
        Stream *s = &streams[k];
        int offset = delta[op.rn] + (op.mode == HV_ADDR_POST ? 0 : (int)op.imm);
        if (!(s->read | s->write) || offset < s->lo) s->lo = offset;
        if (!(s->read | s->write) || offset + (int)op.bytes > s->hi)
            s->hi = offset + (int)op.bytes;
        s->read |= op.load;
        s->write |= op.store;
        if (op.mode == HV_ADDR_POST || op.mode == HV_ADDR_PRE) delta[op.rn] += (int)op.imm;
        /* Break the serial writeback chain in pair streams. The offset
           of each access includes all preceding pointer updates. Only
           fold when every access on this stream admits a fixed offset. */
        int unit = 1 << op.size;
        if (op.kind == HV_MEM_PAIR && op.vec && ((w >> 23) & 3) &&
            offset % unit == 0 && offset / unit >= -64 && offset / unit < 64) {
            fold_base[n] = 1u << op.rn;
            fixed[n] = (w & ~((3u << 23) | (127u << 15))) |
                       (2u << 23) | ((uint32_t)(offset / unit) & 127u) << 15;
        } else fold &= ~(1u << op.rn);
    }
    if (!backedge || !count) return 0;
    fold &= bases;
    int counted = 0;
    unsigned counter_shift = 0;
    if (decrement >= 0) {
        uint32_t dec = body[decrement], bit = 1u << (dec & 31);
        if (bases & bit) return 0;
        counter_shift = __builtin_ctz((dec >> 10) & 4095);
        counted = memory_only && !(bumped & ~bases) && !(touched & bit) &&
                  ((inverse == 0x54000000u && !counter_shift) ||
                   inverse == 0x54000003u || inverse == 0x54000009u);
    }
    for (unsigned i = 0; i < count; ++i) {
        Stream *s = &streams[i];
        s->delta = delta[s->base];
        unsigned stride = abs(s->delta);
        if ((touched & (1u << s->base)) || stride < 16 || stride >= 4096 ||
            (stride & (stride - 1)) || s->hi - s->lo > 4096) return 0;
    }

    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t miss[8];
    unsigned guards = 0;
    for (unsigned i = 0; i < count; ++i) {
        Stream *s = &streams[i];
        burst_address(e, s->base, s->lo);
        int dense = !table && !s->write && hv_dense_reads();
        uint32_t slot;
        if (dense) {
            put(e, UBFM_X(7, 6, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
            put(e, ADD_LSL(7, 28, 7, 4));
            slot = HV_CPU_TLB;
        } else slot = put_tlb_slot(e, 7, 6, table);
        for (unsigned k = 0; k < 2; ++k) {
            if (k ? !s->write : !s->read) continue;
            int tmp = (!k && s->write) ? 15 : 6;
            put(e, LDR_X(15, 7, slot + 8 * k));
            if (tmp == 6) put(e, LDR_X(7, 7, slot + (dense ? 8 : 24)));
            miss[guards++] = e->n;
            put(e, 0x3600000fu); /* tbz x15,#0,miss: invalid adjusted tag */
            put(e, SUB_X(15, 6, 15));
            put_add_imm(e, 15, 15, s->hi - s->lo - 1 - HV_TLB_ADJ);
            put(e, UBFM_X(tmp, 15, HV_TLB_PAGE_BITS, 63));
            miss[guards++] = e->n;
            put(e, CBNZ_X(tmp));
        }
        put(e, STR_X(7, 28, HV_CPU_GADDEND + 8 * i));

        /* x15 still holds the last byte's page offset. Remaining bytes in
           ascending order are its complement within the page. Descending
           order needs the first byte's offset. Divide by the stride. Taking
           at most five low quotient bits can only shorten the batch. */
        if (s->delta > 0) put(e, 0xaa2f03efu); /* mvn x15,x15 */
        else put_add_imm(e, 15, 15, 1 - (s->hi - s->lo));
        unsigned shift = __builtin_ctz((unsigned)abs(s->delta));
        unsigned top = shift + 4 < HV_TLB_PAGE_BITS ? shift + 4 : HV_TLB_PAGE_BITS - 1;
        put(e, UBFM_X(15, 15, shift, top));
        if (!i && count == 2) put(e, STR_X(15, 28, HV_CPU_GADDEND + 16));
    }
    /* From here on, every access in the batch is known to hit RAM. No
       changes to architectural registers or flags before the last guard. */
    if (count == 2) {
        if (!counted) put(e, 0xd53b4206u); /* mrs x6,nzcv */
        put(e, LDR_X(7, 28, HV_CPU_GADDEND + 16));
        put(e, 0xeb0701ffu); /* cmp x15,x7 */
        put(e, 0x9a8731efu); /* csel x15,x15,x7,lo */
        if (!counted) put(e, 0xd51b4206u); /* msr nzcv,x6 */
    }
    for (unsigned i = 0; i < count; ++i) {
        unsigned r = streams[i].base;
        put(e, LDR_X(6, 28, HV_CPU_GADDEND + 8 * i));
        put(e, ADD_LSL(r, r, 6, 0));
    }
    if (counted) {
        /* For SUBS #step then B.HS, C/step additional iterations are
           possible. B.HI uses (C-1)/step if C>0 and zero otherwise.
           SUBS #1 then B.NE uses modulo-width C-1, even at zero.
           Replay the last subtraction to obtain exact W/X and NZCV. */
        uint32_t dec = body[decrement], r = dec & 31, sf = dec & 0x80000000u;
        if (inverse == 0x54000003u) {
            put(e, UBFM_X(6, r, counter_shift, (sf ? 63 : 31)));
        } else {
            put(e, sf | 0x51000406u | (r << 5)); /* sub w/x6,w/xN,#1 */
            if (inverse == 0x54000009u) {
                put(e, sf | 0x35000040u | r); /* cbnz w/xN,+8 */
                put(e, MOV_X(6, 31));
                if (counter_shift) put(e, UBFM_X(6, 6, counter_shift, 63));
            }
        }
        put(e, 0xeb0f00dfu);                  /* cmp x6,x15 */
        put(e, 0x9a8f30cfu);                  /* csel x15,x6,x15,lo */
        put(e, sf | 0x4b0f0000u | (counter_shift << 10) | (r << 5) | r);
        put(e, dec);
    }
    uint32_t loop = e->n;
    for (unsigned j = 0; j < n; ++j) {
        if (counted && (int)j == decrement) continue;
        uint32_t word = (fold & fold_base[j]) ? fixed[j] : body[j];
        if (word) put(e, word);
    }
    for (unsigned i = 0; i < count; ++i) {
        Stream *s = &streams[i];
        if (fold & (1u << s->base)) put_add_imm(e,s->base,s->base,s->delta);
    }
    uint32_t done = e->n;
    if (!counted) put(e, inverse);
    put_add_imm(e, 15, 15, -1);
    put(e, 0xb6f8000fu); /* tbz x15,#63,loop */
    plink(e, e->n - 1, 0, loop, 0);
    page_loop_restore(e, streams, count);
    if (counted) {
        done = e->n;
        put(e, inverse);
    }
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
    put(e, 0x35000000u | 6);
    put_ool(e, (Ool){.kind = OOL_POLL, .pc = e->block_va});
    put(e, B_OP);
    plink(e, e->n - 1, 0, 0, 0);
    link_here(e, done, 0);
    if (!counted) page_loop_restore(e, streams, count);
    e->cur_pc = e->block_va + 4 * n;
    put_branch_exit(e, e->cur_pc + 4, 1);
    for (unsigned i = 0; i < guards; ++i) link_here(e, miss[i], 0);
    e->cur_pc = e->block_va;
    return 1;
}
