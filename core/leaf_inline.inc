/* A direct call and its return collapse to an LR assignment when the
   callee is straight-line code that cannot change LR.  Fetch only from
   this block's executable page, covered by the caller's invalidation. */
static unsigned inline_leaf(Emit *e, const uint32_t *code, unsigned left) {
    enum { LEAF_LIMIT = 12 };
    if (left < 3) return 0;
    uint32_t call = code[0];
    if ((call & 0xfc000000u) != 0x94000000u) return 0;
    /* Offsets are in instructions. Negative displacements compare above
       left, so the scan never reads before the supplied guest buffer. */
    unsigned start = call & 0x03ffffffu;
    if (start < 2 || start >= left || e->no_ijc || e->m->trace ||
        e->m->stop_hook || e->m->gen_checks || e->slow_mem || e->flat ||
        check_exits_always() || !use_ras(e)) return 0;
    /* Dumps contain only the contiguous guest instructions of the caller. */
    static __thread int dumping = -1;
    if (dumping < 0) dumping = getenv("HV_BLOCK_DUMP") || getenv("HV_DUMP");
    if (dumping) return 0;

    /* Each successful inline contributes one poll. Bound both their number
       and the total hot prefix into which we expand calls. */
    if (e->nool >= 8 || e->n > 192 || e->npool + LEAF_LIMIT + 8 >= MAX_LITS ||
        e->nfix + LEAF_LIMIT + 8 >= MAX_LITS) return 0;
    uint32_t body[LEAF_LIMIT];
    uint64_t target = e->cur_pc + 4ull * start;
    unsigned n = 0;
    for (;;) {
        uint64_t pc = target + 4ull * n;
        if (start + n >= left || (pc >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS) ||
            pc == e->m->stop_pc || pc == e->m->stop_pc2) return 0;
        uint32_t w = code[start + n];
        if (w == 0xd65f03c0u) break; /* RET x30 */
        if (n == LEAF_LIMIT) return 0;
        HvInsnKind kind = hv_classify(w);
        if (kind != HV_INSN_COPY && kind != HV_INSN_PCREL) return 0;
        if ((e->flags & HV_BLOCK_FPOFF) && is_fp_insn(w)) return 0;
        if ((w & 31) == 30 && (kind == HV_INSN_PCREL || (hv_gpr_fields(w) & HV_FIELD_RD))) return 0;
        body[n++] = w;
    }

    /* Pending work must see the state before BL, including the old x30.
       The poll and the literal load preserve the caller's condition codes. */
    if (e->resident) commit_registers(e);
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 15);
    put(e, 0x35000000u | 15);
    put_ool(e, (Ool){.kind = OOL_POLL, .pc = e->cur_pc});
    put_const_to(e, 30, e->cur_pc + 4);
    for (unsigned i = 0; i < n; i++) translate_one(e, body[i], target + 4ull * i);
    if (e->resident) commit_registers(e);
    unsigned end = e->cur_i + start + n + 1;
    if (e->reach < end) e->reach = end;
    return 1; /* Consume just BL. Continue translating at its return PC. */
}
