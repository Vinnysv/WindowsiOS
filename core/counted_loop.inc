// SPDX-License-Identifier: GPL-2.0-or-later
/* Version a register- or immediate-bounded loop with a single ordinary
   post-index stream. Prove its entire range before the first guest effect.
   A short loop keeps its original ALU, memory operation and backedge.
   A loop exceeding the interrupt budget uses a bounded chunk, then checks
   for pending work and validates its next range. */
static int counted_loop(Emit *e, const uint32_t *code, unsigned max) {
    enum { LIMIT = 24 };
    if (max < 4 || e->n || e->nogroup != 2 || e->no_ijc || e->m->trace ||
        e->slow_mem || e->flat || check_exits_always()) return 0;

    /* Find the latch before doing any detailed operand analysis. */
    uint32_t body[LIMIT];
    unsigned n = 0;
    for (; n < max && n < LIMIT; n++) {
        uint32_t w = body[n] = code[n];
        if ((w & 0xff00001fu) == 0x54000001u &&
            sext(w >> 5, 19) == -(int64_t)n) break;
        if ((w & 0x7c000000u) == B_OP || (w & 0xfe000000u) == 0xd6000000u)
            return 0;
    }
    if (n == max || n == LIMIT || n < 3) return 0;
    uint64_t last_pc = e->block_va + 4ull * n;
    if ((last_pc >> HV_TLB_PAGE_BITS) != (e->block_va >> HV_TLB_PAGE_BITS) ||
        e->m->stop_pc - e->block_va <= 4ull*n ||
        e->m->stop_pc2 - e->block_va <= 4ull*n) return 0;

    /* The final CMP may have just the post-index access after it. */
    unsigned cmp_at = n - 1;
    if (hv_classify(body[cmp_at]) == HV_INSN_MEMORY) cmp_at--;
    uint32_t cmp = body[cmp_at], sf = cmp >> 31;
    int immediate = (cmp & 0x7fc0001fu) == 0x7100001fu;
    if (!immediate && (cmp & 0x7fe0fc1fu) != 0x6b00001fu) return 0;
    unsigned lhs = (cmp >> 5) & 31, rhs = (cmp >> 16) & 31;
    if (lhs == 31 || (!immediate && (rhs == 31 || rhs == lhs))) return 0;

    HvMemOp op = {0};
    uint32_t used = 0, written = 0, multiple = 0, unit = 0, down = 0;
    unsigned mem = n;
    for (unsigned i = 0; i < n; i++) {
        uint32_t w = body[i], dst = 0;
        HvInsnKind kind = hv_classify(w);
        if (kind == HV_INSN_MEMORY) {
            if (mem != n || hv_mem_decode(w,&op) || !group_op(&op) ||
                op.rn == 31 || op.mode != HV_ADDR_POST ||
                op.imm < 1 || op.imm > 16 || (op.imm & (op.imm - 1)) ||
                (op.vec && (e->flags & HV_BLOCK_FPOFF))) return 0;
            if (!op.vec) {
                uint32_t data = 1u << op.rt;
                if (op.kind == HV_MEM_PAIR) {
                    if (op.load && op.rt == op.rt2) return 0;
                    data |= 1u << op.rt2;
                }
                used |= data;
                if (op.load) dst = data;
            }
            mem = i;
            body[i] = hv_field_set(w,1,15);
        } else if (kind == HV_INSN_COPY && !is_fp_insn(w)) {
            uint32_t fields = hv_gpr_fields(w);
            if (!fields) return 0;
            for (int f = 0; f < 4; f++)
                if (fields & (1u << f)) used |= 1u << hv_field_reg(w,f);
            if (fields & HV_FIELD_RD) dst = 1u << (w & 31);
            if (i < cmp_at && (w & 0xbffffc00u) == ((sf << 31) | 0x11000400u) &&
                ((w >> 5) & 31) == (w & 31)) {
                unit |= dst;
                if (w & (1u << 30)) down |= dst;
            }
        } else return 0;
        multiple |= written & dst;
        written |= dst;
    }
    /* The translated base can only be observed by the memory instruction.
       All other guest registers must remain directly available. */
    if (mem == n || (used & ((1u << op.rn) | (1u << 6) | (1u << 7) |
                             (1u << 15) | (1u << 18) | (1u << 28)))) return 0;
    if (!immediate && !(written & (1u << lhs))) {
        unsigned tmp = lhs;
        lhs = rhs;
        rhs = tmp;
    }
    if (!(unit & ~multiple & (1u << lhs)) ||
        (!immediate && (written & (1u << rhs)))) return 0;

    /* The countdown is in the guest's original register width. An initially
       equal index and limit therefore take the wrapping, long-loop path.
       Restrict a chunk to at most 768 guest instructions. */
    unsigned cap = n < 12 ? 64 : 32;
    put(e,0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6);
    put(e,0x35000006u);
    put_ool(e,(Ool){.kind=OOL_POLL,.pc=e->block_va});
    if (immediate) {
        put(e,0xd2800007u | ((cmp >> 10) & 4095) << 5); /* movz x7, #limit */
        rhs = 7;
    }
    unsigned a = lhs, b = rhs;
    if (!(down & (1u << lhs))) a = rhs, b = lhs;
    put(e,(sf << 31) | 0x4b000006u | b << 16 | a << 5); /* sub w/x6, a, b */
    put(e,(sf << 31) | 0x510004c6u); /* sub w/x6, w/x6, #1 */
    put(e,UBFM_X(15,6,cap == 64 ? 6 : 5,63));
    put(e,CBZ_X(15) | (3u << 5));
    put(e,0xd2800006u | (cap - 1) << 5);
    put(e,0xf2c00026u); /* movk x6,#1,lsl #32 marks a non-final chunk */

    /* x6 low word is the number of additional iterations. Require an
       exact permission tag and a final byte in the first byte's page. */
    int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t slot = put_tlb_slot(e,7,op.rn,table);
    put(e,LDR_X(15,7,slot + (op.store ? 8 : 0)));
    uint32_t invalid = e->n;
    put(e,0x3600000fu); /* tbz x15,#0,miss: a valid adjusted tag is odd */
    put(e,SUB_X(15,op.rn,15));
    put_add_imm(e,15,15,-HV_TLB_ADJ);
    put(e,UBFM_X(15,15,HV_TLB_PAGE_BITS,63));
    uint32_t tag_miss = e->n;
    put(e,CBNZ_X(15));
    put(e,UBFM_X(15,op.rn,0,HV_TLB_PAGE_BITS-1));
    put(e,ADD_EXT(15,15,6,2,__builtin_ctz((unsigned)op.imm))); /* uxtw */
    put_add_imm(e,15,15,(int)op.bytes - 1);
    put(e,UBFM_X(15,15,HV_TLB_PAGE_BITS,63));
    uint32_t span_miss = e->n;
    put(e,CBNZ_X(15));
    profile_event(e,3,15);
    put(e,LDR_X(7,7,slot + 24));
    put(e,ADD_LSL(15,op.rn,7,0));
    uint32_t more = e->n;
    put(e,0xb7000006u); /* tbnz x6,#32,nonfinal */
    for (unsigned i = 0; i <= n; i++) put(e,body[i]);
    put(e,SUB_X(op.rn,15,7));
    e->cur_pc = last_pc;
    put_branch_exit(e,last_pc+4,1);
    e->cur_pc = e->block_va;

    /* In a non-final chunk B.NE is guaranteed taken on every lap.
       The local counter and pointer restoration do not modify NZCV. */
    link_here(e,more,0);
    put(e,0xd2800006u | cap << 5);
    uint32_t head = e->n;
    for (unsigned i = 0; i < n; i++) put(e,body[i]);
    put_add_imm(e,6,6,-1);
    put(e,CBNZ_X(6));
    plink(e,e->n-1,0,head,0);
    put(e,SUB_X(op.rn,15,7));
    put(e,B_OP);
    plink(e,e->n-1,0,0,0);

    /* A run of individual bytes can end exactly at the mapping boundary.
       When its final byte would cross, the checked start tag proves a
       nonempty prefix shorter than both the trip count and poll budget.
       Finish just that prefix and re-enter with the guest pointer updated. */
    if (op.bytes == 1 && op.imm == 1) {
        link_here(e,span_miss,0);
        profile_event(e,3,15);
        put(e, SUB_X(6,31,op.rn));
        put(e, UBFM_X(6,6,0,HV_TLB_PAGE_BITS-1));
        put(e, LDR_X(7,7,slot + 24));
        put(e, ADD_LSL(15,op.rn,7,0));
        put(e,B_OP);
        plink(e,e->n-1,0,head,0);
    } else link_here(e,span_miss,0);
    link_here(e,invalid,0);
    link_here(e,tag_miss,0);
    profile_event(e,4,6);
    return 1;
}
