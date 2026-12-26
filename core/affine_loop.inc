/* Sort the byte intervals swept out by the loop's individual reads.
   Merge overlapping intervals: wherever the page boundary falls, the
   whole cluster must be on one side or this version cannot be used.
   Keep the three largest remaining gaps to bound register pressure. */
enum { AFFINE_GROUPS = 4, AFFINE_LIMIT = 32 };
typedef struct {
    int lo, hi;
    uint32_t reads;
} AffineSpan;

static unsigned affine_merge_spans(AffineSpan *span, unsigned count) {
    for (unsigned i = 1; i < count; i++) {
        AffineSpan s = span[i];
        unsigned j = i;
        while (j && span[j - 1].lo > s.lo) {
            span[j] = span[j - 1];
            --j;
        }
        span[j] = s;
    }
    while (count > 1) {
        unsigned nearest = 0;
        for (unsigned i = 1; i + 1 < count; i++)
            if (span[i + 1].lo - span[i].hi < span[nearest + 1].lo - span[nearest].hi) nearest = i;
        AffineSpan *a = &span[nearest];
        if (a[1].lo > a->hi + 1 && count <= AFFINE_GROUPS) break;
        if (a[1].hi > a->hi) a->hi = a[1].hi;
        a->reads |= a[1].reads;
        --count;
        for (unsigned j = nearest + 1; j < count; j++) span[j] = span[j + 1];
    }
    return count;
}

/* Entry has a verified low-page displacement in gaddend[0] and a
   verified high-page displacement in x7. Each cluster is contained in
   this two-page span. Bit 12 of its endpoint relative to the low page
   therefore selects exactly one of the two mappings, without touching
   guest NZCV. Check every cluster before displacing any registers. */
static void affine_split_bases(Emit *e, unsigned base, const AffineSpan *span,
                               unsigned groups, const uint8_t *regs,
                               uint32_t *miss, unsigned *guards) {
    const uint32_t tbz = 0x36000006u | (HV_TLB_PAGE_BITS << 19);
    const uint32_t tbnz = tbz | (1u << 24);
    put_add_imm(e, 15, base, span[0].lo);
    put(e, UBFM_X(15, 15, 0, HV_TLB_PAGE_BITS - 1));
    for (unsigned g = 0; g < groups; g++) {
        uint32_t above = 0;
        if (g) {
            put_add_imm(e, 6, 15, span[g].lo - span[0].lo);
            if (g == groups - 1) {
                miss[(*guards)++] = e->n;
                put(e, tbz); /* last cluster must start in the high page */
                break;
            }
            above = e->n;
            put(e, tbnz);
        }
        put_add_imm(e, 6, 15, span[g].hi - span[0].lo);
        miss[(*guards)++] = e->n;
        put(e, tbnz); /* cluster starts low but ends high */
        if (above) link_here(e, above, 0);
    }
    profile_event(e, 1, 6);
    spill(e, regs, groups - 1);
    put(e, LDR_X(6, 28, HV_CPU_GADDEND));
    put(e, ADD_LSL(regs[0], base, 6, 0));
    put(e, ADD_LSL(7, base, 7, 0));
    for (unsigned g = 1; g + 1 < groups; g++) {
        put_add_imm(e, 6, 15, span[g].lo - span[0].lo);
        put(e, MOV_X(regs[g], regs[0]));
        put(e, tbz | (2u << 5));
        put(e, MOV_X(regs[g], 7));
    }
}

/* A unit-stride counted loop can enter at the lane that makes the final
   comparison land on lane three. Intermediate comparisons are then dead
   if the body neither consumes nor modifies NZCV. Keep the original last
   comparison, so every exit and every interrupt sees the exact flags. */
static int affine_alignable(const uint32_t *body, unsigned n) {
    if (((body[0] >> 10) & 4095) != 1) return 0;
    for (unsigned j = 4; j < n; j++) {
        uint32_t w = body[j];
        if ((w & 0x7c000000u) == 0x34000000u) continue; /* CBZ/TBZ family */
        if ((w & 0x1f000000u) == 0x0a000000u && ((w >> 29) & 3) != 3)
            continue; /* non-flag-setting logical operations */
        if ((w & 0x3f000000u) == 0x0b000000u ||
            (w & 0x3f800000u) == 0x11000000u) continue; /* ADD/SUB, S=0 */
        if (hv_classify(w) != HV_INSN_MEMORY) return 0;
    }
    return 1;
}

/* Both versions use the same backedge, flag, exit and polling rules.
   The split version has one host pointer per cluster, with an extra
   register-indexed form for a solitary scalar load in a cluster. */
static void affine_body(Emit *e, const uint32_t *body, unsigned n,
                        unsigned index, unsigned scale, uint32_t back, int live15,
                        const AffineSpan *span, unsigned groups, const uint8_t *regs,
                        uint32_t page_select) {
    enum { LANES = 4 };
    unsigned lanes = page_select ? 1 : LANES;
    uint32_t exits[LANES];
    uint32_t words[AFFINE_LIMIT];
    uint8_t pointer[AFFINE_LIMIT] = {0};
    memcpy(words, body, n * sizeof(*body));
    for (unsigned g = 0; !page_select && g < groups; g++) {
        uint32_t reads = span[g].reads;
        unsigned j = __builtin_ctz(reads);
        HvMemOp op;
        if (!(reads & (reads - 1)) && !hv_mem_decode(words[j], &op) &&
            op.kind == HV_MEM_SINGLE && (!scale || scale == op.size)) {
            put_add_imm(e, regs[g], regs[g], op.imm);
            /* LDR{B,H,SB,SH,SW} Rt,[Xn,Xm,LSL #scale] */
            words[j] = (words[j] & 0xfec0001fu) | 0x00206800u |
                       (index << 16) | (!!scale << 12) | (regs[g] << 5);
        } else {
            for (; reads; reads &= reads - 1) pointer[__builtin_ctz(reads)] = regs[g] + 1;
        }
    }
    if (live15) put(e, LDR_X(15, 28, HV_CPU_X(15)));
    unsigned aligned = lanes == 4 && affine_alignable(body, n);
    uint32_t entry[LANES] = {0}, first_poll = 0;
    if (aligned) {
        /* The caller proved 0 <= index < bound. With first lane equal to
           (index - bound) mod 4 the matching increment must be in lane 3.
           There is no guest effect before this first interrupt check. */
        put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
        first_poll = e->n;
        put(e, 0x35000006u);
        unsigned r = index, rem = (body[1] >> 10) & 3;
        if (rem) {
            put_add_imm(e, 6, index, -(int)rem);
            r = 6;
        }
        put(e, 0x37080000u | 3u << 5 | r); /* tbnz #1, high */
        entry[1] = e->n;
        put(e, 0x37000000u | r);
        entry[0] = e->n;
        put(e, B_OP);
        entry[3] = e->n;
        put(e, 0x37000000u | r);
        entry[2] = e->n;
        put(e, B_OP);
    }
    uint32_t header = e->n;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
    uint32_t poll = e->n;
    put(e, 0x35000006u); /* cbnz w6, suspend */
    for (unsigned lane = 0; lane < lanes; lane++) {
        uint32_t sites[AFFINE_LIMIT];
        if (aligned) link_here(e, entry[lane], 0);
        put(e, body[0]);
        if (!aligned || lane == lanes - 1) {
            put(e, body[1]);
            exits[lane] = e->n;
            put(e, body[2]);
        }
        put(e, body[3]);
        if (!groups) put(e, ADD_LSL(6, 7, index, scale));
        unsigned current = 0;
        for (unsigned j = 4; j < n; j++) {
            if (pointer[j] && current != pointer[j]) {
                current = pointer[j];
                put(e, ADD_LSL(6, current - 1, index, scale));
            }
            sites[j] = e->n;
            if (page_select & (1u << j)) {
                /* Every byte is in one of two validated pages. The low
                   page-number bit selects its displacement without a TLB
                   lookup. A load can replace the address on its last use. */
                HvMemOp op;
                hv_mem_decode(words[j], &op);
                put_add_imm(e, 6, body[3] & 31, op.imm);
                uint32_t ldr = (words[j] & 0xfec0001fu) | 0x00206800u | (6u << 5);
                put(e, 0x37000006u | (HV_TLB_PAGE_BITS << 19) | (3u << 5));
                put(e, ldr | (uint32_t)regs[0] << 16);
                put(e, B_OP | 2);
                put(e, ldr | (7u << 16));
                continue;
            }
            put(e, words[j]);
        }
        for (uint32_t todo = back; todo; todo &= todo - 1)
            plink(e, sites[__builtin_ctz(todo)], 0, lane + 1 < lanes ? e->n : header, 0);
    }
    put(e, B_OP);
    plink(e, e->n - 1, 0, header, 0);
    for (unsigned k = aligned ? lanes - 1 : 0; k < lanes; k++) link_here(e, exits[k], 0);
    if (live15) put(e, STR_X(15, 28, HV_CPU_X(15)));
    if (groups) unspill(e, regs, groups - 1);
    e->cur_pc = e->block_va + 8;
    put_branch_exit(e, e->cur_pc + (uint64_t)sext(body[2] >> 5, 19) * 4, 1);
    e->cur_pc = e->block_va;
    cold_on(e);
    if (aligned) link_here(e, first_poll, 0);
    link_here(e, poll, 0);
    if (live15) put(e, STR_X(15, 28, HV_CPU_X(15)));
    if (groups) unspill(e, regs, groups - 1);
    put_exit(e, e->block_va);
    cold_off(e);
}

/* Version a small, counted loop with several paths to its header.

     add   index, index, #step
     cmp   index, #limit
     b.eq/hs done
     add   address, base, index [, lsl #scale]
     ... loads from address, arithmetic, conditional continues ...
     b     header

   Prove all reads safe before running even the first iteration. Only two
   TLB entries can cover this range. Their read tags must match exactly and
   separate host mappings require a per-cluster range proof. A missing
   mapping, even on a path that might never execute, falls through to
   the ordinary translator with all guest state intact.

   x7 holds the translated base, x6 the address within it. Keep guest x15
   resident for the whole region, including the conditional backedges. The
   original address ADD still runs, so subsequent guest instructions and
   every exit see the virtual address or its last guest-written value. */
static int affine_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = AFFINE_LIMIT };
    if (max < 6 || e->n || e->no_ijc || e->m->trace || e->slow_mem ||
        e->flat || e->nogroup != 2 || e->m->jit.capacity < 4096 ||
        check_exits_always() || (code[0] & 0xffc00000u) != 0x91000000u) return 0;

    /* Snapshot once. Emit only words that the decoder examined. */
    uint32_t body[LIMIT];
    if (max > LIMIT) max = LIMIT;
    memcpy(body, code, max * sizeof(*body));
    unsigned index = body[0] & 31, step = (body[0] >> 10) & 4095;
    uint32_t branch = body[2] & 0xff00001fu;
    /* B.HS works for any positive step. B.EQ needs a unit step so
       the index cannot skip the limit. */
    if ((body[0] & 0xffc00000u) != 0x91000000u || !step || index == 31 || is_stolen(index) ||
        ((body[0] >> 5) & 31) != index ||
        (body[1] & 0xffc003ffu) != (0xf100001fu | index << 5) ||
        (branch != 0x54000002u && !(step == 1 && branch == 0x54000000u))) return 0;
    unsigned bound = (body[1] >> 10) & 4095;
    if (step >= bound || (body[3] & 0xffe0f000u) != 0x8b000000u) return 0;
    unsigned addr = body[3] & 31, base = (body[3] >> 5) & 31;
    unsigned rm = (body[3] >> 16) & 31, scale = (body[3] >> 10) & 3;
    if (base == index && !scale) base = rm, rm = index;
    if (rm != index || base == index || addr == index || base == addr ||
        base == 31 || addr == 31 || is_stolen(base) || is_stolen(addr)) return 0;
    const uint32_t fixed = (1u << index) | (1u << base);
    const uint32_t reserved = (1u << 6) | (1u << 7) | (1u << 18) | (1u << 28);
    int lo = 0, hi = 0, addr_live = 1;
    AffineSpan span[LIMIT];
    unsigned loads = 0, touched = 0, back = 0, n;
    uint32_t reads = 0;
    int bytes_only = (e->passes & OPT_PAGE_SELECT) != 0;
    for (n = 4; n < max; n++) {
        uint32_t w = body[n];
        if ((w & 0xfc000000u) == B_OP && sext(w & 0x3ffffff, 26) == -(int64_t)n) break;
        /* A continue may skip any number of loads. All paths either
           reach the header again or leave through its one exit. */
        if ((w & 0x7e000000u) == 0x34000000u || (w & 0x7e000000u) == 0x36000000u) {
            int bits = (w & 0x02000000u) ? 14 : 19;
            unsigned test = 1u << (w & 31);
            if ((test & reserved) || sext(w >> 5, bits) != -(int64_t)n) return 0;
            touched |= test;
            back |= 1u << n;
            continue;
        }
        if ((w & 0xff000010u) == 0x54000000u && sext(w >> 5, 19) == -(int64_t)n) {
            back |= 1u << n;
            continue;
        }
        HvInsnKind kind = hv_classify(w);
        uint32_t writes = 0;
        if (kind == HV_INSN_MEMORY) {
            HvMemOp op;
            if (!addr_live || hv_mem_decode(w, &op) || !group_op(&op) ||
                !op.load || op.store || op.vec || op.rn != addr ||
                op.mode != HV_ADDR_OFFSET) return 0;
            writes = 1u << op.rt;
            bytes_only &= op.kind == HV_MEM_SINGLE && op.bytes == 1;
            reads |= 1u << n;
            if (op.kind == HV_MEM_PAIR) writes |= 1u << op.rt2;
            touched |= writes;
            int first = (int)op.imm, last = first + (int)op.bytes - 1;
            if (!loads || first < lo) lo = first;
            if (!loads || last > hi) hi = last;
            span[loads] = (AffineSpan){first + (int)(step << scale),
                last + (int)((bound - 1) << scale), 1u << n};
            loads++;
            body[n] = hv_field_set(w, 1, 6);
        } else if (kind == HV_INSN_COPY && !is_fp_insn(w)) {
            uint32_t fields = hv_gpr_fields(w);
            if (!fields) return 0;
            for (int f = 0; f < 4; f++)
                if (fields & (1u << f)) touched |= 1u << hv_field_reg(w, f);
            if (fields & HV_FIELD_RD) writes = 1u << (w & 31);
        } else return 0;
        if ((touched & reserved) || (writes & fixed)) return 0;
        if (writes & (1u << addr)) addr_live = 0;
    }
    if (n == max || !loads) return 0;
    for (unsigned j = 0; j <= n; j++) {
        uint64_t pc = e->block_va + 4ull * j;
        if (pc == e->m->stop_pc || pc == e->m->stop_pc2 || (pc & ~4095ull) != e->page) return 0;
    }
    lo += (int)(step << scale);
    hi += (int)((bound - 1) << scale);
    if (hi - lo >= (1 << HV_TLB_PAGE_BITS)) return 0;

    uint32_t miss[5 + AFFINE_GROUPS];
    unsigned guards = 0;
    /* Unsigned index < bound. Eliminate the second check for a power of
       two. The first check makes the sign test exact for other bounds.
       Neither the range proof nor the mapping checks change NZCV. */
    unsigned bits = 32u - __builtin_clz(bound - 1);
    put(e, UBFM_X(6, index, bits, 63));
    miss[guards++] = e->n;
    put(e, CBNZ_X(6));
    if (bound & (bound - 1)) {
        put_add_imm(e, 6, index, -(int)bound);
        miss[guards++] = e->n;
        put(e, 0xb6f80006u); /* tbz x6, #63, miss */
    }
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    for (int k = 0; k < 2; k++) {
        put_add_imm(e, 6, base, k ? hi : lo);
        uint32_t off = put_tlb_slot(e, 7, 6, table);
        put(e, LDR_X(15, 7, off));
        put(e, LDR_X(7, 7, off + 24));
        put(e, UBFM_X(6, 6, HV_TLB_PAGE_BITS, 63));
        put_add_imm(e, 15, 15, HV_TLB_ADJ);
        put(e, SUB_X(15, 15, 6) | HV_TLB_PAGE_BITS << 10);
        miss[guards++] = e->n;
        put(e, CBNZ_X(15));
        if (!k) put(e, STR_X(7, 28, HV_CPU_GADDEND));
    }
    put(e, LDR_X(6, 28, HV_CPU_GADDEND));
    put(e, SUB_X(6, 6, 7));
    uint32_t fragmented = e->n;
    put(e, CBNZ_X(6));
    profile_event(e, 0, 6);
    put(e, ADD_LSL(7, base, 7, 0));
    int live15 = (touched & (1u << 15)) != 0;
    affine_body(e, body, n, index, scale, back, live15, NULL, 0, NULL, 0);

    unsigned groups = (e->passes & OPT_SPLIT) ? affine_merge_spans(span, loads) : 0;
    uint8_t regs[AFFINE_GROUPS];
    uint32_t busy = fixed | reserved | touched | (1u << addr) | (1u << 15);
    for (unsigned g = 0; g + 1 < groups; g++) {
        int r = pick(&busy);
        if (r < 0) { groups = 0; break; }
        regs[g] = (uint8_t)r;
    }
    unsigned mapping_guards = guards;
    if (groups > 1) {
        regs[groups - 1] = 7;
        link_here(e, fragmented, 0);
        affine_split_bases(e, base, span, groups, regs, miss, &guards);
        affine_body(e, body, n, index, scale, back, live15, span, groups, regs, 0);
    } else miss[guards++] = fragmented;
    /* A cluster that sweeps over a seam cannot have one host base. For
       byte loads there can never be a straddling individual access. Use a
       bounded, single-copy loop with both host displacements kept live.
       Only post-validation branches can reach this version. */
    if (bytes_only && groups) {
        int spare = groups > 1 ? regs[0] : pick(&busy);
        if (spare >= 0) {
            while (guards > mapping_guards) link_here(e, miss[--guards], 0);
            regs[0] = (uint8_t)spare;
            profile_event(e, 1, 6);
            spill(e, regs, 1);
            put_add_imm(e, 6, base, lo);
            put(e, LDR_X(15, 28, HV_CPU_GADDEND));
            put(e, MOV_X(spare, 15));
            put(e, 0x36000006u | (HV_TLB_PAGE_BITS << 19) | (3u << 5));
            put(e, MOV_X(spare, 7));
            put(e, MOV_X(7, 15));
            affine_body(e, body, n, index, scale, back, live15, NULL, 2, regs, reads);
        }
    }
    for (unsigned k = 0; k < guards; k++) link_here(e, miss[k], 0);
    profile_event(e, 2, 6);
    return 1;
}
