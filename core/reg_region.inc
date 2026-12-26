/* Register allocation over straight-line memory/ALU regions. A failed
   permission or extent check branches to the original scalar translation.
   Past those checks there are no helpers, exits or faulting guest accesses,
   so live ranges can extend across loads and stores without a state save. */
static unsigned reg_region(Emit *e, const uint32_t *code, unsigned left) {
    enum { LIMIT = 24 };
    if (left < 4 || e->ngrp == MAX_GROUPS || e->slow_mem || e->m->trace ||
        e->n + 192 >= MAX_WORDS || e->nool + 4 >= MAX_OOL ||
        hv_classify(code[0]) != HV_INSN_MEMORY) return 0;

    uint32_t words[LIMIT], used = 0, live_in = 0, defined = 0;
    uint8_t fields[LIMIT];
    unsigned n = 0, accesses = 0, last_mem = 0;
    int base = -1, lo = 0, hi = 0, read = 0, write = 0, interleaved = 0;
    const uint32_t stolen = (1u << 6) | (1u << 7) | (1u << 15) | (1u << 18) | (1u << 28);
    uint32_t shared = 0;
    for (; n < left && n < LIMIT; n++) {
        uint64_t pc = e->cur_pc + 4ull * n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2) break;
        uint32_t w = code[n], src = 0, dst = 0, f;
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_MEMORY) {
            HvMemOp op;
            if (hv_mem_decode(w, &op) || !group_op(&op) || op.mode != HV_ADDR_OFFSET ||
                (op.vec && (e->flags & HV_BLOCK_FPOFF)) ||
                (n && (op.rn != base || (defined & (1u << op.rn))))) break;
            int start = (int)op.imm, end = start + (int)op.bytes;
            if (n && lo < start) start = lo;
            if (n && hi > end) end = hi;
            if (end - start > 4096 || (end - start > 512 && (read || op.load) && (write || op.store))) break;
            lo = start;
            hi = end;
            base = op.rn;
            read |= op.load;
            write |= op.store;
            if (accesses < n) interleaved = 1;
            accesses++;
            last_mem = n;
            /* Only the address operand sees the translated base. The guest
               base remains visible to integer operations and store data. */
            w = hv_field_set(w, 1, 15);
            f = 0;
            if (!op.vec) {
                f = HV_FIELD_RD | (op.kind == HV_MEM_PAIR ? HV_FIELD_RA : 0);
                uint32_t data = (1u << op.rt) | (op.kind == HV_MEM_PAIR ? 1u << op.rt2 : 0);
                if (op.load) dst = data & 0x7fffffffu; /* XZR never writes SP */
                else src = data;
            }
        } else if (kind == HV_INSN_COPY && !is_fp_insn(w) && n && n - last_mem <= 8) {
            f = hv_gpr_fields(w);
            if (!f) break;
            for (int k = 1; k < 4; k++)
                if (f & (1u << k)) src |= 1u << hv_field_reg(w, k);
            if ((f & HV_FIELD_RD) && ((w & 31) != 31 || (f & HV_FIELD_RD_SP))) {
                dst = 1u << (w & 31);
                /* MOVK and BFM read their destination before defining it. */
                if ((w & 0x7f800000u) == 0x72800000u || (w & 0x7f800000u) == 0x33000000u)
                    src |= dst;
            }
            shared |= src & defined & stolen;
        } else break;
        words[n] = w;
        fields[n] = f;
        live_in |= src & ~defined;
        defined |= dst;
        used |= src | dst;
    }
    /* Leave pure bursts to the compact burst emitter. For a trailing ALU
       chain require a resident value worth carrying across the boundary. */
    if (accesses < 3 || (!interleaved && !shared) || (hi - lo > 512 && accesses < 5)) return 0;

    /* x15 is the host base. Use x6/x7 first, then spill at most three
       unrelated host registers once each for the entire region. */
    uint32_t mapped = used & stolen;
    uint32_t busy = (used & ~stolen) | (1u << base) | (1u << 15);
    uint8_t host[32], regs[5];
    int count = 0;
    for (uint32_t bits = mapped; bits; bits &= bits - 1) {
        int r = pick(&busy);
        if (r < 0) return 0;
        regs[count++] = host[__builtin_ctz(bits)] = (uint8_t)r;
    }

    commit_registers(e);
    unsigned id = e->ngrp++;
    e->grp[id] = (Group){.first = e->cur_i, .last = e->cur_i + last_mem,
                         .end = e->cur_i + n - 1, .live = 1};
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    burst_address(e, base, lo);
    if (read && write) {
        /* One page and one TLB lookup. Require an exact read match, then
           prove the write tag is identical. Keep the guest's NZCV intact. */
        uint32_t off = put_tlb_slot(e, 7, 6, table);
        put(e, LDR_X(15, 7, off));
        put(e, SUB_X(6, 6, 15));
        put_add_imm(e, 6, 6, hi - lo - 1 - HV_TLB_ADJ);
        put(e, UBFM_X(6, 6, HV_TLB_PAGE_BITS, 63));
        put(e, CBNZ_X(6));
        put_ool(e, (Ool){.kind = OOL_GROUP, .pc = id});
        put(e, LDR_X(6, 7, off + 8));
        put(e, SUB_X(6, 6, 15));
        put(e, CBNZ_X(6));
        put_ool(e, (Ool){.kind = OOL_GROUP, .pc = id});
        put(e, LDR_X(15, 7, off + 24));
    } else if (hi - lo <= 512) {
        burst_guard(e, table, write, hi - lo - 1 - HV_TLB_ADJ, id);
    } else {
        /* At most two adjacent pages, one access type, equal addends. */
        burst_guard(e, table, write, -HV_TLB_ADJ, id);
        put(e, STR_X(15, 28, HV_CPU_GADDEND));
        burst_address(e, base, hi - 1);
        burst_guard(e, table, write, -HV_TLB_ADJ, id);
        put(e, LDR_X(6, 28, HV_CPU_GADDEND));
        put(e, SUB_X(6, 6, 15));
        put(e, CBNZ_X(6));
        put_ool(e, (Ool){.kind = OOL_GROUP, .pc = id});
    }
    put(e, base == 31 ? ADD_EXT(15, 31, 15, 3, 0) : ADD_LSL(15, base, 15, 0));
    spill(e, regs, count);
    for (uint32_t bits = mapped & live_in; bits; bits &= bits - 1) {
        int r = __builtin_ctz(bits);
        put(e, LDR_X(host[r], 28, slot_of(r)));
    }
    for (unsigned i = 0; i < n; i++) {
        uint32_t w = words[i];
        for (int k = 0; k < 4; k++) {
            if (!(fields[i] & (1u << k))) continue;
            int r = hv_field_reg(w, k);
            if (mapped & (1u << r)) w = hv_field_set(w, k, host[r]);
        }
        put(e, w);
    }
    for (uint32_t bits = mapped & defined; bits; bits &= bits - 1) {
        int r = __builtin_ctz(bits);
        put(e, STR_X(host[r], 28, slot_of(r)));
    }
    unspill(e, regs, count);
    return n;
}
