// SPDX-License-Identifier: GPL-2.0-or-later
/* A matched LL/SC sequence can use the host exclusive monitor for its
   entire lifetime. Keep the window short, with no other memory operations,
   helper calls, branches or spills. The guest owns the status and retry. */
static int exclusive_alu(uint32_t w, unsigned base) {
    if ((w & 0x1f800000u) == 0x11000000u) {
        /* ADD/SUB immediate. Exclude uses of SP. */
        if ((w & 31) == 31 || ((w >> 5) & 31) == 31) return 0;
    } else if ((w & 0x1f000000u) == 0x0a000000u ||
               (w & 0x1f200000u) == 0x0b000000u) {
        /* Logical or ADD/SUB shifted register. */
        if (!(w >> 31) && (w & (1u << 15))) return 0;
        if ((w & (1u << 24)) && ((w >> 22) & 3) == 3) return 0;
    } else if ((w & 0x1f800000u) == 0x12000000u) {
        /* Logical immediate. Reject reserved bitmask encodings and SP. */
        unsigned n = (w >> 22) & 1, s = (w >> 10) & 63;
        unsigned bits = (n << 6) | (~s & 63);
        if ((w & 31) == 31 || (!(w >> 31) && n) || bits < 2) return 0;
        unsigned levels = (1u << (31 - __builtin_clz(bits))) - 1;
        if ((s & levels) == levels) return 0;
    } else return 0;

    if ((w & 31) == base) return 0;
    uint32_t fields = hv_gpr_fields(w);
    for (int f = 0; f < 4; ++f)
        if ((fields & (1u << f)) && is_stolen(hv_field_reg(w, f))) return 0;
    return 1;
}

static unsigned exclusive_region(Emit *e, const uint32_t *code, unsigned left) {
    /* Match only architecturally defined encodings, including the fixed
       Rs and Rt2 fields. LDXP/STXP require 32- or 64-bit elements. */
    if (left < 2) return 0;
    uint32_t load = code[0];
    int pair = (load & 0xbfff0000u) == 0x887f0000u;
    if (!pair && (load & 0x3fff7c00u) != 0x085f7c00u) return 0;
    if (e->slow_mem || e->m->trace || e->ngrp >= MAX_GROUPS ||
        e->n + 128 >= MAX_WORDS || e->nool + 4 >= MAX_OOL || getenv("HV_C_EXCL")) return 0;
    unsigned rn = (load >> 5) & 31, rt = load & 31, rt2 = (load >> 10) & 31;
    if (rn == 31 || rn == rt || is_stolen(rt) ||
        (pair && (rt2 == rn || rt2 == rt || is_stolen(rt2)))) return 0;

    uint32_t alu[4], store = 0;
    unsigned count = 0;
    for (unsigned i = 1; i < left && i <= 5; ++i) {
        uint64_t pc = e->cur_pc + 4ull * i;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = code[i];
        if (pair ? (w & 0xbfe00000u) == 0x88200000u
                 : (w & 0x3fe07c00u) == 0x08007c00u) {
            store = w;
            count = i + 1;
            break;
        }
        if (i > 4 || !exclusive_alu(w, rn)) return 0;
        alu[i - 1] = w;
    }
    if (!count || (store >> 30) != (load >> 30) || ((store >> 5) & 31) != rn) return 0;
    unsigned status = (store >> 16) & 31, data = store & 31, data2 = (store >> 10) & 31;
    if (status == 31 || status == rn || status == data || is_stolen(data) ||
        (pair && (status == data2 || is_stolen(data2)))) return 0;

    commit_registers(e);
    unsigned id = e->ngrp++, last = e->cur_i + count - 1;
    e->grp[id] = (Group){.first=e->cur_i, .last=last, .end=last, .live=1};
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    unsigned size = (load >> 30) + pair; /* log2 of full access width */
    int saved_base = is_stolen(rn);
    unsigned addr = saved_base ? 6 : rn;
    if (saved_base) put(e, LDR_X(addr, 28, slot_of(rn)));
    uint32_t off = put_tlb_slot(e, 7, addr, table);

    /* Compare BOTH tags to page VA minus ADJ. Retaining the low alignment
       bits in the expected tag also rejects a misaligned VA. Naturally
       aligned exclusives cannot span two pages. No instruction sets NZCV. */
    put(e, LDR_X(15, 7, off));
    put(e, 0x92400000u | (64u - HV_TLB_PAGE_BITS) << 16 |
           (63u - HV_TLB_PAGE_BITS + size) << 10 | addr << 5 | 6u);
    put(e, 0xd1000000u | HV_TLB_ADJ << 10 | 6u << 5 | 6u);
    for (unsigned write = 0; write < 2; ++write) {
        if (write) put(e, LDR_X(15, 7, off + 8));
        put(e, 0xca000000u | 6u << 16 | 15u << 5 | 15u); /* eor x15,x15,x6 */
        put(e, CBNZ_X(15));
        put_ool(e, (Ool){.kind=OOL_GROUP, .pc=id});
    }
    put(e, LDR_X(15, 7, off + 24));
    if (saved_base) put(e, LDR_X(addr, 28, slot_of(rn)));
    put(e, ADD_LSL(15, addr, 15, 0));
    if (size) {
        put(e, UBFM_X(6, 15, 0, size - 1));
        put(e, CBNZ_X(6));
        put_ool(e, (Ool){.kind=OOL_GROUP, .pc=id});
    }

    /* A retry loop with no observable failure path can be linearized as
       one atomic operation. Require a matching CBNZ to this exact LDXR,
       an in-place ADD/SUB, and no other register or flag effects.
       Keep the actual CBNZ for the scalar fallback. */
    uint64_t latch = e->cur_pc + 12;
    int fetch_add = !pair && count == 3 && left >= 4 && data == rt && rt != 31 &&
        latch != e->m->stop_pc && latch != e->m->stop_pc2 &&
        (alu[0] & 0xbfc003ffu) == ((size == 3 ? 0x91000000u : 0x11000000u) | rt << 5 | rt) &&
        (code[3] & 0x7fffffffu) == (0x35000000u | (0x7fffdu << 5) | status);
    if (fetch_add) {
        put(e, 0xd2800007u | ((alu[0] >> 10) & 4095) << 5); /* movz x7, #amount */
        if (alu[0] & (1u << 30)) put(e, 0xcb0703e7u);       /* neg x7,x7 */
        put(e, size << 30 | 0x38e701e0u | rt);              /* ldaddal x7, rt, [x15] */
        put(e, alu[0]); /* reconstruct the full register, even for byte/halfword stores */
        put(e, is_stolen(status) ? STR_X(31,28,slot_of(status)) : MOV_X(status,31));
    } else {
        if (is_stolen(status)) store = hv_field_set(store, 2, 7);
        put(e, hv_field_set(load, 1, 15));
        for (unsigned j = 0; j < count - 2; ++j) put(e, alu[j]);
        put(e, hv_field_set(store, 1, 15));
        if (is_stolen(status)) put(e, STR_X(7, 28, slot_of(status)));
    }
    put(e, 0x92800006u); /* movn x6,#0 */
    put(e, STR_X(6, 28, HV_CPU_EXCL_ADDR));
    return count;
}
