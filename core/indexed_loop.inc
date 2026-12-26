// SPDX-License-Identifier: GPL-2.0-or-later
/* Compile an array traversal using the original index, preserving uses of
   both the current and next index. Only the base of register-offset memory
   instructions is replaced. One permission check per direction covers all
   iterations up to the page edge or the next interrupt poll.

   A short, proven trip count admits the original native backedge, without
   a per-iteration budget. A second version handles other branch conditions,
   long traversals and page tails. */
static int indexed_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 24 };
    if (max < 3 || e->n || e->nogroup != 2 || e->slow_mem || e->no_ijc ||
        e->flat || e->m->trace || check_exits_always()) return 0;
    uint32_t body[LIMIT], written = 0, memory = 0;
    unsigned n, base = 31, index = 31, scale = 0, bytes = 0;
    unsigned last_mem = 0, read = 0, write = 0;
    int last_def[32];
    for (int i = 0; i < 32; ++i) last_def[i] = -1;
    unsigned index_update = 0;
    if (max > LIMIT) max = LIMIT;
    for (n = 0; n < max; ++n) {
        uint64_t pc = e->block_va + 4ull*n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2 ||
            (pc >> HV_TLB_PAGE_BITS) != (e->block_va >> HV_TLB_PAGE_BITS)) return 0;
        uint32_t w = body[n] = code[n];
        if ((w & 0xff000010u) == 0x54000000u && (w & 15) < 14 &&
            sext(w >> 5, 19) == -(int64_t)n) break;
        HvInsnKind kind = hv_classify(w);
        int dst = 31;
        if (kind == HV_INSN_MEMORY) {
            HvMemOp op;
            if ((w & 0x3b200c00u) != 0x38200800u || hv_mem_decode(w, &op) ||
                op.kind != HV_MEM_SINGLE || op.mode != HV_ADDR_REG ||
                op.ext != 3 || op.rn == 31 || op.rm == 31 || op.rm == op.rn ||
                is_stolen(op.rm) || op.align || op.unpriv ||
                (op.vec ? (e->flags & HV_BLOCK_FPOFF) : is_stolen(op.rt))) return 0;
            if (!memory) {
                base = op.rn;
                index = op.rm;
                scale = op.shift;
                if (written & (1u << index)) return 0;
            }
            if (op.rn != base || op.rm != index || op.shift != scale) return 0;
            if (op.bytes > bytes) bytes = op.bytes;
            read |= op.load;
            write |= op.store;
            last_mem = n;
            memory |= 1u << n;
            if (op.load && !op.vec) dst = op.rt;
            body[n] = hv_field_set(w, 1, 6);
        } else if (kind == HV_INSN_COPY && !is_fp_insn(w)) {
            uint32_t fields = hv_gpr_fields(w);
            if (!fields) return 0;
            for (int f = 0; f < 4; ++f)
                if ((fields & (1u << f)) && is_stolen(hv_field_reg(w, f))) return 0;
            if (fields & HV_FIELD_RD) dst = w & 31;
        } else return 0;
        if (dst != 31) {
            if (dst == (int)index) {
                if (written & (1u << index)) return 0;
                index_update = n;
            }
            written |= 1u << dst;
            last_def[dst] = (int)n;
        }
    }
    if (n == max || !memory || index_update <= last_mem || (written & (1u << base))) return 0;

    /* The only write to the index is ADD/SUB Xi,Xi,#step, or a MOV of
       the result. For a MOV, require the source's final definition to
       dominate it. No interior jumps are admitted. */
    uint32_t bump = body[index_update];
    unsigned next = index, bump_at = index_update;
    if ((bump & 0xffe0ffe0u) == 0xaa0003e0u) {
        next = (bump >> 16) & 31;
        if (last_def[next] < 0 || (unsigned)last_def[next] >= index_update) return 0;
        bump_at = (unsigned)last_def[next];
        bump = body[bump_at];
    }
    unsigned step = (bump >> 10) & 4095;
    if ((bump & 0xbfc003ffu) != (0x91000000u | index << 5 | next) ||
        !step || (step & (step-1))) return 0;
    int reverse = (bump >> 30) & 1;
    unsigned shift = scale + __builtin_ctz(step);
    if (shift >= HV_TLB_PAGE_BITS) return 0;

    /* Find a final flag producer CMP Xi',bound (or reversed). Only
       memory operations and the induction MOV can intervene before NE. */
    unsigned cmp_at = n - 1;
    while (cmp_at > bump_at && ((memory & (1u << cmp_at)) ||
           (next != index && cmp_at == index_update))) --cmp_at;
    uint32_t cmp = body[cmp_at];
    unsigned lhs = (cmp >> 5) & 31, rhs = (cmp >> 16) & 31;
    int bound = -1, constant = 0;
    if (step == 1 && cmp_at > bump_at && (body[n] & 15) == 1) {
        if ((cmp & 0xffe0fc1fu) == 0xeb00001fu) {
            if (lhs == next) bound = rhs;
            else if (rhs == next) bound = lhs;
            if (bound >= 0 && (written & (1u << bound))) bound = -1;
        } else if ((cmp & 0xffc003ffu) == (0xf100001fu | next << 5)) {
            constant = (cmp >> 10) & 4095;
            bound = 31;
        }
    }

    unsigned bits = n <= 15 ? 6 : 5;
    if (bits > HV_TLB_PAGE_BITS - shift) bits = HV_TLB_PAGE_BITS - shift;
    if (bits < 2) return 0;
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t miss[4];
    unsigned guards = 0;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
    put(e, 0x35000006u);
    put_ool(e, (Ool){.kind=OOL_POLL,.pc=e->block_va});
    if (is_stolen(base)) put(e, LDR_X(6,28,slot_of(base)));
    unsigned src = is_stolen(base) ? 6 : base;
    put(e, ADD_LSL(6,src,index,scale));
    uint32_t off = put_tlb_slot(e,7,6,table);
    for (unsigned k = 0; k < 2; ++k) {
        if (k ? !write : !read) continue;
        put(e, LDR_X(15,7,off+8*k));
        miss[guards++] = e->n;
        put(e, 0x3600000fu); /* tbz x15,#0,miss: invalid tag */
        put(e, SUB_X(15,6,15));
        put_add_imm(e,15,15,(int)bytes-1-HV_TLB_ADJ);
        int check = (!k && write) ? 7 : 6;
        put(e, UBFM_X(check,15,HV_TLB_PAGE_BITS,63));
        miss[guards++] = e->n;
        put(e, CBNZ_X(check));
        if (!k && write) off = put_tlb_slot(e,7,6,table);
    }
    /* x15 is the last byte's page offset. Retain the translation of the
       original base in x6, letting guest index arithmetic run unmodified. */
    put(e, LDR_X(7,7,off+24));
    if (is_stolen(base)) put(e, LDR_X(6,28,slot_of(base)));
    put(e, ADD_LSL(6,src,7,0));
    if (reverse) put_add_imm(e,15,15,1-(int)bytes);
    else put(e, 0xaa2f03efu); /* mvn x15,x15 */
    put(e, UBFM_X(15,15,shift,HV_TLB_PAGE_BITS-1));

    uint32_t short_done = 0;
    if (bound >= 0) {
        /* q additional iterations are safe. d=remaining-1 must fit in
           the poll budget, then d<=q. This also handles unsigned wrap. */
        if (bound == 31 && constant) {
            put(e, 0xd2800007u | (uint32_t)constant << 5);
            bound = 7;
        }
        put(e, reverse ? SUB_X(7,index,bound) : SUB_X(7,bound,index));
        put_add_imm(e,7,7,-1);
        put(e, UBFM_X(7,7,bits,63));
        uint32_t large = e->n;
        put(e, CBNZ_X(7));
        if (constant) put(e, 0xd2800007u | (uint32_t)constant << 5);
        put(e, reverse ? SUB_X(7,index,bound) : SUB_X(7,bound,index));
        put_add_imm(e,7,7,-1);
        put(e, SUB_X(7,15,7));
        uint32_t tail = e->n;
        put(e, 0xb7f80007u); /* tbnz x7,#63,batch */
        for (unsigned j=0; j<n; ++j) put(e,body[j]);
        put(e,body[n]); /* exact displacement into this unexpanded body */
        short_done = e->n;
        put(e, B_OP);
        link_here(e,large,0);
        link_here(e,tail,0);
    }
    /* Taking just the low bits can shorten a batch but cannot extend it.
       SUB, TBZ and all setup instructions leave guest NZCV untouched. */
    put(e, UBFM_X(15,15,0,bits-1));
    uint32_t head=e->n;
    for (unsigned j=0; j<n; ++j) put(e,body[j]);
    uint32_t done=e->n;
    put(e,body[n]^1u);
    put_add_imm(e,15,15,-1);
    put(e,0xb6f8000fu);
    plink(e,e->n-1,0,head,0);
    put(e,B_OP | ((0u-e->n)&0x3ffffffu));
    link_here(e,done,0);
    if (short_done) link_here(e,short_done,0);
    e->cur_pc=e->block_va + 4ull*n;
    put_branch_exit(e,e->cur_pc+4,1);
    e->cur_pc=e->block_va;
    for (unsigned i=0; i<guards; ++i) link_here(e,miss[i],0);
    return 1;
}
