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
        check_exits_always() || e->m->jit.capacity < 4096 ||
        hv_classify(code[0]) != HV_INSN_MEMORY) return 0;

    Stream streams[2] = {0};
    uint32_t body[LIMIT], touched = 0, backedge = 0, inverse = 0;
    unsigned count = 0, n = 0;
    int memory_only = 1, decrement = -1;
    for (; n < max && n < LIMIT; ++n) {
        uint64_t pc = e->block_va + 4 * n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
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
        if (kind == HV_INSN_COPY) {
            /* Permit a separate affine pointer update, but reject any other
               observation of the guest base, before or after its first use. */
            if ((w & 0xbfc00000u) == 0x91000000u && ((w >> 5) & 31) == (w & 31)) {
                unsigned k = 0;
                while (k < count && (unsigned)streams[k].base != (w & 31)) ++k;
                if (k < count) {
                    int amount = (w >> 10) & 4095;
                    streams[k].delta += (w & (1u << 30)) ? -amount : amount;
                    continue;
                }
            }
            /* A pure memory loop with a dedicated decreasing trip count
               needs only one loop branch, even if the trip count is zero
               on entry and subtraction wraps around. */
            unsigned r = w & 31;
            if (memory_only && (w & 0x7ffffc00u) == 0x71000400u &&
                ((w >> 5) & 31) == r && r != 31 && !(touched & (1u << r)))
                decrement = (int)n;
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
            streams[count++].base = op.rn;
        }
        Stream *s = &streams[k];
        int offset = s->delta + (op.mode == HV_ADDR_POST ? 0 : (int)op.imm);
        if (!(s->read | s->write) || offset < s->lo) s->lo = offset;
        if (!(s->read | s->write) || offset + (int)op.bytes > s->hi)
            s->hi = offset + (int)op.bytes;
        s->read |= op.load;
        s->write |= op.store;
        if (op.mode == HV_ADDR_POST || op.mode == HV_ADDR_PRE) s->delta += (int)op.imm;
    }
    if (!backedge || !count) return 0;
    int counted = decrement == (int)n - 1 && inverse == 0x54000000u; /* SUBS + B.NE */
    for (unsigned i = 0; i < count; ++i) {
        Stream *s = &streams[i];
        unsigned stride = abs(s->delta);
        if ((touched & (1u << s->base)) || stride < 16 || stride >= 4096 ||
            (stride & (stride - 1)) || s->hi - s->lo > 4096) return 0;
    }

    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t miss[4];
    unsigned guards = 0;
    for (unsigned i = 0; i < count; ++i) {
        Stream *s = &streams[i];
        burst_address(e, s->base, s->lo);
        uint32_t slot = put_tlb_slot(e, 7, 6, table);
        for (unsigned k = 0; k < 2; ++k) {
            if (k ? !s->write : !s->read) continue;
            int tmp = (!k && s->write) ? 15 : 6;
            put(e, LDR_X(15, 7, slot + 8 * k));
            put(e, SUB_X(15, 6, 15));
            put_add_imm(e, 15, 15, s->hi - s->lo - 1 - HV_TLB_ADJ);
            put(e, UBFM_X(tmp, 15, HV_TLB_PAGE_BITS, 63));
            miss[guards++] = e->n;
            put(e, CBNZ_X(tmp));
        }
        put(e, LDR_X(7, 7, slot + 24));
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
        /* Clamp additional iterations to unsigned (counter - 1). Compute
           the counter and NZCV as of the last SUBS. The body reads neither. */
        uint32_t dec = body[n - 1], r = dec & 31, sf = dec & 0x80000000u;
        put(e, sf | 0x51000406u | (r << 5)); /* sub w/x6,w/xN,#1 */
        put(e, 0xeb0f00dfu);                  /* cmp x6,x15 */
        put(e, 0x9a8f30cfu);                  /* csel x15,x6,x15,lo */
        put(e, sf | 0x4b0f0000u | (r << 5) | r); /* sub w/xN,w/xN,w/x15 */
        put(e, dec);
    }
    uint32_t loop = e->n;
    for (unsigned j = 0; j < n - counted; ++j) put(e, body[j]);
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
