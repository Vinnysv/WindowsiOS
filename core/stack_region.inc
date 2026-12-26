// SPDX-License-Identifier: GPL-2.0-or-later
/* Turn a frame save or restore into one checked host address plus a set
   of independent, constant-offset operations. The live SP stays virtual.
   Compute frame pointers from its entry value and fold every implicit or
   explicit SP update into one final write. A miss starts at the original
   instruction, with all writebacks and partial faults handled in order. */
static unsigned stack_region(Emit *e, const uint32_t *code, unsigned left) {
    enum { FRAME_LIMIT = 12 };
    if (left < 2 || ((code[0] >> 5) & 31) != 31 || e->ngrp >= MAX_GROUPS ||
        e->slow_mem || e->m->trace || e->flat || e->m->stop_hook ||
        e->n + 96 >= MAX_WORDS || e->nool + 4 >= MAX_OOL) return 0;
    struct FrameOp {
        uint32_t word;
        int offset;
        HvMemOp mem;
    } ops[FRAME_LIMIT];
    int lo = 0, hi = 0, delta = 0, store = 0;
    unsigned n = 0, accesses = 0;
    for (; n < left && n < FRAME_LIMIT; ++n) {
        uint64_t pc = e->cur_pc + 4ull * n;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2 ||
            (pc >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS)) break;
        uint32_t w = code[n];
        struct FrameOp *f = &ops[n];
        if (n && (w & 0xbfc003e0u) == 0x910003e0u) { /* ADD/SUB Xd|SP, SP, #imm12 */
            int imm = (int)((w >> 10) & 4095);
            int off = delta + ((w & (1u << 30)) ? -imm : imm);
            if (off < -4095 || off > 4095) break;
            f->word = 0;
            f->offset = off;
            f->mem.rt = w & 31;
            if (f->mem.rt == 31) delta = off;
            continue;
        }
        HvMemOp *op = &f->mem;
        if (((w >> 5) & 31) != 31 || hv_classify(w) != HV_INSN_MEMORY ||
            hv_mem_decode(w, op) || !group_op(op) ||
            (op->vec && (e->flags & HV_BLOCK_FPOFF)) ||
            (op->load && op->kind == HV_MEM_PAIR && op->rt == op->rt2) ||
            (accesses && op->store != store)) break;
        int off = delta + (op->mode == HV_ADDR_POST ? 0 : (int)op->imm);
        int start = accesses && lo < off ? lo : off;
        int end = off + (int)op->bytes;
        if (accesses && hi > end) end = hi;
        int next = delta + (op->mode == HV_ADDR_OFFSET ? 0 : (int)op->imm);
        if (end - start > 512 || next < -4095 || next > 4095) break;
        f->word = w;
        f->offset = off;
        lo = start;
        hi = end;
        delta = next;
        store = op->store;
        ++accesses;
    }
    if (accesses < 2) return 0;

    /* A relocated offset must remain representable. Preserve LDNP/STNP
       mode, and turn pre/post-index into ordinary signed-offset pairs or
       scaled singles without changing their data width or extension. */
    for (unsigned i = 0; i < n; ++i) {
        struct FrameOp *f = &ops[i];
        if (!f->word) continue;
        HvMemOp *op = &f->mem;
        unsigned bytes = (unsigned)(f->offset - lo);
        if (bytes & ((1u << op->size) - 1)) return 0;
        unsigned scaled = bytes >> op->size;
        uint32_t w = hv_field_set(f->word, 1, 15);
        if (op->kind == HV_MEM_PAIR) {
            if (scaled > 63) return 0;
            uint32_t mode = (w & (3u << 23)) ? 2u << 23 : 0;
            w = (w & ~((3u << 23) | (127u << 15))) | mode | (scaled << 15);
        } else {
            w = (w & ~(4095u << 10)) | (1u << 24) | (scaled << 10);
        }
        f->word = w;
    }

    commit_registers(e);
    unsigned id = e->ngrp++, end = e->cur_i + n - 1;
    e->grp[id] = (Group){.first = e->cur_i, .last = end, .end = end, .live = 1};
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    burst_address(e, 31, lo);
    int dense = !table && !store && hv_dense_reads();
    uint32_t slot;
    if (dense) {
        put(e, UBFM_X(7, 6, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
        put(e, ADD_LSL(7, 28, 7, 4));
        slot = HV_CPU_TLB;
    } else slot = put_tlb_slot(e, 7, 6, table);
    put(e, LDR_X(15, 7, slot + (store ? 8 : 0)));
    put(e, LDR_X(7, 7, slot + (dense ? 8 : 24)));
    /* A valid tag is page minus 15 (odd). The invalid sentinel is even.
       The slot selects the first page, the checked byte closes the span. */
    put(e, 0x3600000fu); /* tbz x15,#0,miss */
    put_ool(e, (Ool){.kind = OOL_GROUP, .pc = id});
    put(e, SUB_X(15, 6, 15));
    put_add_imm(e, 15, 15, hi - lo - 1 - HV_TLB_ADJ);
    put(e, UBFM_X(15, 15, HV_TLB_PAGE_BITS, 63));
    put(e, CBNZ_X(15));
    put_ool(e, (Ool){.kind = OOL_GROUP, .pc = id});
    put(e, ADD_LSL(15, 6, 7, 0));

    for (unsigned i = 0; i < n; ++i) {
        const struct FrameOp *f = &ops[i];
        const HvMemOp *op = &f->mem;
        if (!f->word) {
            if (op->rt == 31) continue;
            unsigned dst = is_stolen(op->rt) ? 6 : op->rt;
            if (f->offset) put_add_imm(e, dst, 31, f->offset);
            else put(e, ADD_SP_TO(dst));
            if (is_stolen(op->rt)) put(e, STR_X(6, 28, slot_of(op->rt)));
            continue;
        }
        uint32_t w = f->word;
        int a = !op->vec && is_stolen(op->rt);
        int b = !op->vec && op->kind == HV_MEM_PAIR && is_stolen(op->rt2);
        if (a) w = hv_field_set(w, 0, 6);
        if (b) w = hv_field_set(w, 3, 7);
        if (a && store) put(e, LDR_X(6, 28, slot_of(op->rt)));
        if (b && store) put(e, LDR_X(7, 28, slot_of(op->rt2)));
        put(e, w);
        if (a && !store) put(e, STR_X(6, 28, slot_of(op->rt)));
        if (b && !store) put(e, STR_X(7, 28, slot_of(op->rt2)));
    }
    if (delta) put_add_imm(e, 31, 31, delta);
    return n;
}
