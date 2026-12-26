// SPDX-License-Identifier: GPL-2.0-or-later
/* Collapse a PC-relative address producer and its immediate adjustments.
   If the next instruction branches through that exact value, the target
   is known at translation time. Use the normal direct chain, including
   its mapping check on cross-page transfers, instead of probing the IJC.
   A separate entry at any interior PC is still translated independently. */
static unsigned direct_target(Emit *e, const uint32_t *code, unsigned left, int *ended) {
    if (left < 2) return 0;
    uint32_t adr = code[0];
    if ((adr & 0x1f000000u) != 0x10000000u || (adr & 31) == 31 ||
        e->no_ijc || e->m->trace || e->m->stop_hook || e->m->gen_checks ||
        e->flat || check_exits_always() || e->n + 128 >= MAX_WORDS ||
        e->other_n + 128 >= MAX_WORDS || e->nsite + 2 >= MAX_OOL ||
        e->nfix + 8 >= MAX_LITS || e->npool + 8 >= MAX_LITS) return 0;

    uint64_t pc = e->cur_pc;
    unsigned base = adr & 31, rd = base;
    uint64_t disp = (uint64_t)sext(((adr >> 5) & 0x7ffffu) << 2 | ((adr >> 29) & 3), 21);
    uint64_t initial = (adr >> 31) ? (pc & ~4095ull) + (disp << 12) : pc + disp;
    uint64_t target = initial;
    unsigned n = 1;
    int branch = 0, call = 0;
    for (; n < left && n <= 4; n++) {
        uint64_t here = pc + 4ull * n;
        if (here == e->m->stop_pc || here == e->m->stop_pc2 ||
            (here >> HV_TLB_PAGE_BITS) != (e->page >> HV_TLB_PAGE_BITS)) break;
        uint32_t w = code[n];
        /* Only BR/BLR, excluding authenticated forms and RET. */
        if ((w & ~0x00200000u) == (0xd61f0000u | rd << 5)) {
            if (target & 3) return 0;
            branch = 1;
            call = (w >> 21) & 1;
            break;
        }
        /* ADD/SUB Xd,Xn,#imm{,LSL #12}, no flags or SP. Only the first
           adjustment may use a different destination, preserving Xn. */
        if ((w & 0xbf800000u) != 0x91000000u || ((w >> 5) & 31) != rd ||
            (w & 31) == 31 || (n > 1 && (w & 31) != rd)) break;
        rd = w & 31;
        uint64_t imm = (w >> 10) & 4095;
        if (w & (1u << 22)) imm <<= 12;
        target += (w & (1u << 30)) ? 0ull - imm : imm;
    }
    if (!branch && (n == 1 || (n == 2 && rd != base))) return 0;

    if (e->resident) commit_registers(e);
    if (base != rd && !(call && base == 30)) put_const_to(e, base, initial);
    /* BLR reads its operand before updating LR. When the operand itself
       is LR the target is already captured and only the link survives. */
    if (!(call && rd == 30)) put_const_to(e, rd, target);
    if (!branch) return n;

    e->cur_pc = pc + 4ull * n;
    if (call) {
        if (use_ras(e)) put_call(e, e->cur_pc + 4);
        else put_const_to(e, 30, e->cur_pc + 4);
    }
    put_branch_exit(e, target, 0); /* preserve the original BR/BLR exit poll */
    *ended = 1;
    return n + 1;
}
