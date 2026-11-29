// codegen.c - AST -> Windows x64 machine code.
//
// Representation convention:
//   Every scalar value lives in a 64-bit register or 8-byte stack/global slot,
//   normalized to its type (sign-extended for i8/i16/i32/i64, zero-extended
//   for u8/u16/u32/u64/bool). `str` is passed in (RAX = ptr, RDX = len).
#include "sb.h"

typedef struct {
    bool release;
    Buf strings;
    Buf data;
    uint32_t stdout_off;      // .data: cached stdout HANDLE
    uint32_t avx2_flag_off;   // .data: 1-byte runtime CPUID AVX2 flag (1 = AVX2+OSXSAVE)

    // Built-in runtime helper labels in .text.
    int rt_write;             // (rcx=ptr, rdx=len) -> writes to stdout
    int rt_print_nl;          // () -> writes '\n' to stdout
    int rt_print_i64;         // (rcx=val)
    int rt_print_i64_raw;     // (rcx=val) without trailing '\n'
    int rt_print_u64;         // (rcx=val)
    int rt_print_u64_raw;     // (rcx=val) without trailing '\n'
    int rt_print_f64;         // (rcx=f64 bits)
    int rt_print_f64_raw;     // (rcx=f64 bits) without trailing '\n'
    int rt_print_bool;        // (rcx=0/1)
    int rt_print_bool_raw;    // (rcx=0/1) without trailing '\n'
    int rt_print_str;         // (rcx=ptr, rdx=len)
    int rt_str_eq;            // (rcx=ptr1, rdx=len1, r8=ptr2, r9=len2) -> rax=0/1
    int rt_trap;              // (rcx=msg_ptr, rdx=msg_len) -> stderr + ExitProcess(101)

    int cur_epilogue;
    Type *cur_ret_type;       // return type of current function
    int cur_ret_ptr_slot;     // slot holding hidden return buffer pointer (when cur_ret_type is TY_STRUCT)
    int temp_depth;           // expression temporary spill depth (1-based)
    int max_temp_depth;
    int scratch_depth;        // volatile scratch register depth (0..4 -> R8..R11)
    int base_slots;           // local variable slots in current function
    int max_out_stack_args;   // max args > 4 across calls in current function
    VEC(Node *) defers;       // active `defer` statement bodies in current function
    Node *cur_fn;             // outermost function currently being compiled
    Node *inline_stack[4];    // active inlined callee stack
    int inline_depth;
    Node *last_top_stmt;      // last top-level statement of current function/inline body
    Node *cur_top_block;      // top-level block of current function or inlined callee
    Node *range_loops[8];     // active enclosing N_LOOP_RANGE statements for bounds-check elimination
    int num_range_loops;
    int free_callee_regs[7];  // unused callee-saved GPRs available for inlined params/locals / loop bounds
    int num_free_callee;
    int free_xmm_regs[10];    // unused callee-saved XMMs available for inlined f64 params/locals
    int num_free_xmm;
    struct {
        uint64_t bits;
        uint32_t off;
    } fconst_cache[16];
    int fconst_cache_len;
    struct {
        uint64_t bits;
        int xmm;
    } hoisted_fconst[3];
    int num_hoisted_fconst;
    int xmm_eval_limit;       // max volatile XMM register usable for FP eval (default 5)
    Symbol *no_ovf_inc_sym;   // signed i32 loop counter proven < i32 bound with single += 1
    int loop_depth;
    struct {
        int label;
        Node *ret_stmt;
    } cold_ret_stubs[16];
    int num_cold_ret_stubs;
    int cold_stub_base;
    struct {
        uint8_t lut[256];
        uint32_t off;
    } u8_luts[64];
    int num_u8_luts;
    struct {
        uint32_t rdata_off;
        int target_label;
        int base_label;
    } *jtbl_fixups;
    int num_jtbl_fixups;
    int cap_jtbl_fixups;
} CG;

static uint32_t add_string(CG *cg, const char *s, int len) {
    uint32_t off = (uint32_t)cg->strings.len;
    buf_bytes(&cg->strings, s, (size_t)len);
    buf_u8(&cg->strings, 0);
    return off;
}

static uint32_t add_rdata_bytes(CG *cg, const void *p, size_t n, size_t align) {
    buf_align(&cg->strings, align);
    uint32_t off = (uint32_t)cg->strings.len;
    buf_bytes(&cg->strings, p, n);
    return off;
}

static uint32_t add_f64_const(CG *cg, uint64_t bits) {
    for (int i = 0; i < cg->fconst_cache_len; i++) {
        if (cg->fconst_cache[i].bits == bits) return cg->fconst_cache[i].off;
    }
    buf_align(&cg->strings, 8);
    uint32_t off = (uint32_t)cg->strings.len;
    buf_u64(&cg->strings, bits);
    if (cg->fconst_cache_len < 16) {
        cg->fconst_cache[cg->fconst_cache_len].bits = bits;
        cg->fconst_cache[cg->fconst_cache_len].off  = off;
        cg->fconst_cache_len++;
    }
    return off;
}

static uint32_t add_u8_lut(CG *cg, const uint8_t lut[256]) {
    for (int i = 0; i < cg->num_u8_luts; i++) {
        if (memcmp(cg->u8_luts[i].lut, lut, 256) == 0) {
            return cg->u8_luts[i].off;
        }
    }
    uint32_t off = add_rdata_bytes(cg, lut, 256, 16);
    if (cg->num_u8_luts < 64) {
        memcpy(cg->u8_luts[cg->num_u8_luts].lut, lut, 256);
        cg->u8_luts[cg->num_u8_luts].off = off;
        cg->num_u8_luts++;
    }
    return off;
}

static void add_jtbl_fixup(CG *cg, uint32_t rdata_off, int target_label, int base_label) {
    if (cg->num_jtbl_fixups >= cg->cap_jtbl_fixups) {
        cg->cap_jtbl_fixups = cg->cap_jtbl_fixups ? cg->cap_jtbl_fixups * 2 : 64;
        cg->jtbl_fixups = xrealloc(cg->jtbl_fixups, (size_t)cg->cap_jtbl_fixups * sizeof(*cg->jtbl_fixups));
    }
    cg->jtbl_fixups[cg->num_jtbl_fixups].rdata_off = rdata_off;
    cg->jtbl_fixups[cg->num_jtbl_fixups].target_label = target_label;
    cg->jtbl_fixups[cg->num_jtbl_fixups].base_label = base_label;
    cg->num_jtbl_fixups++;
}

static int32_t slot_disp(int slot) {
    return -8 * slot;
}

// Emits a runtime trap with a pre-formatted "file:line:col: runtime panic: reason\n".
static void emit_trap_at(CG *cg, Pos pos, const char *reason) {
    int ok = x_label();
    char msg[512];
    int len = snprintf(msg, sizeof(msg), "%s:%d:%d: runtime panic: %s\n",
                       file_name_of(pos), pos.line, pos.col, reason);
    if (len < 0) len = 0;
    if (len >= (int)sizeof(msg)) len = (int)sizeof(msg) - 1;
    uint32_t off = add_string(cg, msg, len);
    x_lea_rip(RCX, SEC_RDATA, off);
    x_mov_ri(RDX, (uint64_t)len);
    x_call(cg->rt_trap);
    x_bind(ok);
}

static void emit_trap_if(CG *cg, int cc, Pos pos, const char *reason) {
    int ok = x_label();
    x_jcc(cc ^ 1, ok); // jump over trap when condition is NOT met
    emit_trap_at(cg, pos, reason);
    x_bind(ok);
}

// Truncates `reg` to `t` (sign-extending signed types, zero-extending unsigned).
static void normalize_reg(int reg, Type *t) {
    if (!t || (t->kind != TY_INT && t->kind != TY_ENUM)) return;
    if (t->is_signed) {
        if (t->size == 1)      x_movsx8(reg, reg);
        else if (t->size == 2) x_movsx16(reg, reg);
        else if (t->size == 4) x_movsxd(reg, reg);
    } else {
        if (t->size == 1)      x_movzx8(reg, reg);
        else if (t->size == 2) x_movzx16(reg, reg);
        else if (t->size == 4) x_mov_rr(0, reg, reg); // 32-bit mov zero-extends
    }
}

static void normalize_rax(Type *t) {
    normalize_reg(RAX, t);
}

// Checks that the 64-bit value in RAX (with source signedness `src_signed`)
// fits in sub-64-bit integer type `dst`; traps in debug if not, then normalizes.
static void check_and_normalize_sub64(CG *cg, Type *dst, bool src_signed, Pos pos, const char *what) {
    if (!cg->release) {
        if (dst->is_signed) {
            int64_t lo = -(1LL << (dst->size * 8 - 1));
            int64_t hi =  (1LL << (dst->size * 8 - 1)) - 1;
            if (src_signed) {
                x_alu_ri(ALU_CMP, 1, RAX, (int32_t)lo);
                emit_trap_if(cg, CC_L, pos, what);
                x_alu_ri(ALU_CMP, 1, RAX, (int32_t)hi);
                emit_trap_if(cg, CC_G, pos, what);
            } else {
                x_mov_ri(RCX, (uint64_t)hi);
                x_alu_rr(ALU_CMP, 1, RAX, RCX);
                emit_trap_if(cg, CC_A, pos, what);
            }
        } else {
            if (src_signed) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_S, pos, what);
            }
            if (dst->size < 8) {
                uint64_t hi = (dst->size == 4) ? UINT32_MAX : ((1ULL << (dst->size * 8)) - 1);
                x_mov_ri(RCX, hi);
                x_alu_rr(ALU_CMP, 1, RAX, RCX);
                emit_trap_if(cg, CC_A, pos, what);
            }
        }
    }
    normalize_rax(dst);
}

static uint64_t fval_bits(double v, Type *t);

static uint64_t norm_const_i64(i128 v, Type *t) {
    if (!t || (t->kind != TY_INT && t->kind != TY_ENUM)) return (uint64_t)(int64_t)v;
    if (t->is_signed) {
        if (t->size == 1) return (uint64_t)(int64_t)(int8_t)v;
        if (t->size == 2) return (uint64_t)(int64_t)(int16_t)v;
        if (t->size == 4) return (uint64_t)(int64_t)(int32_t)v;
        return (uint64_t)(int64_t)v;
    }
    if (t->size == 1) return (uint64_t)(uint8_t)v;
    if (t->size == 2) return (uint64_t)(uint16_t)v;
    if (t->size == 4) return (uint64_t)(uint32_t)v;
    return (uint64_t)v;
}

static void load_var(Symbol *s, int reg) {
    if (s->is_const_alias) {
        if (s->type->kind == TY_FLOAT) {
            x_mov_ri(reg, fval_bits(s->fval, s->type));
        } else {
            x_mov_ri(reg, norm_const_i64(s->cval, s->type));
        }
        return;
    }
    if (s->kind == SYM_FN) {
        x_lea_label(reg, s->label);
        return;
    }
    if (s->type->kind == TY_SLICE || s->type == &ty_str) {
        // Fat pointer {ptr, len} in (RAX, RDX).
        if (s->hw_reg >= 0) x_mov_rr(1, RAX, s->hw_reg);
        else                x_load(RAX, RBP, slot_disp(s->slot));
        x_load(RDX, RBP, slot_disp(s->slot) + 8);
        return;
    }
    if (s->xmm_reg >= 0) {
        x_movq_gpr_xmm(reg, s->xmm_reg);
        return;
    }
    if (s->hw_reg >= 0) {
        x_mov_rr(1, reg, s->hw_reg);
        return;
    }
    if (s->type->kind == TY_ARRAY || is_aggregate_type(s->type)) {
        // Evaluating a fixed-size array or aggregate (struct / tagged enum) produces its base pointer in `reg`.
        if (s->is_global) {
            x_lea_rip(reg, SEC_DATA, s->data_off);
        } else if (s->kind == SYM_PARAM) {
            // Fixed-size array / struct parameter is passed by pointer in its slot.
            x_load(reg, RBP, slot_disp(s->slot));
        } else {
            x_lea(reg, RBP, slot_disp(s->slot));
        }
        return;
    }
    if (s->is_global) x_load_rip(reg, SEC_DATA, s->data_off);
    else              x_load(reg, RBP, slot_disp(s->slot));
}

static void store_var(Symbol *s, int reg) {
    if (s->type->kind == TY_SLICE || s->type == &ty_str) {
        if (s->hw_reg >= 0) x_mov_rr(1, s->hw_reg, RAX);
        x_store(RBP, slot_disp(s->slot), RAX);
        x_store(RBP, slot_disp(s->slot) + 8, RDX);
        return;
    }
    if (s->xmm_reg >= 0) {
        x_movq_xmm_gpr(s->xmm_reg, reg);
        return;
    }
    if (s->hw_reg >= 0) {
        x_mov_rr(1, s->hw_reg, reg);
        return;
    }
    if (s->is_global) x_store_rip(SEC_DATA, s->data_off, reg);
    else              x_store(RBP, slot_disp(s->slot), reg);
}

static int push_temp(CG *cg) {
    cg->temp_depth++;
    if (cg->temp_depth > cg->max_temp_depth) cg->max_temp_depth = cg->temp_depth;
    int slot = cg->base_slots + cg->temp_depth;
    x_store(RBP, slot_disp(slot), RAX);
    return slot;
}

static void pop_temp(CG *cg, int slot, int reg) {
    x_load(reg, RBP, slot_disp(slot));
    cg->temp_depth--;
}

static uint64_t fval_bits(double v, Type *t) {
    if (t == &ty_f32) {
        float f = (float)v;
        uint32_t u = 0;
        memcpy(&u, &f, 4);
        return (uint64_t)u;
    }
    uint64_t u = 0;
    memcpy(&u, &v, 8);
    return u;
}

// Returns true if `n` is a compile-time constant integer/enum/bool/null whose
// 64-bit register representation equals sign-extended `int32_t *out`.
static bool fits_imm32(Node *n, int32_t *out) {
    if (!n) return false;
    if (n->kind == N_NULL) {
        *out = 0;
        return true;
    }
    bool is_c = n->is_const || (n->kind == N_IDENT && n->sym && n->sym->is_const_alias);
    if (is_c && (n->type->kind == TY_INT || n->type->kind == TY_ENUM || n->type == &ty_bool)) {
        int64_t v = (int64_t)(n->is_const ? n->cval : n->sym->cval);
        if (n->type->is_signed) {
            if (v >= INT32_MIN && v <= INT32_MAX) {
                *out = (int32_t)v;
                return true;
            }
        } else {
            if ((uint64_t)v <= (uint64_t)INT32_MAX) {
                *out = (int32_t)v;
                return true;
            }
        }
    }
    return false;
}

// Returns true if `n` can be loaded directly into an arbitrary GPR via
// `gen_simple_into_reg` without clobbering any other register or having side effects.
static bool is_simple_expr(Node *n) {
    if (!n) return false;
    if (n->is_const && (n->type->kind == TY_INT || n->type->kind == TY_ENUM ||
                        n->type->kind == TY_FLOAT || n->type == &ty_bool))
        return true;
    switch (n->kind) {
    case N_INT:
    case N_BOOL:
    case N_NULL:
    case N_FLOAT:
        return true;
    case N_IDENT: {
        if (n->sym->kind == SYM_FN) return true;
        Type *t = n->sym->type;
        return !n->implicit_slice &&
               (t->kind == TY_INT || t->kind == TY_ENUM || t->kind == TY_BOOL ||
                t->kind == TY_FLOAT || t->kind == TY_PTR || t->kind == TY_FN);
    }
    default:
        return false;
    }
}

static void gen_simple_into_reg(Node *n, int reg) {
    if (n->is_const && n->type->kind == TY_FLOAT) {
        x_mov_ri(reg, fval_bits(n->fval, n->type));
        return;
    }
    if (n->is_const && (n->type->kind == TY_INT || n->type->kind == TY_ENUM || n->type == &ty_bool)) {
        x_mov_ri(reg, norm_const_i64(n->cval, n->type));
        return;
    }
    switch (n->kind) {
    case N_INT:
    case N_BOOL:
    case N_NULL:
        x_mov_ri(reg, (uint64_t)(int64_t)n->cval);
        return;
    case N_FLOAT:
        x_mov_ri(reg, fval_bits(n->fval, n->type));
        return;
    case N_IDENT:
        load_var(n->sym, reg);
        return;
    default:
        die("internal error: non-simple expr in gen_simple_into_reg");
    }
}

// Returns true if evaluating `n` in `release` mode is guaranteed not to issue
// a function/runtime call (and therefore preserves volatile scratch registers R8..R11).
static bool is_call_free_expr(Node *n, bool release) {
    if (!n || !release) return false;
    if (n->is_const) return true;
    switch (n->kind) {
    case N_INT:
    case N_BOOL:
    case N_NULL:
    case N_FLOAT:
        return true;
    case N_IDENT: {
        if (n->sym->kind == SYM_FN) return true;
        Type *t = n->sym->type;
        return !n->implicit_slice &&
               (t->kind == TY_INT || t->kind == TY_ENUM || t->kind == TY_BOOL ||
                t->kind == TY_FLOAT || t->kind == TY_PTR || t->kind == TY_FN);
    }
    case N_UNARY:
        return is_call_free_expr(n->lhs, release);
    case N_CONV:
        return n->type != &ty_str && is_call_free_expr(n->lhs, release);
    case N_DEREF:
    case N_FIELD:
        return !is_aggregate_type(n->type) && n->type->kind != TY_ARRAY &&
               n->type->kind != TY_SLICE && n->type != &ty_str &&
               is_call_free_expr(n->lhs, release);
    case N_INDEX: {
        if (is_aggregate_type(n->type) || n->type->kind == TY_ARRAY ||
            n->type->kind == TY_SLICE || n->type == &ty_str) {
            return false;
        }
        if (n->lhs->kind == N_IDENT &&
            (n->lhs->type->kind == TY_SLICE || n->lhs->type == &ty_str ||
             (n->lhs->type->kind == TY_ARRAY && !n->lhs->implicit_slice))) {
            return is_simple_expr(n->rhs) || is_call_free_expr(n->rhs, release);
        }
        return n->lhs->type->kind == TY_PTR &&
               is_call_free_expr(n->lhs, release) && is_call_free_expr(n->rhs, release);
    }
    case N_BINARY: {
        if (n->lhs->type == &ty_str) return false;
        if (n->op == T_SLASH || n->op == T_PERCENT) {
            int32_t imm = 0;
            if (!(fits_imm32(n->rhs, &imm) && imm > 0)) return false;
        }
        return is_call_free_expr(n->lhs, release) && is_call_free_expr(n->rhs, release);
    }
    default:
        return false;
    }
}

static bool node_reads_sym(Node *n, Symbol *s) {
    if (!n || !s) return false;
    if (n->kind == N_IDENT && n->sym == s) return true;
    if (n->kind == N_IDENT && s->alias_of && n->sym && n->sym->alias_of == s->alias_of) return true;
    if (node_reads_sym(n->lhs, s) || node_reads_sym(n->rhs, s) ||
        node_reads_sym(n->cond, s) || node_reads_sym(n->body, s) ||
        node_reads_sym(n->els, s) || node_reads_sym(n->lo, s) ||
        node_reads_sym(n->hi, s) || node_reads_sym(n->by, s) ||
        node_reads_sym(n->init, s) || node_reads_sym(n->step, s)) {
        return true;
    }
    for (int i = 0; i < n->list.len; i++) {
        if (node_reads_sym(n->list.items[i], s)) return true;
    }
    return false;
}

static bool node_reads_xmm(Node *n, int xmm) {
    if (!n || xmm < 0) return false;
    if (n->kind == N_IDENT && !n->sym->is_const_alias && n->sym->xmm_reg == xmm) return true;
    if (node_reads_xmm(n->lhs, xmm) || node_reads_xmm(n->rhs, xmm) ||
        node_reads_xmm(n->cond, xmm) || node_reads_xmm(n->body, xmm) ||
        node_reads_xmm(n->els, xmm) || node_reads_xmm(n->lo, xmm) ||
        node_reads_xmm(n->hi, xmm) || node_reads_xmm(n->by, xmm) ||
        node_reads_xmm(n->init, xmm) || node_reads_xmm(n->step, xmm)) {
        return true;
    }
    for (int i = 0; i < n->list.len; i++) {
        if (node_reads_xmm(n->list.items[i], xmm)) return true;
    }
    return false;
}

static bool is_nonneg_expr(Node *n) {
    if (!n) return false;
    if (n->is_const) {
        return (n->type && (n->type->kind == TY_INT || n->type == &ty_bool)) ? (n->cval >= 0) : false;
    }
    switch (n->kind) {
    case N_INT:
    case N_BOOL:
        return n->cval >= 0;
    case N_IDENT:
        if (!n->sym) return false;
        if (n->sym->is_const_alias) return n->sym->cval >= 0;
        return n->sym->known_nonneg ||
               (n->type && n->type->kind == TY_INT && !n->type->is_signed);
    case N_CALL:
        return n->builtin == B_LEN || n->builtin == B_SIZEOF || n->builtin == B_ALIGNOF;
    case N_CONV:
        if (!n->type || n->type->kind != TY_INT) return false;
        if (!n->type->is_signed) return true;
        if (n->lhs->type && n->lhs->type->kind == TY_INT) {
            if (!n->lhs->type->is_signed && n->type->size > n->lhs->type->size) return true;
            if (n->lhs->type->is_signed && n->type->size >= n->lhs->type->size && is_nonneg_expr(n->lhs)) return true;
        }
        return false;
    case N_BINARY:
        if (n->op == T_AMP) {
            return is_nonneg_expr(n->lhs) || is_nonneg_expr(n->rhs);
        }
        if (n->op == T_SHR) {
            return is_nonneg_expr(n->lhs);
        }
        if (n->op == T_SLASH || n->op == T_PERCENT) {
            return is_nonneg_expr(n->lhs) && is_nonneg_expr(n->rhs);
        }
        return false;
    default:
        return false;
    }
}

// Multiplies `reg` by `size`, using fast shifts for powers of two (1, 2, 4, 8, 16, 32, 64).
static void scale_reg_by_size(int reg, int size, int scratch) {
    if (size <= 1) return;
    if (size == 2)  { x_shift_imm(4, 1, reg, 1); return; }
    if (size == 4)  { x_shift_imm(4, 1, reg, 2); return; }
    if (size == 8)  { x_shift_imm(4, 1, reg, 3); return; }
    if (size == 16) { x_shift_imm(4, 1, reg, 4); return; }
    if (size == 32) { x_shift_imm(4, 1, reg, 5); return; }
    if (size == 64) { x_shift_imm(4, 1, reg, 6); return; }
    x_mov_ri(scratch, (uint64_t)size);
    x_imul_rr(1, reg, scratch);
}

// Loads float value (f32 or f64) from GPR `gpr` into `xmm` as a 64-bit double.
static void gpr_to_xmm_f64(int xmm, int gpr, Type *t) {
    x_movq_xmm_gpr(xmm, gpr);
    if (t == &ty_f32) {
        x_cvtss2sd(xmm, xmm);
    }
}

// Converts `xmm` (64-bit double) back into `gpr` in the representation of `t` (f32 or f64).
static void xmm_f64_to_gpr(int gpr, int xmm, Type *t) {
    if (t == &ty_f32) {
        x_cvtsd2ss(xmm, xmm);
    }
    x_movq_gpr_xmm(gpr, xmm);
    if (t == &ty_f32) {
        x_mov_rr(0, gpr, gpr); // zero-extend 32-bit float bits
    }
}

static bool is_direct_xmm_const(Node *n, uint64_t *bits_out) {
    if (!n || !n->type || n->type->kind != TY_FLOAT) return false;
    if (n->is_const || n->kind == N_FLOAT) {
        double d = (n->type == &ty_f32) ? (double)(float)n->fval : n->fval;
        *bits_out = fval_bits(d, &ty_f64);
        return true;
    }
    if (n->kind == N_IDENT && !n->implicit_slice && n->sym && n->sym->is_const_alias) {
        double d = (n->type == &ty_f32) ? (double)(float)n->sym->fval : n->sym->fval;
        *bits_out = fval_bits(d, &ty_f64);
        return true;
    }
    return false;
}

static bool is_direct_xmm_reg(Node *n) {
    return n && n->kind == N_IDENT && !n->implicit_slice && n->sym &&
           !n->sym->is_const_alias && n->sym->xmm_reg >= 0 && n->type == &ty_f64;
}

static int find_hoisted_fconst(CG *cg, uint64_t bits) {
    if (!cg) return -1;
    for (int i = 0; i < cg->num_hoisted_fconst; i++) {
        if (cg->hoisted_fconst[i].bits == bits) return cg->hoisted_fconst[i].xmm;
    }
    return -1;
}

static bool is_f64_two(Node *n) {
    uint64_t bits = 0;
    return is_direct_xmm_const(n, &bits) && bits == 0x4000000000000000ULL;
}

// Returns true if floating-point expression `n` can be evaluated directly in volatile
// XMM registers `XMM[xmm .. cg->xmm_eval_limit]` without function calls or stack spills.
static bool can_eval_xmm(CG *cg, Node *n, int xmm) {
    int lim = cg ? cg->xmm_eval_limit : 5;
    if (!n || xmm > lim || !n->type || n->type->kind != TY_FLOAT) return false;
    if (is_simple_expr(n)) return true;
    if (n->kind == N_CONV && n->lhs->type->kind == TY_INT && n->lhs->type->is_signed &&
        is_simple_expr(n->lhs)) {
        return true;
    }
    if (n->kind == N_UNARY && n->op == T_MINUS && can_eval_xmm(cg, n->lhs, xmm) && xmm < lim) {
        return true;
    }
    if (n->kind == N_BINARY &&
        (n->op == T_PLUS || n->op == T_MINUS || n->op == T_STAR || n->op == T_SLASH)) {
        if (n->op == T_STAR && n->type == &ty_f64) {
            if (is_f64_two(n->lhs)) return can_eval_xmm(cg, n->rhs, xmm);
            if (is_f64_two(n->rhs)) return can_eval_xmm(cg, n->lhs, xmm);
        }
        uint64_t dummy = 0;
        if (is_direct_xmm_reg(n->rhs) || is_direct_xmm_const(n->rhs, &dummy)) {
            return can_eval_xmm(cg, n->lhs, xmm);
        }
        return xmm < lim && can_eval_xmm(cg, n->lhs, xmm) && can_eval_xmm(cg, n->rhs, xmm + 1);
    }
    return false;
}

// Returns true if `n` evaluates left-linearly using only `dst_xmm` (without touching `dst_xmm + 1`)
// and never reads `dst_xmm`.
static bool can_eval_xmm_in_place(Node *n, int dst_xmm) {
    if (!n || dst_xmm < 0 || !n->type || n->type != &ty_f64) return false;
    if (node_reads_xmm(n, dst_xmm)) return false;
    if (is_simple_expr(n)) return true;
    if (n->kind == N_CONV && n->lhs->type->kind == TY_INT && n->lhs->type->is_signed &&
        is_simple_expr(n->lhs)) {
        return true;
    }
    if (n->kind == N_BINARY &&
        (n->op == T_PLUS || n->op == T_MINUS || n->op == T_STAR || n->op == T_SLASH)) {
        if (n->op == T_STAR) {
            if (is_f64_two(n->lhs)) return can_eval_xmm_in_place(n->rhs, dst_xmm);
            if (is_f64_two(n->rhs)) return can_eval_xmm_in_place(n->lhs, dst_xmm);
        }
        uint64_t dummy = 0;
        if (is_direct_xmm_reg(n->rhs) || is_direct_xmm_const(n->rhs, &dummy)) {
            return can_eval_xmm_in_place(n->lhs, dst_xmm);
        }
    }
    return false;
}

// Evaluates `n` directly into `XMM[xmm]` as a 64-bit IEEE-754 double (preserving f32 rounding when `n->type == &ty_f32`).
static void gen_float_xmm(CG *cg, Node *n, int xmm) {
    uint64_t fbits = 0;
    if (is_direct_xmm_const(n, &fbits)) {
        int hx = find_hoisted_fconst(cg, fbits);
        if (hx >= 0) {
            x_movsd_rr(xmm, hx);
        } else if (fbits == 0) {
            x_xorpd(xmm, xmm);
        } else {
            x_load_sd_rip(xmm, SEC_RDATA, add_f64_const(cg, fbits));
        }
        return;
    }
    if (is_simple_expr(n)) {
        if (n->kind == N_IDENT && !n->implicit_slice) {
            if (n->sym->xmm_reg >= 0 && n->type == &ty_f64) {
                x_movsd_rr(xmm, n->sym->xmm_reg);
                return;
            }
            if (n->sym->hw_reg >= 0 && n->type == &ty_f64) {
                x_movq_xmm_gpr(xmm, n->sym->hw_reg);
                return;
            }
            if (!n->sym->is_global && n->sym->hw_reg < 0 && n->type == &ty_f64) {
                x_load_sd(xmm, RBP, slot_disp(n->sym->slot));
                return;
            }
        }
        gen_simple_into_reg(n, RAX);
        gpr_to_xmm_f64(xmm, RAX, n->type);
        return;
    }
    if (n->kind == N_CONV && n->lhs->type->kind == TY_INT && n->lhs->type->is_signed &&
        is_simple_expr(n->lhs)) {
        if (n->lhs->kind == N_IDENT && !n->lhs->implicit_slice && n->lhs->sym->hw_reg >= 0) {
            x_cvtsi2sd(xmm, n->lhs->sym->hw_reg);
        } else {
            gen_simple_into_reg(n->lhs, RAX);
            x_cvtsi2sd(xmm, RAX);
        }
        if (n->type == &ty_f32) {
            x_cvtsd2ss(xmm, xmm);
            x_cvtss2sd(xmm, xmm);
        }
        return;
    }
    if (n->kind == N_UNARY && n->op == T_MINUS) {
        x_xorpd(xmm, xmm);
        gen_float_xmm(cg, n->lhs, xmm + 1);
        x_sse_sd(0x5C, xmm, xmm + 1); // subsd 0.0, lhs
        return;
    }
    if (n->kind == N_BINARY) {
        // IEEE-754 exact strength reduction: `2.0 * x` / `x * 2.0` -> `x + x` (addsd).
        if (n->op == T_STAR && n->type == &ty_f64) {
            if (is_f64_two(n->lhs)) {
                gen_float_xmm(cg, n->rhs, xmm);
                x_sse_sd(0x58, xmm, xmm);
                return;
            }
            if (is_f64_two(n->rhs)) {
                gen_float_xmm(cg, n->lhs, xmm);
                x_sse_sd(0x58, xmm, xmm);
                return;
            }
        }
        gen_float_xmm(cg, n->lhs, xmm);
        uint8_t op = (n->op == T_PLUS)  ? 0x58
                   : (n->op == T_MINUS) ? 0x5C
                   : (n->op == T_STAR)  ? 0x59 : 0x5E;
        if (is_direct_xmm_reg(n->rhs)) {
            x_sse_sd(op, xmm, n->rhs->sym->xmm_reg);
        } else if (is_direct_xmm_const(n->rhs, &fbits)) {
            int hx = find_hoisted_fconst(cg, fbits);
            if (hx >= 0) x_sse_sd(op, xmm, hx);
            else         x_sse_sd_rip(op, xmm, SEC_RDATA, add_f64_const(cg, fbits));
        } else {
            gen_float_xmm(cg, n->rhs, xmm + 1);
            x_sse_sd(op, xmm, xmm + 1);
        }
        if (n->type == &ty_f32) {
            x_cvtsd2ss(xmm, xmm);
            x_cvtss2sd(xmm, xmm);
        }
        return;
    }
}

// Emits float comparison result (0 or 1 in RAX) from `XMM0` (lhs) and `XMM1` (rhs).
static void emit_xmm_cmp_rax(TokKind op) {
    if (op == T_LT) {
        x_ucomisd(1, 0);
        x_setcc(CC_A, RAX);
    } else if (op == T_LE) {
        x_ucomisd(1, 0);
        x_setcc(CC_AE, RAX);
    } else if (op == T_GT) {
        x_ucomisd(0, 1);
        x_setcc(CC_A, RAX);
    } else if (op == T_GE) {
        x_ucomisd(0, 1);
        x_setcc(CC_AE, RAX);
    } else if (op == T_EQ) {
        x_ucomisd(0, 1);
        x_setcc(CC_E, RAX);
        x_setcc(CC_NP, RCX);
        x_alu_rr(ALU_AND, 0, RAX, RCX);
    } else { // T_NE
        x_ucomisd(0, 1);
        x_setcc(CC_NE, RAX);
        x_setcc(CC_P, RCX);
        x_alu_rr(ALU_OR, 0, RAX, RCX);
    }
    x_movzx8(RAX, RAX);
}

// Combines RAX (left) and RCX (right) of float type `t` -> RAX.
static void gen_float_op(TokKind op, Type *t) {
    gpr_to_xmm_f64(0, RAX, t); // XMM0 = lhs
    gpr_to_xmm_f64(1, RCX, t); // XMM1 = rhs

    switch (op) {
    case T_PLUS:
        x_sse_sd(0x58, 0, 1); // addsd xmm0, xmm1
        xmm_f64_to_gpr(RAX, 0, t);
        return;
    case T_MINUS:
        x_sse_sd(0x5C, 0, 1); // subsd xmm0, xmm1
        xmm_f64_to_gpr(RAX, 0, t);
        return;
    case T_STAR:
        x_sse_sd(0x59, 0, 1); // mulsd xmm0, xmm1
        xmm_f64_to_gpr(RAX, 0, t);
        return;
    case T_SLASH:
        x_sse_sd(0x5E, 0, 1); // divsd xmm0, xmm1
        xmm_f64_to_gpr(RAX, 0, t);
        return;
    case T_EQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE:
        emit_xmm_cmp_rax(op);
        return;
    default:
        die("internal error: unhandled float op in codegen");
    }
}

static void gen_int_op_src_reg(CG *cg, TokKind op, Type *t, Pos pos, int src_reg) {
    bool is_wrap = (op == T_PLUSW || op == T_MINUSW || op == T_STARW);

    switch (op) {
    case T_PLUS:
    case T_PLUSW:
        if (!is_wrap && !cg->release) {
            if (t->size == 8) {
                x_alu_rr(ALU_ADD, 1, RAX, src_reg);
                emit_trap_if(cg, t->is_signed ? CC_O : CC_B, pos, "integer addition overflow");
            } else {
                x_alu_rr(ALU_ADD, 1, RAX, src_reg);
                check_and_normalize_sub64(cg, t, t->is_signed, pos, "integer addition overflow");
            }
        } else {
            x_alu_rr(ALU_ADD, 1, RAX, src_reg);
            normalize_rax(t);
        }
        return;

    case T_MINUS:
    case T_MINUSW:
        if (!is_wrap && !cg->release) {
            if (t->size == 8) {
                x_alu_rr(ALU_SUB, 1, RAX, src_reg);
                emit_trap_if(cg, t->is_signed ? CC_O : CC_B, pos, "integer subtraction overflow");
            } else {
                x_alu_rr(ALU_SUB, 1, RAX, src_reg);
                check_and_normalize_sub64(cg, t, true, pos, "integer subtraction overflow");
            }
        } else {
            x_alu_rr(ALU_SUB, 1, RAX, src_reg);
            normalize_rax(t);
        }
        return;

    case T_STAR:
    case T_STARW:
        if (!is_wrap && !cg->release) {
            if (t->size == 8) {
                if (t->is_signed) {
                    x_imul_rr(1, RAX, src_reg);
                    emit_trap_if(cg, CC_O, pos, "integer multiplication overflow");
                } else {
                    x_f7(4, 1, src_reg); // mul src_reg -> RDX:RAX, sets CF/OF if RDX != 0
                    emit_trap_if(cg, CC_O, pos, "integer multiplication overflow");
                }
            } else {
                x_imul_rr(1, RAX, src_reg);
                check_and_normalize_sub64(cg, t, t->is_signed, pos, "integer multiplication overflow");
            }
        } else {
            x_imul_rr(1, RAX, src_reg);
            normalize_rax(t);
        }
        return;

    case T_SLASH:
    case T_PERCENT: {
        // Spec §8.4: division by zero and signed MIN / -1 ALWAYS trap.
        x_test_rr(1, src_reg, src_reg);
        emit_trap_if(cg, CC_E, pos, "division by zero");

        if (t->is_signed) {
            // Check MIN / -1 for the operand width.
            int ok = x_label();
            x_alu_ri(ALU_CMP, 1, src_reg, -1);
            x_jcc(CC_NE, ok);
            int64_t minv = (t->size == 8) ? INT64_MIN : -(1LL << (t->size * 8 - 1));
            x_mov_ri(RDX, (uint64_t)minv);
            x_alu_rr(ALU_CMP, 1, RAX, RDX);
            emit_trap_if(cg, CC_E, pos, "integer division overflow (MIN / -1)");
            x_bind(ok);

            x_cqo();
            x_f7(7, 1, src_reg); // idiv src_reg
        } else {
            x_mov_ri(RDX, 0);
            x_f7(6, 1, src_reg); // div src_reg
        }
        if (op == T_PERCENT) x_mov_rr(1, RAX, RDX);
        normalize_rax(t);
        return;
    }

    case T_AMP:
        x_alu_rr(ALU_AND, 1, RAX, src_reg);
        return;
    case T_PIPE:
        x_alu_rr(ALU_OR, 1, RAX, src_reg);
        return;
    case T_CARET:
        x_alu_rr(ALU_XOR, 1, RAX, src_reg);
        return;

    case T_SHL:
    case T_SHR: {
        int bits = t->size * 8;
        if (!cg->release) {
            x_alu_ri(ALU_CMP, 1, src_reg, bits);
            emit_trap_if(cg, CC_AE, pos, "shift count >= bit width of type");
        } else if (bits < 64) {
            x_alu_ri(ALU_AND, 0, src_reg, bits - 1);
        }
        if (op == T_SHL) {
            x_shift_cl(4, 1, RAX); // shl rax, cl
            normalize_rax(t);
        } else {
            x_shift_cl(t->is_signed ? 7 : 5, 1, RAX); // sar / shr rax, cl
            normalize_rax(t);
        }
        return;
    }

    case T_EQ: case T_NE: case T_LT: case T_LE: case T_GT: case T_GE: {
        x_alu_rr(ALU_CMP, 1, RAX, src_reg);
        int cc = CC_E;
        bool s = t->is_signed;
        switch (op) {
        case T_EQ: cc = CC_E; break;
        case T_NE: cc = CC_NE; break;
        case T_LT: cc = s ? CC_L  : CC_B;  break;
        case T_LE: cc = s ? CC_LE : CC_BE; break;
        case T_GT: cc = s ? CC_G  : CC_A;  break;
        case T_GE: cc = s ? CC_GE : CC_AE; break;
        default: break;
        }
        x_setcc(cc, RAX);
        x_movzx8(RAX, RAX);
        return;
    }

    default:
        die("internal error: unhandled binary op in codegen");
    }
}

static void gen_int_op(CG *cg, TokKind op, Type *t, Pos pos) {
    gen_int_op_src_reg(cg, op, t, pos, RCX);
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

static void gen_expr(CG *cg, Node *n);
static void gen_cond_jump(CG *cg, Node *cond, int target, bool jump_if_true);
static bool try_gen_u8_pred_lut_val(CG *cg, Node *n);
static bool try_gen_u8_pred_lut_jump(CG *cg, Node *n, int target, bool jump_if_true);

// Compares string in `(r_ptr, r_len)` against a compile-time literal `(lit, lit_len)` (`lit_len <= 8`),
// jumping to `target` when equal (if `jump_if_eq`) or not equal (if `!jump_if_eq`).
// Preserves `r_ptr` and `r_len` (must not be RAX or RCX); clobbers RAX, RCX.
static void emit_str_lit_cmp_jump(int r_ptr, int r_len, const char *lit, int lit_len,
                                  int target, bool jump_if_eq, bool skip_len_check) {
    if (lit_len == 0) {
        if (!skip_len_check) {
            x_test_rr(1, r_len, r_len);
            x_jcc(jump_if_eq ? CC_E : CC_NE, target);
        } else if (jump_if_eq) {
            x_jmp(target);
        }
        return;
    }
    int l_miss = jump_if_eq ? x_label() : target;
    if (!skip_len_check) {
        x_alu_ri(ALU_CMP, 1, r_len, lit_len);
        x_jcc(CC_NE, l_miss);
    }
    if (lit_len == 1) {
        x_cmp_m8_imm(r_ptr, 0, (uint8_t)lit[0]);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    } else if (lit_len == 2) {
        uint16_t v = 0;
        memcpy(&v, lit, 2);
        x_load_sized(RAX, r_ptr, 0, 2, false);
        x_alu_ri(ALU_CMP, 0, RAX, (int32_t)v);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    } else if (lit_len == 3) {
        uint16_t v = 0;
        memcpy(&v, lit, 2);
        x_load_sized(RAX, r_ptr, 0, 2, false);
        x_alu_ri(ALU_CMP, 0, RAX, (int32_t)v);
        x_jcc(CC_NE, l_miss);
        x_cmp_m8_imm(r_ptr, 2, (uint8_t)lit[2]);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    } else if (lit_len == 4) {
        uint32_t v = 0;
        memcpy(&v, lit, 4);
        x_load_sized(RAX, r_ptr, 0, 4, false);
        x_alu_ri(ALU_CMP, 0, RAX, (int32_t)v);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    } else if (lit_len < 8) {
        uint32_t v0 = 0, v1 = 0;
        memcpy(&v0, lit, 4);
        memcpy(&v1, lit + lit_len - 4, 4);
        x_load_sized(RAX, r_ptr, 0, 4, false);
        x_alu_ri(ALU_CMP, 0, RAX, (int32_t)v0);
        x_jcc(CC_NE, l_miss);
        x_load_sized(RAX, r_ptr, lit_len - 4, 4, false);
        x_alu_ri(ALU_CMP, 0, RAX, (int32_t)v1);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    } else { // lit_len == 8
        uint64_t v = 0;
        memcpy(&v, lit, 8);
        x_load(RAX, r_ptr, 0);
        x_mov_ri(RCX, v);
        x_alu_rr(ALU_CMP, 1, RAX, RCX);
        x_jcc(jump_if_eq ? CC_E : CC_NE, target);
    }
    if (jump_if_eq) x_bind(l_miss);
}
static void gen_block(CG *cg, Node *b);
static bool can_inline_fn(CG *cg, Node *callee);
static void gen_inline_call(CG *cg, Node *n, Node *callee);

// Evaluates an array or slice expression `base` into (RAX = data_ptr, RDX = len).
static void gen_collection_ptr_len(CG *cg, Node *base) {
    gen_expr(cg, base);
    if (base->type->kind == TY_ARRAY && !base->implicit_slice) {
        x_mov_ri(RDX, (uint64_t)base->type->array_len);
    }
}

static bool node_modifies_or_addrs_sym(Node *n, Symbol *s);

// Returns true if `idx` is the induction variable of an active `loop i in lo..hi`
// whose range `[lo, hi)` is statically guaranteed to lie within `0 .. len(base)`.
static bool is_range_loop_in_bounds(CG *cg, Node *base, Node *idx) {
    if (!base || !idx || idx->kind != N_IDENT || !idx->sym || !idx->sym->readonly) return false;
    for (int k = cg->num_range_loops - 1; k >= 0; k--) {
        Node *L = cg->range_loops[k];
        if (L->sym != idx->sym) continue;
        if (!L->lo || !L->lo->is_const || L->lo->cval < 0) return false;
        if (base->type->kind == TY_ARRAY && !base->implicit_slice) {
            if (L->hi && L->hi->is_const && L->hi->cval <= base->type->array_len) {
                return true;
            }
        }
        if (base->kind == N_IDENT && base->sym && L->hi &&
            L->hi->kind == N_CALL && L->hi->builtin == B_LEN &&
            L->hi->list.len == 1 && L->hi->list.items[0]->kind == N_IDENT &&
            L->hi->list.items[0]->sym == base->sym &&
            !node_modifies_or_addrs_sym(L->body, base->sym)) {
            return true;
        }
    }
    return false;
}

// Matches `idx` as `reg_var` or (in release mode on 64-bit integers) `reg_var ± const`.
static bool match_reg_plus_const(CG *cg, Node *idx, int *out_reg, int64_t *out_disp_elems, Symbol **out_sym) {
    if (!idx) return false;
    if (idx->kind == N_IDENT && !idx->implicit_slice && idx->sym &&
        !idx->sym->is_const_alias && idx->sym->hw_reg >= 0) {
        *out_reg = idx->sym->hw_reg;
        *out_disp_elems = 0;
        if (out_sym) *out_sym = idx->sym;
        return true;
    }
    if (cg->release && idx->kind == N_BINARY && (idx->op == T_PLUS || idx->op == T_MINUS) &&
        idx->type && idx->type->kind == TY_INT && idx->type->size == 8) {
        if (idx->lhs->kind == N_IDENT && !idx->lhs->implicit_slice && idx->lhs->sym &&
            !idx->lhs->sym->is_const_alias && idx->lhs->sym->hw_reg >= 0 &&
            idx->lhs->type->size == 8 && idx->rhs->is_const) {
            *out_reg = idx->lhs->sym->hw_reg;
            *out_disp_elems = (idx->op == T_PLUS) ? (int64_t)idx->rhs->cval : -(int64_t)idx->rhs->cval;
            if (out_sym) *out_sym = idx->lhs->sym;
            return true;
        }
        if (idx->op == T_PLUS && idx->lhs->is_const && idx->rhs->kind == N_IDENT &&
            !idx->rhs->implicit_slice && idx->rhs->sym && !idx->rhs->sym->is_const_alias &&
            idx->rhs->sym->hw_reg >= 0 && idx->rhs->type->size == 8) {
            *out_reg = idx->rhs->sym->hw_reg;
            *out_disp_elems = (int64_t)idx->lhs->cval;
            if (out_sym) *out_sym = idx->rhs->sym;
            return true;
        }
    }
    return false;
}

// Evaluates `n` (an N_INDEX node `base[idx]`), performs bounds checking
// (`0 <= idx < len`) for arrays/slices or a debug null check for pointers,
// and returns the element address in RAX.
static void gen_index_addr(CG *cg, Node *n) {
    Type *bt = n->lhs->type;
    Type *elem_t = (bt == &ty_str) ? &ty_u8 : bt->elem;

    if (bt->kind == TY_PTR) {
        gen_expr(cg, n->lhs); // RAX = ptr
        if (!cg->release) {
            x_test_rr(1, RAX, RAX);
            emit_trap_if(cg, CC_E, n->pos, "null pointer dereference");
        }
        if (n->rhs->is_const) {
            int64_t off = (int64_t)n->rhs->cval * elem_t->size;
            if (off == 0) return;
            if (off >= INT32_MIN && off <= INT32_MAX) {
                x_alu_ri(ALU_ADD, 1, RAX, (int32_t)off);
                return;
            }
        }
        if (is_simple_expr(n->rhs)) {
            x_mov_rr(1, RCX, RAX);
            gen_simple_into_reg(n->rhs, RAX);
        } else {
            int s_ptr = push_temp(cg);
            gen_expr(cg, n->rhs); // RAX = idx
            pop_temp(cg, s_ptr, RCX); // RCX = ptr
        }
        scale_reg_by_size(RAX, elem_t->size, RDX);
        x_alu_rr(ALU_ADD, 1, RAX, RCX);
        return;
    }

    bool proven_in_bounds = is_range_loop_in_bounds(cg, n->lhs, n->rhs);

    // Fast path for fixed-size array variable `arr[idx]`: zero stack spills.
    if (n->lhs->kind == N_IDENT && bt->kind == TY_ARRAY && !n->lhs->implicit_slice) {
        Symbol *s = n->lhs->sym;
        if (n->rhs->is_const) {
            // Bounds already verified at compile time by check.c.
            int32_t off = (int32_t)((int64_t)n->rhs->cval * elem_t->size);
            if (!s->is_global && s->kind != SYM_PARAM) {
                x_lea(RAX, RBP, slot_disp(s->slot) + off);
            } else {
                load_var(s, RAX);
                if (off != 0) x_alu_ri(ALU_ADD, 1, RAX, off);
            }
            return;
        }
        gen_expr(cg, n->rhs); // RAX = idx
        if (!proven_in_bounds) {
            x_alu_ri(ALU_CMP, 1, RAX, bt->array_len);
            emit_trap_if(cg, CC_AE, n->rhs->pos, "index out of bounds");
        }
        scale_reg_by_size(RAX, elem_t->size, RDX);
        load_var(s, RCX);
        x_alu_rr(ALU_ADD, 1, RAX, RCX);
        return;
    }

    // Fast path for slice or string variable `s[idx]`: zero stack spills when `idx` doesn't mutate `s`.
    if (n->lhs->kind == N_IDENT && (bt->kind == TY_SLICE || bt == &ty_str) &&
        (is_simple_expr(n->rhs) || (!n->lhs->sym->is_global && !node_modifies_or_addrs_sym(n->rhs, n->lhs->sym)))) {
        Symbol *s = n->lhs->sym;
        int idx_reg = -1;
        int64_t disp_elems = 0;
        if ((cg->release || proven_in_bounds) && s->hw_reg >= 0 &&
            (elem_t->size == 1 || elem_t->size == 2 || elem_t->size == 4 || elem_t->size == 8) &&
            match_reg_plus_const(cg, n->rhs, &idx_reg, &disp_elems, NULL)) {
            int64_t disp_bytes = disp_elems * elem_t->size;
            if (disp_bytes >= INT32_MIN && disp_bytes <= INT32_MAX) {
                x_lea_sib_disp(RAX, s->hw_reg, idx_reg, elem_t->size, (int32_t)disp_bytes);
                return;
            }
        }
        if (is_simple_expr(n->rhs)) gen_simple_into_reg(n->rhs, RAX);
        else                        gen_expr(cg, n->rhs);
        if (!cg->release && !proven_in_bounds) {
            x_load(RDX, RBP, slot_disp(s->slot) + 8);
            x_alu_rr(ALU_CMP, 1, RAX, RDX);
            emit_trap_if(cg, CC_AE, n->rhs->pos, "index out of bounds");
        }
        if (n->rhs->is_const && n->rhs->cval == 0) {
            if (s->hw_reg >= 0) x_mov_rr(1, RAX, s->hw_reg);
            else                x_load(RAX, RBP, slot_disp(s->slot));
            return;
        }
        if (s->hw_reg >= 0 && (elem_t->size == 1 || elem_t->size == 2 || elem_t->size == 4 || elem_t->size == 8)) {
            x_lea_sib(RAX, s->hw_reg, RAX, elem_t->size);
            return;
        }
        scale_reg_by_size(RAX, elem_t->size, RDX);
        if (s->hw_reg >= 0) {
            x_alu_rr(ALU_ADD, 1, RAX, s->hw_reg);
        } else {
            x_load(RCX, RBP, slot_disp(s->slot));
            x_alu_rr(ALU_ADD, 1, RAX, RCX);
        }
        return;
    }

    gen_collection_ptr_len(cg, n->lhs);
    int s_ptr = push_temp(cg);
    x_mov_rr(1, RAX, RDX);
    int s_len = push_temp(cg);

    gen_expr(cg, n->rhs); // RAX = idx
    pop_temp(cg, s_len, RDX); // RDX = len
    pop_temp(cg, s_ptr, RCX); // RCX = base_ptr

    // Bounds check: if idx is signed and < 0, or unsigned(idx) >= len -> trap.
    if (!cg->release) {
        x_alu_rr(ALU_CMP, 1, RAX, RDX);
        emit_trap_if(cg, CC_AE, n->rhs->pos, "index out of bounds");
    }

    scale_reg_by_size(RAX, elem_t->size, RDX);
    x_alu_rr(ALU_ADD, 1, RAX, RCX); // RAX = base_ptr + idx * elem_size
}

static void gen_lvalue_addr(CG *cg, Node *n);
static void emit_defers_from(CG *cg, int limit);
static void gen_init_at_addr(CG *cg, int addr_slot, Node *rhs, Type *t);

static void gen_lvalue_addr(CG *cg, Node *n) {
    if (n->kind == N_IDENT) {
        Symbol *s = n->sym;
        if (s->is_global) {
            x_lea_rip(RAX, SEC_DATA, s->data_off);
        } else if (s->kind == SYM_PARAM && (s->type->kind == TY_ARRAY || is_aggregate_type(s->type))) {
            x_load(RAX, RBP, slot_disp(s->slot));
        } else {
            x_lea(RAX, RBP, slot_disp(s->slot));
        }
        return;
    }
    if (n->kind == N_INDEX) {
        gen_index_addr(cg, n);
        return;
    }
    if (n->kind == N_DEREF) {
        gen_expr(cg, n->lhs);
        if (!cg->release) {
            x_test_rr(1, RAX, RAX);
            emit_trap_if(cg, CC_E, n->pos, "null pointer dereference");
        }
        return;
    }
    if (n->kind == N_FIELD) {
        Type *bt = n->lhs->type;
        if (bt->kind == TY_PTR) {
            // Auto-dereference `ptr.field`!
            gen_expr(cg, n->lhs);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer dereference");
            }
        } else if (n->lhs->kind == N_STRUCT_LIT || n->lhs->kind == N_ENUM_LIT ||
                   n->lhs->kind == N_CALL || n->lhs->kind == N_TRY) {
            gen_expr(cg, n->lhs); // RAX = temp struct address
        } else {
            gen_lvalue_addr(cg, n->lhs);
        }
        if (n->field_offset != 0) {
            x_alu_ri(ALU_ADD, 1, RAX, n->field_offset);
        }
        return;
    }
    die("internal error: invalid lvalue in gen_lvalue_addr");
}

// Describes a direct x86-64 memory operand `[base + disp]` or `[base + index*scale + disp]`.
typedef struct {
    bool is_sib;
    int base;
    int index;
    int scale;
    int32_t disp;
    int size;
    bool is_signed;
    Symbol *base_sym;
    Symbol *idx_sym;
} MemOp;

static bool match_fast_mem_op(CG *cg, Node *n, MemOp *out) {
    if (!n || !n->type) return false;
    Type *t = n->type;
    if (t->kind == TY_ARRAY || is_aggregate_type(t) || t->kind == TY_SLICE || t == &ty_str) {
        return false;
    }
    if (t->size != 1 && t->size != 2 && t->size != 4 && t->size != 8) return false;

    if (n->kind == N_INDEX) {
        if (!n->lhs || n->lhs->kind != N_IDENT || n->lhs->implicit_slice || !n->lhs->sym ||
            n->lhs->sym->is_const_alias || n->lhs->sym->hw_reg < 0) {
            return false;
        }
        Type *bt = n->lhs->type;
        if (bt->kind != TY_PTR && bt->kind != TY_SLICE && bt != &ty_str) return false;
        bool safe = cg->release || ((bt->kind == TY_SLICE || bt == &ty_str) && is_range_loop_in_bounds(cg, n->lhs, n->rhs));
        if (!safe) return false;
        int idx_reg = -1;
        int64_t disp_elems = 0;
        Symbol *idx_sym = NULL;
        if (match_reg_plus_const(cg, n->rhs, &idx_reg, &disp_elems, &idx_sym)) {
            int64_t disp_bytes = disp_elems * t->size;
            if (disp_bytes >= INT32_MIN && disp_bytes <= INT32_MAX) {
                *out = (MemOp){true, n->lhs->sym->hw_reg, idx_reg, t->size, (int32_t)disp_bytes,
                               t->size, t->is_signed, n->lhs->sym, idx_sym};
                return true;
            }
        }
        if (n->rhs && n->rhs->is_const) {
            int64_t disp_bytes = (int64_t)n->rhs->cval * t->size;
            if (disp_bytes >= INT32_MIN && disp_bytes <= INT32_MAX) {
                *out = (MemOp){false, n->lhs->sym->hw_reg, 0, 1, (int32_t)disp_bytes,
                               t->size, t->is_signed, n->lhs->sym, NULL};
                return true;
            }
        }
        return false;
    }

    if (n->kind == N_FIELD && n->lhs && n->lhs->kind == N_IDENT && !n->lhs->implicit_slice && n->lhs->sym) {
        Symbol *bs = n->lhs->sym;
        if (n->lhs->type->kind == TY_PTR && cg->release && !bs->is_const_alias && bs->hw_reg >= 0) {
            *out = (MemOp){false, bs->hw_reg, 0, 1, n->field_offset, t->size, t->is_signed, bs, NULL};
            return true;
        }
        if (is_aggregate_type(n->lhs->type) && !bs->is_global && bs->kind != SYM_PARAM) {
            *out = (MemOp){false, RBP, 0, 1, slot_disp(bs->slot) + n->field_offset, t->size, t->is_signed, bs, NULL};
            return true;
        }
        return false;
    }

    if (n->kind == N_DEREF && cg->release && n->lhs && n->lhs->kind == N_IDENT &&
        !n->lhs->implicit_slice && n->lhs->sym && !n->lhs->sym->is_const_alias && n->lhs->sym->hw_reg >= 0) {
        *out = (MemOp){false, n->lhs->sym->hw_reg, 0, 1, 0, t->size, t->is_signed, n->lhs->sym, NULL};
        return true;
    }

    if (n->kind == N_IDENT && !n->implicit_slice && n->sym && !n->sym->is_global &&
        !n->sym->is_const_alias && n->sym->hw_reg < 0 && n->sym->xmm_reg < 0 &&
        (n->sym->kind == SYM_VAR || n->sym->kind == SYM_PARAM)) {
        // Stack slots always hold 64-bit normalized values!
        *out = (MemOp){false, RBP, 0, 1, slot_disp(n->sym->slot), 8, t->is_signed, n->sym, NULL};
        return true;
    }

    return false;
}

static bool mem_op_independent_of(MemOp m, Node *expr) {
    if (m.base_sym) {
        Symbol *orig = m.base_sym->alias_of ? m.base_sym->alias_of : m.base_sym;
        if (node_modifies_or_addrs_sym(expr, m.base_sym) || node_modifies_or_addrs_sym(expr, orig)) {
            return false;
        }
    }
    if (m.idx_sym) {
        Symbol *orig = m.idx_sym->alias_of ? m.idx_sym->alias_of : m.idx_sym;
        if (node_modifies_or_addrs_sym(expr, m.idx_sym) || node_modifies_or_addrs_sym(expr, orig)) {
            return false;
        }
    }
    return true;
}

static void emit_mem_load(int dst, MemOp m) {
    if (m.is_sib) x_load_sib_disp_sized(dst, m.base, m.index, m.scale, m.disp, m.size, m.is_signed);
    else          x_load_sized(dst, m.base, m.disp, m.size, m.is_signed);
}

static void emit_mem_store(MemOp m, int src) {
    if (m.is_sib) x_store_sib_disp_sized(m.base, m.index, m.scale, m.disp, src, m.size);
    else          x_store_sized(m.base, m.disp, src, m.size);
}

static void emit_mem_store_imm(MemOp m, int32_t imm) {
    if (m.is_sib) x_store_sib_disp_imm_sized(m.base, m.index, m.scale, m.disp, imm, m.size);
    else          x_store_imm_sized(m.base, m.disp, imm, m.size);
}

static void emit_zero_slot_addr(int addr_slot, uint64_t size) {
    if (size == 0) return;
    if (size <= 64 && (size % 8) == 0) {
        x_load(RCX, RBP, slot_disp(addr_slot));
        x_mov_ri(RAX, 0);
        for (uint64_t off = 0; off < size; off += 8) {
            x_store(RCX, (int32_t)off, RAX);
        }
        return;
    }
    x_push(RDI);
    x_load(RDI, RBP, slot_disp(addr_slot));
    x_mov_ri(RAX, 0);
    if (size >= 16) {
        x_mov_ri(RCX, size / 8);
        x_rep_stosq();
        if (size % 8) {
            x_mov_ri(RCX, size % 8);
            x_rep_stosb();
        }
    } else {
        x_mov_ri(RCX, size);
        x_rep_stosb();
    }
    x_pop(RDI);
}

static void emit_copy_mem_from_rax(int dst_addr_slot, uint64_t size) {
    if (size == 0) return;
    if (size <= 32 && (size % 8) == 0) {
        x_load(RCX, RBP, slot_disp(dst_addr_slot));
        for (uint64_t off = 0; off < size; off += 8) {
            x_load(RDX, RAX, (int32_t)off);
            x_store(RCX, (int32_t)off, RDX);
        }
        return;
    }
    x_push(RSI);
    x_push(RDI);
    x_mov_rr(1, RSI, RAX);
    x_load(RDI, RBP, slot_disp(dst_addr_slot));
    if (size >= 16) {
        x_mov_ri(RCX, size / 8);
        x_rep_movsq();
        if (size % 8) {
            x_mov_ri(RCX, size % 8);
            x_rep_movsb();
        }
    } else {
        x_mov_ri(RCX, size);
        x_rep_movsb();
    }
    x_pop(RDI);
    x_pop(RSI);
}

// Writes `rhs` (an N_STRUCT_LIT, N_ARRAY_LIT, or arbitrary expression of type `t`)
// into the memory address stored at stack temporary `addr_slot`.
static void gen_init_at_addr(CG *cg, int addr_slot, Node *rhs, Type *t) {
    if (rhs->kind == N_STRUCT_LIT) {
        emit_zero_slot_addr(addr_slot, (uint64_t)t->size);
        for (int i = 0; i < rhs->list.len; i++) {
            Node *fi = rhs->list.items[i];
            x_load(RAX, RBP, slot_disp(addr_slot));
            if (fi->field_offset != 0) {
                x_alu_ri(ALU_ADD, 1, RAX, fi->field_offset);
            }
            int f_slot = push_temp(cg);
            gen_init_at_addr(cg, f_slot, fi->rhs, fi->type);
            cg->temp_depth--;
        }
        return;
    }
    if (rhs->kind == N_ARRAY_LIT) {
        emit_zero_slot_addr(addr_slot, (uint64_t)t->size);
        Type *elem_t = t->elem;
        for (int i = 0; i < rhs->list.len; i++) {
            x_load(RAX, RBP, slot_disp(addr_slot));
            int32_t off = i * elem_t->size;
            if (off != 0) x_alu_ri(ALU_ADD, 1, RAX, off);
            int e_slot = push_temp(cg);
            gen_init_at_addr(cg, e_slot, rhs->list.items[i], elem_t);
            cg->temp_depth--;
        }
        return;
    }
    if (rhs->kind == N_ENUM_LIT) {
        emit_zero_slot_addr(addr_slot, (uint64_t)t->size);
        x_load(RCX, RBP, slot_disp(addr_slot));
        x_mov_ri(RAX, (uint64_t)(int64_t)rhs->cval);
        x_store_sized(RCX, 0, RAX, 4);
        if (rhs->lhs) {
            x_load(RAX, RBP, slot_disp(addr_slot));
            if (t->payload_offset != 0) {
                x_alu_ri(ALU_ADD, 1, RAX, t->payload_offset);
            }
            int p_slot = push_temp(cg);
            gen_init_at_addr(cg, p_slot, rhs->lhs, rhs->lhs->type);
            cg->temp_depth--;
        }
        return;
    }
    if (t->kind == TY_ARRAY || is_aggregate_type(t)) {
        gen_expr(cg, rhs); // RAX = src address
        emit_copy_mem_from_rax(addr_slot, (uint64_t)t->size);
        return;
    }
    if (t == &ty_str || t->kind == TY_SLICE) {
        gen_collection_ptr_len(cg, rhs); // RAX = ptr, RDX = len
        x_load(RCX, RBP, slot_disp(addr_slot));
        x_store(RCX, 0, RAX);
        x_store(RCX, 8, RDX);
        return;
    }
    gen_expr(cg, rhs);
    x_load(RCX, RBP, slot_disp(addr_slot));
    x_store_sized(RCX, 0, RAX, t->size);
}

static void gen_expr(CG *cg, Node *n);
static void gen_cond_jump(CG *cg, Node *cond, int target, bool jump_if_true);
static bool try_gen_u8_pred_lut_val(CG *cg, Node *n);
static bool try_gen_u8_pred_lut_jump(CG *cg, Node *n, int target, bool jump_if_true);

static void gen_print_val(CG *cg, Node *arg, bool with_nl) {
    gen_expr(cg, arg);
    if (arg->type == &ty_str) {
        x_mov_rr(1, RCX, RAX); // RDX already holds length
        x_call(with_nl ? cg->rt_print_str : cg->rt_write);
    } else if (arg->type == &ty_bool) {
        x_mov_rr(1, RCX, RAX);
        x_call(with_nl ? cg->rt_print_bool : cg->rt_print_bool_raw);
    } else if (arg->type->kind == TY_FLOAT) {
        gpr_to_xmm_f64(0, RAX, arg->type);
        x_movq_gpr_xmm(RCX, 0);
        x_call(with_nl ? cg->rt_print_f64 : cg->rt_print_f64_raw);
    } else if (arg->type->kind == TY_PTR || !arg->type->is_signed) {
        x_mov_rr(1, RCX, RAX);
        x_call(with_nl ? cg->rt_print_u64 : cg->rt_print_u64_raw);
    } else {
        x_mov_rr(1, RCX, RAX);
        x_call(with_nl ? cg->rt_print_i64 : cg->rt_print_i64_raw);
    }
}

// Evaluates (when `emit`) or checks if a simple shift/mask/power-of-two/release-mul
// binary expression can execute directly into `reg` without clobbering `RAX` or live scratch regs.
static bool eval_simple_shift_mask_impl(CG *cg, Node *n, int reg, bool emit) {
    if (!n || n->kind != N_BINARY || !n->type || n->type->kind != TY_INT) return false;
    if (!n->lhs || n->lhs->type != n->type || !is_simple_expr(n->lhs)) return false;

    if ((n->op == T_SHL || n->op == T_SHR) && n->rhs->is_const) {
        int bits = n->type->size * 8;
        if (n->rhs->cval >= 0 && n->rhs->cval < bits) {
            if (emit) {
                gen_simple_into_reg(n->lhs, reg);
                if (n->rhs->cval > 0) {
                    int ext = (n->op == T_SHL) ? 4 : (n->type->is_signed ? 7 : 5);
                    x_shift_imm(ext, 1, reg, (uint8_t)n->rhs->cval);
                }
                normalize_reg(reg, n->type);
            }
            return true;
        }
        return false;
    }

    int32_t imm32 = 0;
    if (!fits_imm32(n->rhs, &imm32)) return false;

    if (n->op == T_AMP) {
        if (emit) {
            gen_simple_into_reg(n->lhs, reg);
            x_alu_ri(ALU_AND, 1, reg, imm32);
            if (!(imm32 >= 0 && (n->type->size >= 4 ||
                                 (n->type->size == 2 && imm32 <= 0x7FFF) ||
                                 (n->type->size == 1 && imm32 <= 0x7F)))) {
                normalize_reg(reg, n->type);
            }
        }
        return true;
    }

    if ((n->op == T_SLASH || n->op == T_PERCENT) && imm32 > 0 && (imm32 & (imm32 - 1)) == 0 &&
        (!n->type->is_signed || is_nonneg_expr(n->lhs))) {
        if (emit) {
            if (imm32 == 1) {
                if (n->op == T_SLASH) gen_simple_into_reg(n->lhs, reg);
                else                  x_mov_ri(reg, 0);
                return true;
            }
            int k = 0;
            while ((1 << k) < imm32) k++;
            gen_simple_into_reg(n->lhs, reg);
            if (n->op == T_SLASH) x_shift_imm(5, 1, reg, (uint8_t)k);
            else                  x_alu_ri(ALU_AND, 1, reg, imm32 - 1);
            if (n->type->size < 8 && !(n->type->size == 4 || imm32 <= 128)) {
                normalize_reg(reg, n->type);
            }
        }
        return true;
    }

    if (n->op == T_STARW || (n->op == T_STAR && cg->release)) {
        if (emit) {
            if (imm32 == 0) {
                x_mov_ri(reg, 0);
                return true;
            }
            gen_simple_into_reg(n->lhs, reg);
            if (imm32 > 0 && (imm32 & (imm32 - 1)) == 0) {
                int k = 0;
                while ((1 << k) < imm32) k++;
                if (k > 0) x_shift_imm(4, 1, reg, (uint8_t)k);
            } else {
                x_imul_rri(1, reg, reg, imm32);
            }
            normalize_reg(reg, n->type);
        }
        return true;
    }

    return false;
}

static bool can_eval_simple_shift_mask(CG *cg, Node *n) {
    return eval_simple_shift_mask_impl(cg, n, 0, false);
}

static bool try_eval_simple_shift_mask_into(CG *cg, Node *n, int reg) {
    return eval_simple_shift_mask_impl(cg, n, reg, true);
}

// Reassociates a `--release` 64-bit integer left-linear +/- chain anchored at a
// register-allocated variable (`base +- t1 +- t2 ...`) so independent RHS terms
// combine first into `RAX` before a single loop-carried addition with `base`.
static bool try_gen_additive_spine(CG *cg, Node *n, Symbol *accum_target) {
    if (!cg->release || !n || n->kind != N_BINARY || !n->type ||
        n->type->kind != TY_INT || n->type->size != 8) {
        return false;
    }

    Node *terms[8];
    TokKind ops[8];
    int count = 0;
    Node *cur = n;
    while (count < 8 && cur && cur->kind == N_BINARY &&
           (cur->op == T_PLUS || cur->op == T_PLUSW || cur->op == T_MINUS || cur->op == T_MINUSW) &&
           cur->lhs && cur->lhs->type && cur->lhs->type->kind == TY_INT && cur->lhs->type->size == 8 &&
           cur->rhs && cur->rhs->type && cur->rhs->type->kind == TY_INT && cur->rhs->type->size == 8) {
        terms[count] = cur->rhs;
        ops[count] = cur->op;
        count++;
        cur = cur->lhs;
    }

    if (count < 2 || !cur || cur->kind != N_IDENT || cur->implicit_slice ||
        !cur->sym || cur->sym->is_const_alias || cur->sym->hw_reg < 0) {
        return false;
    }

    Symbol *base_sym = cur->sym;
    Symbol *orig_sym = base_sym->alias_of ? base_sym->alias_of : base_sym;
    for (int i = count - 1; i >= 0; i--) {
        Node *term = terms[i];
        if (!is_call_free_expr(term, true) ||
            node_modifies_or_addrs_sym(term, base_sym) ||
            node_modifies_or_addrs_sym(term, orig_sym) ||
            node_reads_sym(term, base_sym) ||
            node_reads_sym(term, orig_sym)) {
            return false;
        }
        if (accum_target && accum_target != base_sym && accum_target->hw_reg == base_sym->hw_reg &&
            (node_reads_sym(term, accum_target) || node_modifies_or_addrs_sym(term, accum_target))) {
            return false;
        }
    }

    Node *t0 = terms[count - 1];
    gen_expr(cg, t0);
    if (ops[count - 1] == T_MINUS || ops[count - 1] == T_MINUSW) {
        x_f7(3, 1, RAX); // neg rax
    }

    for (int idx = count - 2; idx >= 0; idx--) {
        Node *term = terms[idx];
        int alu = (ops[idx] == T_PLUS || ops[idx] == T_PLUSW) ? ALU_ADD : ALU_SUB;
        int32_t imm32 = 0;
        if (fits_imm32(term, &imm32)) {
            x_alu_ri(alu, 1, RAX, imm32);
        } else if (is_simple_expr(term)) {
            gen_simple_into_reg(term, RCX);
            x_alu_rr(alu, 1, RAX, RCX);
        } else if (try_eval_simple_shift_mask_into(cg, term, RCX)) {
            x_alu_rr(alu, 1, RAX, RCX);
        } else if (cg->scratch_depth < 4) {
            int sreg = R8 + cg->scratch_depth++;
            x_mov_rr(1, sreg, RAX);
            gen_expr(cg, term);
            x_mov_rr(1, RCX, RAX);
            x_mov_rr(1, RAX, sreg);
            cg->scratch_depth--;
            x_alu_rr(alu, 1, RAX, RCX);
        } else {
            int slot = push_temp(cg);
            gen_expr(cg, term);
            x_mov_rr(1, RCX, RAX);
            pop_temp(cg, slot, RAX);
            x_alu_rr(alu, 1, RAX, RCX);
        }
    }

    if (accum_target && (accum_target == base_sym || accum_target == orig_sym ||
                         accum_target->hw_reg == base_sym->hw_reg)) {
        x_alu_rr(ALU_ADD, 1, accum_target->hw_reg, RAX);
    } else if (accum_target && accum_target->hw_reg >= 0) {
        x_alu_rr(ALU_ADD, 1, RAX, base_sym->hw_reg);
        x_mov_rr(1, accum_target->hw_reg, RAX);
    } else {
        x_alu_rr(ALU_ADD, 1, RAX, base_sym->hw_reg);
        if (accum_target) store_var(accum_target, RAX);
    }
    return true;
}

static void gen_expr(CG *cg, Node *n) {
    if (n->is_const && n->type->kind == TY_FLOAT) {
        x_mov_ri(RAX, fval_bits(n->fval, n->type));
        return;
    }
    if (n->is_const && (n->type->kind == TY_INT || n->type->kind == TY_ENUM || n->type == &ty_bool)) {
        x_mov_ri(RAX, norm_const_i64(n->cval, n->type));
        return;
    }

    switch (n->kind) {
    case N_INT:
    case N_BOOL:
    case N_NULL:
        x_mov_ri(RAX, (uint64_t)(int64_t)n->cval);
        return;

    case N_FLOAT:
        x_mov_ri(RAX, fval_bits(n->fval, n->type));
        return;

    case N_ADDR:
        gen_lvalue_addr(cg, n->lhs);
        return;

    case N_DEREF: {
        MemOp mop;
        if (match_fast_mem_op(cg, n, &mop)) {
            emit_mem_load(RAX, mop);
            return;
        }
        Type *elem_t = n->type;
        gen_lvalue_addr(cg, n);
        if (elem_t->kind == TY_ARRAY) {
            if (n->implicit_slice) x_mov_ri(RDX, (uint64_t)elem_t->array_len);
            return;
        }
        if (is_aggregate_type(elem_t)) {
            // Address of struct/tagged-enum is already in RAX.
            return;
        }
        if (elem_t == &ty_str || elem_t->kind == TY_SLICE) {
            x_load(RDX, RAX, 8);
            x_load(RAX, RAX, 0);
            return;
        }
        x_load_sized(RAX, RAX, 0, elem_t->size, elem_t->is_signed);
        return;
    }

    case N_STRUCT_LIT:
    case N_ENUM_LIT: {
        x_lea(RAX, RBP, slot_disp(n->slot_start));
        int s_addr = push_temp(cg);
        gen_init_at_addr(cg, s_addr, n, n->type);
        pop_temp(cg, s_addr, RAX);
        return;
    }

    case N_FIELD: {
        MemOp mop;
        if (match_fast_mem_op(cg, n, &mop)) {
            emit_mem_load(RAX, mop);
            return;
        }
        // Zero-copy aggregate element getter inlining: `vec.get(i).field`
        // Avoids calling `Vec.get` and copying the entire struct to read one scalar field.
        if (n->lhs && n->lhs->kind == N_CALL && n->lhs->sym && !n->lhs->sym->is_extern &&
            n->lhs->sym->decl && n->lhs->sym->decl->body && n->lhs->sym->decl->body->kind == N_BLOCK &&
            n->lhs->list.len == 2 && is_aggregate_type(n->lhs->type) &&
            !is_aggregate_type(n->type) && n->type->kind != TY_ARRAY &&
            n->type->kind != TY_SLICE && n->type != &ty_str) {
            Node *call = n->lhs;
            Node *callee = call->sym->decl;
            Node *cbody = callee->body;
            Symbol *p_self = callee->list.items[0]->sym;
            Symbol *p_idx  = callee->list.items[1]->sym;
            if (p_self && p_idx && p_idx->type && p_idx->type->kind == TY_INT &&
                (is_aggregate_type(p_self->type) || p_self->type->kind == TY_PTR) &&
                cbody->list.len >= 1 && cbody->list.len <= 2) {
                Node *ret = cbody->list.items[cbody->list.len - 1];
                bool ok = (ret && ret->kind == N_RETURN && ret->lhs &&
                           ret->lhs->kind == N_INDEX &&
                           ret->lhs->lhs && ret->lhs->lhs->kind == N_FIELD &&
                           ret->lhs->lhs->lhs && ret->lhs->lhs->lhs->kind == N_IDENT &&
                           ret->lhs->lhs->lhs->sym == p_self &&
                           ret->lhs->lhs->type && ret->lhs->lhs->type->kind == TY_PTR &&
                           ret->lhs->rhs && ret->lhs->rhs->kind == N_IDENT && ret->lhs->rhs->sym == p_idx);
                // Optional leading `assert(idx >= 0 && idx < self.len_field, msg)` check.
                int32_t len_off = -1;
                Node *assert_stmt = (cbody->list.len == 2) ? cbody->list.items[0] : NULL;
                if (ok && assert_stmt) {
                    ok = false;
                    if (assert_stmt->kind == N_EXPR_STMT && assert_stmt->lhs &&
                        assert_stmt->lhs->kind == N_CALL && assert_stmt->lhs->sym &&
                        strcmp(assert_stmt->lhs->sym->name, "assert") == 0 &&
                        assert_stmt->lhs->list.len == 2) {
                        Node *ac = assert_stmt->lhs->list.items[0];
                        if (ac && ac->kind == N_BINARY && ac->op == T_ANDAND &&
                            ac->lhs && ac->lhs->kind == N_BINARY && ac->lhs->op == T_GE &&
                            ac->lhs->lhs && ac->lhs->lhs->kind == N_IDENT && ac->lhs->lhs->sym == p_idx &&
                            ac->lhs->rhs && ac->lhs->rhs->is_const && ac->lhs->rhs->cval == 0 &&
                            ac->rhs && ac->rhs->kind == N_BINARY && ac->rhs->op == T_LT &&
                            ac->rhs->lhs && ac->rhs->lhs->kind == N_IDENT && ac->rhs->lhs->sym == p_idx &&
                            ac->rhs->rhs && ac->rhs->rhs->kind == N_FIELD &&
                            ac->rhs->rhs->lhs && ac->rhs->rhs->lhs->kind == N_IDENT &&
                            ac->rhs->rhs->lhs->sym == p_self &&
                            ac->rhs->rhs->type && ac->rhs->rhs->type->kind == TY_INT &&
                            ac->rhs->rhs->type->size == 8) {
                            len_off = ac->rhs->rhs->field_offset;
                            ok = true;
                        }
                    }
                }
                if (ok) {
                    int32_t data_off = ret->lhs->lhs->field_offset;
                    int elem_sz = n->lhs->type->size;
                    int self_reg = -1;
                    int self_slot = 0;
                    Node *arg0 = call->list.items[0];
                    // Note: `v: Vec[T]` method receiver on `*Vec[T]` auto-derefs via N_DEREF.
                    Node *ptr_arg0 = (arg0->kind == N_DEREF && arg0->lhs && arg0->lhs->type->kind == TY_PTR) ? arg0->lhs : arg0;
                    if (ptr_arg0->kind == N_IDENT && !ptr_arg0->implicit_slice && ptr_arg0->sym &&
                        !ptr_arg0->sym->is_const_alias && ptr_arg0->sym->hw_reg >= 0 &&
                        ptr_arg0->type->kind == TY_PTR) {
                        self_reg = ptr_arg0->sym->hw_reg;
                    } else if (is_call_free_expr(call->list.items[1], cg->release) && cg->scratch_depth < 4) {
                        gen_expr(cg, ptr_arg0);
                        self_reg = R8 + cg->scratch_depth++;
                        x_mov_rr(1, self_reg, RAX);
                    } else {
                        gen_expr(cg, ptr_arg0);
                        self_slot = push_temp(cg);
                    }
                    int idx_reg = RAX;
                    if (call->list.items[1]->kind == N_IDENT && !call->list.items[1]->implicit_slice &&
                        call->list.items[1]->sym && !call->list.items[1]->sym->is_const_alias &&
                        call->list.items[1]->sym->hw_reg >= 0) {
                        idx_reg = call->list.items[1]->sym->hw_reg;
                    } else {
                        gen_expr(cg, call->list.items[1]);
                    }
                    if (self_slot > 0) {
                        pop_temp(cg, self_slot, RDX);
                        self_reg = RDX;
                    }
                    if (len_off >= 0) {
                        x_alu_rm(ALU_CMP, 1, idx_reg, self_reg, len_off);
                        emit_trap_if(cg, CC_AE, n->pos, "Vec.get: index out of bounds");
                    }
                    x_load(RCX, self_reg, data_off); // RCX = v.data
                    if (self_slot == 0 && self_reg >= R8 && self_reg <= R11) cg->scratch_depth--;
                    if (elem_sz == 1 || elem_sz == 2 || elem_sz == 4 || elem_sz == 8) {
                        x_load_sib_disp_sized(RAX, RCX, idx_reg, elem_sz, n->field_offset, n->type->size, n->type->is_signed);
                    } else {
                        if (idx_reg != RAX) x_mov_rr(1, RAX, idx_reg);
                        scale_reg_by_size(RAX, elem_sz, RDX);
                        x_load_sib_disp_sized(RAX, RCX, RAX, 1, n->field_offset, n->type->size, n->type->is_signed);
                    }
                    return;
                }
            }
        }
        Type *ft = n->type;
        gen_lvalue_addr(cg, n);
        if (ft->kind == TY_ARRAY) {
            if (n->implicit_slice) x_mov_ri(RDX, (uint64_t)ft->array_len);
            return;
        }
        if (is_aggregate_type(ft)) {
            return;
        }
        if (ft == &ty_str || ft->kind == TY_SLICE) {
            x_load(RDX, RAX, 8);
            x_load(RAX, RAX, 0);
            return;
        }
        x_load_sized(RAX, RAX, 0, ft->size, ft->is_signed);
        return;
    }

    case N_STR: {
        uint32_t off = add_string(cg, n->str, n->str_len);
        x_lea_rip(RAX, SEC_RDATA, off);
        x_mov_ri(RDX, (uint64_t)n->str_len);
        return;
    }

    case N_IDENT:
        load_var(n->sym, RAX);
        if (n->implicit_slice) {
            x_mov_ri(RDX, (uint64_t)n->type->array_len);
        }
        return;

    case N_INDEX: {
        Type *elem_t = n->type;
        if (elem_t->kind != TY_ARRAY && !is_aggregate_type(elem_t) &&
            elem_t != &ty_str && elem_t->kind != TY_SLICE &&
            (elem_t->size == 1 || elem_t->size == 2 || elem_t->size == 4 || elem_t->size == 8) &&
            n->lhs->kind == N_IDENT && !n->lhs->implicit_slice && n->lhs->sym->hw_reg >= 0) {
            Type *bt = n->lhs->type;
            Symbol *s = n->lhs->sym;
            int idx_reg = -1;
            int64_t disp_elems = 0;
            bool in_b = is_range_loop_in_bounds(cg, n->lhs, n->rhs);
            if (((bt->kind == TY_PTR && cg->release) ||
                 ((bt->kind == TY_SLICE || bt == &ty_str) && (cg->release || in_b))) &&
                match_reg_plus_const(cg, n->rhs, &idx_reg, &disp_elems, NULL)) {
                int64_t disp_bytes = disp_elems * elem_t->size;
                if (disp_bytes >= INT32_MIN && disp_bytes <= INT32_MAX) {
                    x_load_sib_disp_sized(RAX, s->hw_reg, idx_reg, elem_t->size, (int32_t)disp_bytes, elem_t->size, elem_t->is_signed);
                    return;
                }
            }
            if ((bt->kind == TY_SLICE || bt == &ty_str) &&
                (is_simple_expr(n->rhs) || (!s->is_global && !node_modifies_or_addrs_sym(n->rhs, s)))) {
                if (is_simple_expr(n->rhs)) gen_simple_into_reg(n->rhs, RAX);
                else                        gen_expr(cg, n->rhs);
                if (!cg->release && !in_b) {
                    x_load(RDX, RBP, slot_disp(s->slot) + 8);
                    x_alu_rr(ALU_CMP, 1, RAX, RDX);
                    emit_trap_if(cg, CC_AE, n->rhs->pos, "index out of bounds");
                }
                x_load_sib_sized(RAX, s->hw_reg, RAX, elem_t->size, elem_t->size, elem_t->is_signed);
                return;
            }
        }
        gen_index_addr(cg, n);
        if (elem_t->kind == TY_ARRAY) {
            if (n->implicit_slice) x_mov_ri(RDX, (uint64_t)elem_t->array_len);
            return;
        }
        if (is_aggregate_type(elem_t)) {
            return;
        }
        if (elem_t == &ty_str || elem_t->kind == TY_SLICE) {
            x_load(RDX, RAX, 8);
            x_load(RAX, RAX, 0);
            return;
        }
        x_load_sized(RAX, RAX, 0, elem_t->size, elem_t->is_signed);
        return;
    }

    case N_SLICE: {
        Type *bt = n->lhs->type;
        Type *elem_t = (bt == &ty_str) ? &ty_u8 : n->type->elem;
        if (bt->kind == TY_PTR) {
            gen_expr(cg, n->lhs);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer dereference");
            }
            int s_ptr = push_temp(cg);
            if (n->lo) gen_expr(cg, n->lo);
            else       x_mov_ri(RAX, 0);
            int s_lo = push_temp(cg);
            gen_expr(cg, n->hi);
            x_mov_rr(1, R8, RAX);    // R8 = hi
            pop_temp(cg, s_lo, RCX); // RCX = lo
            pop_temp(cg, s_ptr, R9); // R9 = ptr
            if (n->lo && n->lo->type->is_signed) {
                x_test_rr(1, RCX, RCX);
                emit_trap_if(cg, CC_S, n->lo->pos, "slice lower bound < 0");
            }
            if (n->hi->type->is_signed) {
                x_test_rr(1, R8, R8);
                emit_trap_if(cg, CC_S, n->hi->pos, "slice upper bound < 0");
            }
            x_alu_rr(ALU_CMP, 1, RCX, R8);
            emit_trap_if(cg, CC_A, n->pos, "slice lower bound > upper bound");
            x_mov_rr(1, RDX, R8);
            x_alu_rr(ALU_SUB, 1, RDX, RCX);
            x_mov_rr(1, RAX, RCX);
            scale_reg_by_size(RAX, elem_t->size, RCX);
            x_alu_rr(ALU_ADD, 1, RAX, R9);
            return;
        }
        gen_collection_ptr_len(cg, n->lhs);
        int s_ptr = push_temp(cg);
        x_mov_rr(1, RAX, RDX);
        int s_len = push_temp(cg);

        if (n->lo) {
            gen_expr(cg, n->lo);
        } else {
            x_mov_ri(RAX, 0);
        }
        int s_lo = push_temp(cg);

        if (n->hi) {
            gen_expr(cg, n->hi);
        } else {
            x_load(RAX, RBP, slot_disp(s_len));
        }
        x_mov_rr(1, R8, RAX);      // R8 = hi
        pop_temp(cg, s_lo, RCX);   // RCX = lo
        pop_temp(cg, s_len, RDX);  // RDX = len
        pop_temp(cg, s_ptr, R9);   // R9 = base_ptr

        // Bounds check: 0 <= lo <= hi <= len.
        if (n->lo && n->lo->type->is_signed) {
            x_test_rr(1, RCX, RCX);
            emit_trap_if(cg, CC_S, n->lo->pos, "slice lower bound < 0");
        }
        if (n->hi && n->hi->type->is_signed) {
            x_test_rr(1, R8, R8);
            emit_trap_if(cg, CC_S, n->hi->pos, "slice upper bound < 0");
        }
        x_alu_rr(ALU_CMP, 1, RCX, R8);
        emit_trap_if(cg, CC_A, n->pos, "slice lower bound > upper bound");
        x_alu_rr(ALU_CMP, 1, R8, RDX);
        emit_trap_if(cg, CC_A, n->pos, "slice upper bound > length");

        // New length = hi - lo (in RDX); new ptr = base_ptr + lo * elem_size (in RAX).
        x_mov_rr(1, RDX, R8);
        x_alu_rr(ALU_SUB, 1, RDX, RCX);
        x_mov_rr(1, RAX, RCX);
        scale_reg_by_size(RAX, elem_t->size, RCX);
        x_alu_rr(ALU_ADD, 1, RAX, R9);
        return;
    }

    case N_UNARY:
        gen_expr(cg, n->lhs);
        if (n->op == T_BANG) {
            x_alu_ri(ALU_XOR, 0, RAX, 1);
        } else if (n->op == T_TILDE) {
            x_f7(2, 1, RAX); // not rax
            normalize_rax(n->type);
        } else if (n->op == T_MINUS) {
            if (n->type->kind == TY_FLOAT) {
                // Flip the IEEE-754 sign bit (bit 31 for f32, bit 63 for f64).
                uint64_t sign_mask = (n->type == &ty_f32) ? (1ULL << 31) : (1ULL << 63);
                x_mov_ri(RCX, sign_mask);
                x_alu_rr(ALU_XOR, 1, RAX, RCX);
                return;
            }
            if (!cg->release) {
                if (n->type->size == 8) {
                    x_f7(3, 1, RAX); // neg rax
                    emit_trap_if(cg, CC_O, n->pos, "integer negation overflow");
                } else {
                    x_f7(3, 1, RAX);
                    check_and_normalize_sub64(cg, n->type, true, n->pos, "integer negation overflow");
                }
            } else {
                x_f7(3, 1, RAX);
                normalize_rax(n->type);
            }
        }
        return;

    case N_CONV: {
        Type *src = n->lhs->type;
        Type *dst = n->type;
        if (dst == &ty_str) {
            gen_collection_ptr_len(cg, n->lhs);
            return;
        }
        gen_expr(cg, n->lhs);
        if (src == dst || src->kind == TY_PTR || dst->kind == TY_PTR) return;
        if (src->kind == TY_FLOAT && dst->kind == TY_FLOAT) {
            // f32 <-> f64
            gpr_to_xmm_f64(0, RAX, src);
            xmm_f64_to_gpr(RAX, 0, dst);
            return;
        }
        if (src->kind == TY_INT && dst->kind == TY_FLOAT) {
            // integer -> f32/f64
            x_cvtsi2sd(0, RAX);
            xmm_f64_to_gpr(RAX, 0, dst);
            return;
        }
        if (src->kind == TY_FLOAT && dst->kind == TY_INT) {
            // f32/f64 -> integer (truncating toward zero)
            gpr_to_xmm_f64(0, RAX, src);
            x_cvttsd2si(RAX, 0);
            if (dst->size < 8) {
                check_and_normalize_sub64(cg, dst, true, n->pos, "float to integer conversion out of range");
            }
            return;
        }
        if (dst->size == 8) {
            if (!cg->release && src->is_signed && !dst->is_signed) {
                // signed -> u64/usize: negative values are out of range
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_S, n->pos, "negative value converted to unsigned type");
            } else if (!cg->release && !src->is_signed && dst->is_signed && src->size == 8) {
                // u64 -> i64: values > INT64_MAX have sign bit set
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_S, n->pos, "value out of range for signed 64-bit conversion");
            }
            return;
        }
        check_and_normalize_sub64(cg, dst, src->is_signed, n->pos, "integer conversion out of range");
        return;
    }

    case N_BINARY: {
        if (n->op == T_ANDAND || n->op == T_OROR) {
            if (try_gen_u8_pred_lut_val(cg, n)) return;
            int l_true = x_label(), l_end = x_label();
            gen_cond_jump(cg, n, l_true, true);
            x_mov_ri(RAX, 0);
            x_jmp(l_end);
            x_bind(l_true);
            x_mov_ri(RAX, 1);
            x_bind(l_end);
            return;
        }

        // String equality (`s1 == s2`, `s1 != s2`).
        if (n->lhs->type == &ty_str) {
            Node *dyn = NULL, *lit = NULL;
            if (n->rhs->kind == N_STR && n->rhs->str_len <= 8)      { dyn = n->lhs; lit = n->rhs; }
            else if (n->lhs->kind == N_STR && n->lhs->str_len <= 8) { dyn = n->rhs; lit = n->lhs; }
            if (dyn && lit) {
                gen_expr(cg, dyn); // RAX = ptr, RDX = len
                x_mov_rr(1, R10, RAX);
                x_mov_rr(1, R11, RDX);
                int l_eq = x_label(), l_done = x_label();
                emit_str_lit_cmp_jump(R10, R11, lit->str, lit->str_len, l_eq, true, false);
                x_mov_ri(RAX, n->op == T_NE ? 1 : 0);
                x_jmp(l_done);
                x_bind(l_eq);
                x_mov_ri(RAX, n->op == T_NE ? 0 : 1);
                x_bind(l_done);
                return;
            }
            gen_expr(cg, n->lhs); // RAX = ptr1, RDX = len1
            int s_ptr1 = push_temp(cg);
            x_mov_rr(1, RAX, RDX);
            int s_len1 = push_temp(cg);
            gen_expr(cg, n->rhs); // RAX = ptr2, RDX = len2
            x_mov_rr(1, R8, RAX);
            x_mov_rr(1, R9, RDX);
            pop_temp(cg, s_len1, RDX);
            pop_temp(cg, s_ptr1, RCX);
            x_call(cg->rt_str_eq);
            if (n->op == T_NE) {
                x_alu_ri(ALU_XOR, 0, RAX, 1);
            }
            return;
        }

        // Fast XMM register-tree evaluation for floating-point arithmetic & comparisons.
        if (n->lhs->type->kind == TY_FLOAT) {
            if ((n->op == T_PLUS || n->op == T_MINUS || n->op == T_STAR || n->op == T_SLASH) &&
                can_eval_xmm(cg, n, 0)) {
                gen_float_xmm(cg, n, 0);
                xmm_f64_to_gpr(RAX, 0, n->type);
                return;
            }
            if ((n->op == T_EQ || n->op == T_NE || n->op == T_LT ||
                 n->op == T_LE || n->op == T_GT || n->op == T_GE) &&
                can_eval_xmm(cg, n->lhs, 0) && can_eval_xmm(cg, n->rhs, 1)) {
                gen_float_xmm(cg, n->lhs, 0);
                gen_float_xmm(cg, n->rhs, 1);
                emit_xmm_cmp_rax(n->op);
                return;
            }
        }
        if (cg->release && try_gen_additive_spine(cg, n, NULL)) return;

        // Fast immediate specialization for shifts by a compile-time constant.
        if ((n->op == T_SHL || n->op == T_SHR) && n->rhs->is_const && n->lhs->type->kind == TY_INT) {
            int bits = n->lhs->type->size * 8;
            if (n->rhs->cval >= 0 && n->rhs->cval < bits) {
                gen_expr(cg, n->lhs);
                if (n->rhs->cval > 0) {
                    int ext = (n->op == T_SHL) ? 4 : (n->lhs->type->is_signed ? 7 : 5);
                    x_shift_imm(ext, 1, RAX, (uint8_t)n->rhs->cval);
                }
                normalize_rax(n->lhs->type);
                return;
            }
        }

        // Fast immediate specialization for 32-bit signed constant RHS.
        int32_t imm32 = 0;
        if (n->lhs->type->kind != TY_FLOAT && fits_imm32(n->rhs, &imm32)) {
            Type *lt = n->lhs->type;
            if (n->op == T_EQ || n->op == T_NE || n->op == T_LT ||
                n->op == T_LE || n->op == T_GT || n->op == T_GE) {
                gen_expr(cg, n->lhs);
                x_alu_ri(ALU_CMP, 1, RAX, imm32);
                int cc = CC_E;
                bool s = lt->is_signed;
                switch (n->op) {
                case T_EQ: cc = CC_E; break;
                case T_NE: cc = CC_NE; break;
                case T_LT: cc = s ? CC_L  : CC_B;  break;
                case T_LE: cc = s ? CC_LE : CC_BE; break;
                case T_GT: cc = s ? CC_G  : CC_A;  break;
                case T_GE: cc = s ? CC_GE : CC_AE; break;
                default: break;
                }
                x_setcc(cc, RAX);
                x_movzx8(RAX, RAX);
                return;
            }
            if (lt->kind == TY_INT && (n->op == T_AMP || n->op == T_PIPE || n->op == T_CARET)) {
                gen_expr(cg, n->lhs);
                int alu = (n->op == T_AMP) ? ALU_AND : (n->op == T_PIPE) ? ALU_OR : ALU_XOR;
                x_alu_ri(alu, 1, RAX, imm32);
                if (!(n->op == T_AMP && imm32 >= 0 &&
                      (lt->size >= 4 || (lt->size == 2 && imm32 <= 0x7FFF) ||
                       (lt->size == 1 && imm32 <= 0x7F)))) {
                    normalize_rax(lt);
                }
                return;
            }
            if (lt->kind == TY_INT &&
                (n->op == T_PLUS || n->op == T_PLUSW || n->op == T_MINUS || n->op == T_MINUSW)) {
                bool is_wrap = (n->op == T_PLUSW || n->op == T_MINUSW);
                int alu = (n->op == T_PLUS || n->op == T_PLUSW) ? ALU_ADD : ALU_SUB;
                if (is_wrap || cg->release) {
                    gen_expr(cg, n->lhs);
                    x_alu_ri(alu, 1, RAX, imm32);
                    normalize_rax(lt);
                    return;
                }
                if (lt->size == 8) {
                    gen_expr(cg, n->lhs);
                    x_alu_ri(alu, 1, RAX, imm32);
                    emit_trap_if(cg, lt->is_signed ? CC_O : CC_B, n->pos,
                                 alu == ALU_ADD ? "integer addition overflow" : "integer subtraction overflow");
                    return;
                }
            }
            if (lt->kind == TY_INT && (n->op == T_STAR || n->op == T_STARW)) {
                if (n->op == T_STARW || cg->release) {
                    gen_expr(cg, n->lhs);
                    if (imm32 > 0 && (imm32 & (imm32 - 1)) == 0) {
                        int k = 0;
                        while ((1 << k) < imm32) k++;
                        if (k > 0) x_shift_imm(4, 1, RAX, (uint8_t)k);
                    } else {
                        x_imul_rri(1, RAX, RAX, imm32);
                    }
                    normalize_rax(lt);
                    return;
                }
                if (lt->size == 8 && lt->is_signed) {
                    gen_expr(cg, n->lhs);
                    x_imul_rri(1, RAX, RAX, imm32);
                    emit_trap_if(cg, CC_O, n->pos, "integer multiplication overflow");
                    return;
                }
            }
            if (lt->kind == TY_INT && (n->op == T_SLASH || n->op == T_PERCENT) && imm32 > 0) {
                gen_expr(cg, n->lhs);
                if (imm32 == 1) {
                    if (n->op == T_PERCENT) x_mov_ri(RAX, 0);
                    return;
                }
                if ((imm32 & (imm32 - 1)) == 0) {
                    int k = 0;
                    while ((1 << k) < imm32) k++;
                    bool is_nonneg = !lt->is_signed || is_nonneg_expr(n->lhs);
                    if (is_nonneg) {
                        if (n->op == T_SLASH) x_shift_imm(5, 1, RAX, (uint8_t)k);
                        else                  x_alu_ri(ALU_AND, 1, RAX, imm32 - 1);
                        if (lt->size < 8 && !(lt->size == 4 || imm32 <= 128)) {
                            normalize_rax(lt);
                        }
                    } else if (n->op == T_SLASH) {
                        x_mov_rr(1, RCX, RAX);
                        if (k == 1) {
                            x_shift_imm(5, 1, RCX, 63);
                        } else {
                            x_shift_imm(7, 1, RCX, 63);
                            x_alu_ri(ALU_AND, 1, RCX, imm32 - 1);
                        }
                        x_alu_rr(ALU_ADD, 1, RAX, RCX);
                        x_shift_imm(7, 1, RAX, (uint8_t)k);
                        normalize_rax(lt);
                    } else {
                        x_mov_rr(1, RCX, RAX);
                        if (k == 1) {
                            x_shift_imm(5, 1, RCX, 63);
                        } else {
                            x_shift_imm(7, 1, RCX, 63);
                            x_alu_ri(ALU_AND, 1, RCX, imm32 - 1);
                        }
                        x_alu_rr(ALU_ADD, 1, RCX, RAX);
                        x_alu_ri(ALU_AND, 1, RCX, -imm32);
                        x_alu_rr(ALU_SUB, 1, RAX, RCX);
                        normalize_rax(lt);
                    }
                    return;
                }
                // Positive non-power-of-two constant divisor (> 1): use Granlund-Montgomery
                // magic reciprocal multiplication instead of slow `idiv`/`div`.
                if (cg->scratch_depth < 2) {
                    uint64_t d = (uint64_t)(uint32_t)imm32;
                    typedef unsigned __int128 u128;
                    if (!lt->is_signed || is_nonneg_expr(n->lhs)) {
                        u128 two64 = (u128)1 << 64;
                        uint64_t nc = (uint64_t)(two64 - 1 - (two64 % d));
                        int p = 64;
                        u128 m = 0;
                        while (p < 127) {
                            u128 two_p = (u128)1 << p;
                            u128 rem = d - (two_p % d);
                            if (two_p > (u128)nc * rem) {
                                m = (two_p + rem) / d;
                                break;
                            }
                            p++;
                        }
                        if (n->op == T_PERCENT) x_mov_rr(1, R10, RAX); // save dividend
                        if (m < two64) {
                            x_mov_ri(RCX, (uint64_t)m);
                            x_f7(4, 1, RCX); // mul rcx -> RDX = high64
                            if (p > 64) x_shift_imm(5, 1, RDX, (uint8_t)(p - 64));
                            x_mov_rr(1, RAX, RDX);
                        } else {
                            x_mov_rr(1, R11, RAX); // save dividend for (n - t) >> 1 + t
                            x_mov_ri(RCX, (uint64_t)m);
                            x_f7(4, 1, RCX); // RDX = t = mulhu(n, m_lo)
                            x_alu_rr(ALU_SUB, 1, R11, RDX);
                            x_shift_imm(5, 1, R11, 1);
                            x_alu_rr(ALU_ADD, 1, R11, RDX);
                            if (p > 65) x_shift_imm(5, 1, R11, (uint8_t)(p - 65));
                            x_mov_rr(1, RAX, R11);
                        }
                        if (n->op == T_PERCENT) {
                            x_imul_rri(1, RCX, RAX, imm32);
                            x_mov_rr(1, RAX, R10);
                            x_alu_rr(ALU_SUB, 1, RAX, RCX);
                        }
                    } else {
                        u128 two63 = (u128)1 << 63;
                        uint64_t nc = (uint64_t)(two63 - 1 - (two63 % d));
                        int p = 64;
                        u128 m = 0;
                        while (p < 127) {
                            u128 two_p = (u128)1 << p;
                            u128 rem = d - (two_p % d);
                            if (two_p > (u128)nc * rem) {
                                m = (two_p + rem) / d;
                                break;
                            }
                            p++;
                        }
                        x_mov_rr(1, R10, RAX); // save original signed dividend
                        x_mov_ri(RCX, (uint64_t)m);
                        x_f7(5, 1, RCX); // imul rcx -> RDX = signed high64
                        if (m >= two63) {
                            x_alu_rr(ALU_ADD, 1, RDX, R10);
                        }
                        if (p > 64) x_shift_imm(7, 1, RDX, (uint8_t)(p - 64));
                        x_mov_rr(1, RAX, R10);
                        x_shift_imm(5, 1, RAX, 63); // sign bit (0 or 1)
                        x_alu_rr(ALU_ADD, 1, RAX, RDX); // RAX = quotient
                        if (n->op == T_PERCENT) {
                            x_imul_rri(1, RCX, RAX, imm32);
                            x_mov_rr(1, RAX, R10);
                            x_alu_rr(ALU_SUB, 1, RAX, RCX);
                        }
                    }
                    normalize_rax(lt);
                    return;
                }
                x_mov_ri(RCX, (uint64_t)(int64_t)imm32);
                if (lt->is_signed) {
                    x_cqo();
                    x_f7(7, 1, RCX);
                } else {
                    x_mov_ri(RDX, 0);
                    x_f7(6, 1, RCX);
                }
                if (n->op == T_PERCENT) x_mov_rr(1, RAX, RDX);
                normalize_rax(lt);
                return;
            }
        }

        // Evaluate left to right (spec §7.2); skip stack spill when RHS is a leaf operand
        // or when RHS is call-free and a volatile scratch register (R8..R11) is free.
        if (n->lhs->type->kind == TY_INT &&
            n->rhs->kind == N_IDENT && !n->rhs->implicit_slice &&
            n->rhs->sym && !n->rhs->sym->is_const_alias && n->rhs->sym->hw_reg >= 0 &&
            (n->op == T_PLUS || n->op == T_PLUSW || n->op == T_MINUS || n->op == T_MINUSW ||
             n->op == T_STAR || n->op == T_STARW || n->op == T_AMP || n->op == T_PIPE || n->op == T_CARET)) {
            gen_expr(cg, n->lhs);
            gen_int_op_src_reg(cg, n->op, n->lhs->type, n->pos, n->rhs->sym->hw_reg);
            return;
        }
        MemOp rmop_bin;
        if (n->lhs->type->kind == TY_INT && n->lhs->type->size == 8 &&
            (cg->release || n->op == T_PLUSW || n->op == T_MINUSW || n->op == T_AMP || n->op == T_PIPE || n->op == T_CARET) &&
            (n->op == T_PLUS || n->op == T_PLUSW || n->op == T_MINUS || n->op == T_MINUSW ||
             n->op == T_AMP || n->op == T_PIPE || n->op == T_CARET) &&
            is_call_free_expr(n->lhs, cg->release) &&
            match_fast_mem_op(cg, n->rhs, &rmop_bin) && rmop_bin.size == 8 &&
            mem_op_independent_of(rmop_bin, n->lhs)) {
            gen_expr(cg, n->lhs);
            int alu = (n->op == T_PLUS || n->op == T_PLUSW)   ? ALU_ADD
                    : (n->op == T_MINUS || n->op == T_MINUSW) ? ALU_SUB
                    : (n->op == T_AMP)                        ? ALU_AND
                    : (n->op == T_PIPE)                       ? ALU_OR : ALU_XOR;
            if (rmop_bin.is_sib) x_alu_rm_sib_disp(alu, 1, RAX, rmop_bin.base, rmop_bin.index, rmop_bin.scale, rmop_bin.disp);
            else                 x_alu_rm(alu, 1, RAX, rmop_bin.base, rmop_bin.disp);
            return;
        }
        if (is_simple_expr(n->rhs)) {
            gen_expr(cg, n->lhs);
            gen_simple_into_reg(n->rhs, RCX);
        } else if (n->lhs->type->kind == TY_INT && can_eval_simple_shift_mask(cg, n->rhs)) {
            gen_expr(cg, n->lhs);
            try_eval_simple_shift_mask_into(cg, n->rhs, RCX);
        } else if (cg->scratch_depth < 4 && is_call_free_expr(n->rhs, cg->release)) {
            gen_expr(cg, n->lhs);
            int sreg = R8 + cg->scratch_depth++;
            x_mov_rr(1, sreg, RAX);
            gen_expr(cg, n->rhs);
            cg->scratch_depth--;
            if (cg->release && n->lhs->type->kind == TY_INT &&
                (n->op == T_PLUS || n->op == T_PLUSW || n->op == T_STAR || n->op == T_STARW ||
                 n->op == T_AMP || n->op == T_PIPE || n->op == T_CARET)) {
                gen_int_op_src_reg(cg, n->op, n->lhs->type, n->pos, sreg);
                return;
            }
            x_mov_rr(1, RCX, RAX);
            x_mov_rr(1, RAX, sreg);
        } else {
            gen_expr(cg, n->lhs);
            int slot = push_temp(cg);
            gen_expr(cg, n->rhs);
            x_mov_rr(1, RCX, RAX);
            pop_temp(cg, slot, RAX);
        }

        if (n->lhs->type->kind == TY_PTR && (n->op == T_PLUS || n->op == T_MINUS)) {
            int esz = n->lhs->type->elem->size;
            if (n->op == T_MINUS && n->rhs->type->kind == TY_PTR) {
                // `p - q` -> (p - q) / elem_size
                x_alu_rr(ALU_SUB, 1, RAX, RCX);
                if (esz == 2)      x_shift_imm(7, 1, RAX, 1);
                else if (esz == 4) x_shift_imm(7, 1, RAX, 2);
                else if (esz == 8) x_shift_imm(7, 1, RAX, 3);
                else if (esz > 1) {
                    x_mov_ri(RCX, (uint64_t)esz);
                    x_cqo();
                    x_f7(7, 1, RCX); // idiv rcx
                }
                return;
            }
            // `p + offset` or `p - offset`: scale RCX by elem_size.
            scale_reg_by_size(RCX, esz, RDX);
            x_alu_rr(n->op == T_PLUS ? ALU_ADD : ALU_SUB, 1, RAX, RCX);
            return;
        }

        if (n->lhs->type->kind == TY_FLOAT) {
            gen_float_op(n->op, n->lhs->type);
            return;
        }

        gen_int_op(cg, n->op, n->lhs->type, n->pos);
        return;
    }

    case N_CALL: {
        if (n->builtin == B_PRINT) {
            gen_print_val(cg, n->list.items[0], true);
            return;
        }
        if (n->builtin == B_PRINT_FMT) {
            for (int i = 0; i < n->list.len; i++) {
                gen_print_val(cg, n->list.items[i], false);
            }
            x_call(cg->rt_print_nl);
            return;
        }
        if (n->builtin == B_EXIT) {
            gen_expr(cg, n->list.items[0]);
            x_mov_rr(0, RCX, RAX);
            x_call_import(IMP_EXITPROCESS);
            return;
        }
        if (n->builtin == B_LEN) {
            Node *arg = n->list.items[0];
            gen_collection_ptr_len(cg, arg);
            x_mov_rr(1, RAX, RDX);
            return;
        }
        if (n->builtin == B_ATOMIC_LOAD) {
            gen_expr(cg, n->list.items[0]);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer in atomic_load");
            }
            x_load(RAX, RAX, 0);
            return;
        }
        if (n->builtin == B_ATOMIC_STORE) {
            gen_expr(cg, n->list.items[0]);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer in atomic_store");
            }
            int ptr_slot = push_temp(cg);
            gen_expr(cg, n->list.items[1]);
            pop_temp(cg, ptr_slot, RCX);
            x_xchg_mr(RCX, RAX);
            return;
        }
        if (n->builtin == B_ATOMIC_ADD) {
            gen_expr(cg, n->list.items[0]);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer in atomic_add");
            }
            int ptr_slot = push_temp(cg);
            gen_expr(cg, n->list.items[1]);
            pop_temp(cg, ptr_slot, RCX);
            x_lock_xadd(RCX, RAX);
            return;
        }
        if (n->builtin == B_ATOMIC_CAS) {
            gen_expr(cg, n->list.items[0]);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null pointer in atomic_cas");
            }
            int ptr_slot = push_temp(cg);
            gen_expr(cg, n->list.items[1]);
            int exp_slot = push_temp(cg);
            gen_expr(cg, n->list.items[2]);
            x_mov_rr(1, RDX, RAX);
            pop_temp(cg, exp_slot, RAX);
            pop_temp(cg, ptr_slot, RCX);
            x_lock_cmpxchg(RCX, RDX);
            return;
        }

        // Evaluate arguments left to right into temporary slots.
        // Note: a slice argument `{ptr, len}` occupies TWO 8-byte parameter slots
        // (or a pointer to a 16-byte temporary); to keep ABI simple and fast, we
        // pass a slice by address of its 16-byte `{ptr, len}` descriptor in a
        // single register/stack argument, and the callee copies the 16 bytes into
        // its local slice slot in the prologue.
        bool is_indirect = (n->sym == NULL && n->lhs != NULL);
        if (!is_indirect && n->type == &ty_bool && try_gen_u8_pred_lut_val(cg, n)) {
            return;
        }
        if (!is_indirect && n->sym && !n->sym->is_extern && can_inline_fn(cg, n->sym->decl)) {
            gen_inline_call(cg, n, n->sym->decl);
            return;
        }
        int nargs = n->list.len;
        if (nargs > 4 && (nargs - 4) > cg->max_out_stack_args) {
            cg->max_out_stack_args = nargs - 4;
        }
        static const int arg_regs[4] = {RCX, RDX, R8, R9};
        int fn_slot = 0;
        if (is_indirect) {
            gen_expr(cg, n->lhs);
            if (!cg->release) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->pos, "null function pointer call");
            }
            fn_slot = push_temp(cg);
        }
        bool fast_args = (!is_indirect && nargs <= 4);
        for (int i = 0; i < nargs && fast_args; i++) {
            Type *pt = is_indirect ? n->lhs->type->params.items[i] : n->sym->decl->list.items[i]->type;
            if (pt->kind == TY_SLICE || pt == &ty_str) {
                fast_args = false;
                break;
            }
            if (i > 0 && !is_simple_expr(n->list.items[i])) {
                fast_args = false;
                break;
            }
        }
        if (fast_args) {
            if (nargs > 0) {
                if (is_simple_expr(n->list.items[0])) {
                    gen_simple_into_reg(n->list.items[0], RCX);
                } else {
                    gen_expr(cg, n->list.items[0]);
                    x_mov_rr(1, RCX, RAX);
                }
                if (n->sym->is_extern && n->sym->decl->list.items[0]->type->kind == TY_FLOAT) {
                    x_movq_xmm_gpr(0, RCX);
                }
                for (int i = 1; i < nargs; i++) {
                    Type *pt = n->sym->decl->list.items[i]->type;
                    gen_simple_into_reg(n->list.items[i], arg_regs[i]);
                    if (n->sym->is_extern && pt->kind == TY_FLOAT) {
                        x_movq_xmm_gpr(i, arg_regs[i]);
                    }
                }
            }
        } else {
            int *arg_slots = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;
            for (int i = 0; i < nargs; i++) {
                Node *arg = n->list.items[i];
                Type *pt = is_indirect ? n->lhs->type->params.items[i] : n->sym->decl->list.items[i]->type;
                if (pt->kind == TY_SLICE || pt == &ty_str) {
                    gen_collection_ptr_len(cg, arg); // RAX = ptr, RDX = len
                    int s_hi = push_temp(cg);        // stores RAX at [RBP - 8*s_hi]
                    x_mov_rr(1, RAX, RDX);
                    int s_lo = push_temp(cg);        // stores RDX at [RBP - 8*s_lo] (8 bytes below s_hi)
                    // Store {ptr, len} at `[RBP - 8*s_lo]` (ptr) and `[RBP - 8*s_lo + 8]` (len).
                    x_load(RCX, RBP, slot_disp(s_hi));
                    x_store(RBP, slot_disp(s_lo) + 8, RAX); // len at +8
                    x_store(RBP, slot_disp(s_lo), RCX);     // ptr at +0
                    x_lea(RAX, RBP, slot_disp(s_lo));       // RAX = &{ptr, len}
                    arg_slots[i] = push_temp(cg);
                } else {
                    gen_expr(cg, arg);
                    arg_slots[i] = push_temp(cg);
                }
            }
            for (int i = nargs - 1; i >= 0; i--) {
                Type *pt = is_indirect ? n->lhs->type->params.items[i] : n->sym->decl->list.items[i]->type;
                if (i < 4) {
                    pop_temp(cg, arg_slots[i], arg_regs[i]);
                    if (!is_indirect && n->sym->is_extern && pt->kind == TY_FLOAT) {
                        x_movq_xmm_gpr(i, arg_regs[i]);
                    }
                } else {
                    pop_temp(cg, arg_slots[i], RAX);
                    x_store(RSP, 32 + (i - 4) * 8, RAX);
                }
                if (pt->kind == TY_SLICE || pt == &ty_str) {
                    cg->temp_depth -= 2; // release the 16-byte temporary descriptor
                }
            }
            free(arg_slots);
        }
        if (is_indirect) {
            pop_temp(cg, fn_slot, RAX);
            if (is_aggregate_type(n->type)) {
                x_lea(R10, RBP, slot_disp(n->slot_start));
            }
            x_call_reg(RAX);
        } else if (n->sym->is_extern) {
            x_call_import(n->sym->iat_slot);
            if (n->type == &ty_f64) {
                x_movq_gpr_xmm(RAX, 0);
            } else if (n->type == &ty_f32) {
                x_movq_gpr_xmm(RAX, 0);
                x_mov_rr(0, RAX, RAX);
            } else if (n->type->kind == TY_INT) {
                normalize_rax(n->type);
            } else if (n->type == &ty_bool) {
                x_movzx8(RAX, RAX);
            }
        } else {
            if (is_aggregate_type(n->type)) {
                x_lea(R10, RBP, slot_disp(n->slot_start));
            }
            x_call(n->sym->label);
        }
        return;
    }

    case N_TRY: {
        // `expr?`: evaluate `n->lhs` (tagged union `Result`/`Option`) -> RAX = base address.
        Type *et = n->lhs->type;
        gen_expr(cg, n->lhs);
        x_store(RBP, slot_disp(n->slot_start), RAX);
        x_load_sized(RCX, RAX, 0, 4, true); // RCX = 32-bit variant tag
        int l_ok = x_label();
        x_alu_ri(ALU_CMP, 1, RCX, (int32_t)n->cval); // compare with Err/None tag
        x_jcc(CC_NE, l_ok);

        // Failure path: construct `Err(e)` / `None` in caller's return buffer and return early.
        x_load(R8, RBP, slot_disp(cg->cur_ret_ptr_slot)); // R8 = caller return buffer
        x_mov_ri(RCX, (uint64_t)(uint32_t)n->field_offset); // caller's Err/None tag
        x_store_sized(R8, 0, RCX, 4);
        StructField *err_v = (StructField *)n->sym2;
        if (err_v && err_v->has_payload) {
            x_push(RSI);
            x_push(RDI);
            x_load(RSI, RBP, slot_disp(n->slot_start));
            x_alu_ri(ALU_ADD, 1, RSI, et->payload_offset);
            x_mov_rr(1, RDI, R8);
            x_alu_ri(ALU_ADD, 1, RDI, cg->cur_ret_type->payload_offset);
            x_mov_ri(RCX, (uint64_t)err_v->type->size);
            x_rep_movsb();
            x_pop(RDI);
            x_pop(RSI);
        }
        if (cg->defers.len > 0) {
            emit_defers_from(cg, 0);
        }
        x_load(RAX, RBP, slot_disp(cg->cur_ret_ptr_slot));
        x_jmp(cg->cur_epilogue);

        // Success path (`Ok(v)` / `Some(v)`): unwrap payload of type `n->type`.
        x_bind(l_ok);
        x_load(RAX, RBP, slot_disp(n->slot_start));
        x_alu_ri(ALU_ADD, 1, RAX, et->payload_offset);
        if (is_aggregate_type(n->type)) {
            x_push(RSI);
            x_push(RDI);
            x_mov_rr(1, RSI, RAX);
            x_lea(RDI, RBP, slot_disp(n->slot_end));
            x_mov_ri(RCX, (uint64_t)n->type->size);
            x_rep_movsb();
            x_pop(RDI);
            x_pop(RSI);
            x_lea(RAX, RBP, slot_disp(n->slot_end));
        } else if (n->type == &ty_str || n->type->kind == TY_SLICE) {
            x_load(RDX, RAX, 8);
            x_load(RAX, RAX, 0);
        } else {
            x_load_sized(RAX, RAX, 0, n->type->size, n->type->is_signed);
        }
        return;
    }

    default:
        die("internal error: unhandled expression node in codegen");
    }
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

static void gen_stmt(CG *cg, Node *n);
static void gen_block(CG *cg, Node *b);

static void gen_assign(CG *cg, Node *n) {
    if (n->lhs && (n->lhs->kind == N_INDEX || n->lhs->kind == N_DEREF || n->lhs->kind == N_FIELD)) {
        Type *elem_t = n->lhs->type;
        MemOp mop;
        if (match_fast_mem_op(cg, n->lhs, &mop) && mem_op_independent_of(mop, n->rhs)) {
            if (n->op == T_ASSIGN) {
                int32_t imm32 = 0;
                if (fits_imm32(n->rhs, &imm32)) {
                    emit_mem_store_imm(mop, imm32);
                    return;
                }
                if (n->rhs->kind == N_IDENT && !n->rhs->implicit_slice && n->rhs->sym &&
                    !n->rhs->sym->is_const_alias && n->rhs->sym->hw_reg >= 0 &&
                    n->rhs->type->kind != TY_SLICE && n->rhs->type != &ty_str) {
                    emit_mem_store(mop, n->rhs->sym->hw_reg);
                    return;
                }
                if (is_call_free_expr(n->rhs, cg->release) || is_simple_expr(n->rhs)) {
                    if (is_simple_expr(n->rhs)) gen_simple_into_reg(n->rhs, RAX);
                    else                        gen_expr(cg, n->rhs);
                    emit_mem_store(mop, RAX);
                    return;
                }
            } else if (mop.size == 8 && elem_t->kind == TY_INT) {
                TokKind binop = assign_to_binop(n->op);
                bool safe_alu = (binop == T_AMP || binop == T_PIPE || binop == T_CARET) ||
                                ((binop == T_PLUS || binop == T_PLUSW || binop == T_MINUS || binop == T_MINUSW) &&
                                 (cg->release || binop == T_PLUSW || binop == T_MINUSW));
                if (safe_alu) {
                    int alu = (binop == T_PLUS || binop == T_PLUSW)   ? ALU_ADD
                            : (binop == T_MINUS || binop == T_MINUSW) ? ALU_SUB
                            : (binop == T_AMP)                        ? ALU_AND
                            : (binop == T_PIPE)                       ? ALU_OR : ALU_XOR;
                    int32_t imm32 = 0;
                    if (fits_imm32(n->rhs, &imm32)) {
                        if (mop.is_sib) x_alu_mi_sib_disp(alu, 1, mop.base, mop.index, mop.scale, mop.disp, imm32);
                        else            x_alu_mi(alu, 1, mop.base, mop.disp, imm32);
                        return;
                    }
                    if (n->rhs->kind == N_IDENT && !n->rhs->implicit_slice && n->rhs->sym &&
                        !n->rhs->sym->is_const_alias && n->rhs->sym->hw_reg >= 0) {
                        if (mop.is_sib) x_alu_mr_sib_disp(alu, 1, mop.base, mop.index, mop.scale, mop.disp, n->rhs->sym->hw_reg);
                        else            x_alu_mr(alu, 1, mop.base, mop.disp, n->rhs->sym->hw_reg);
                        return;
                    }
                    if (is_call_free_expr(n->rhs, cg->release) || is_simple_expr(n->rhs)) {
                        if (is_simple_expr(n->rhs)) gen_simple_into_reg(n->rhs, RAX);
                        else                        gen_expr(cg, n->rhs);
                        if (mop.is_sib) x_alu_mr_sib_disp(alu, 1, mop.base, mop.index, mop.scale, mop.disp, RAX);
                        else            x_alu_mr(alu, 1, mop.base, mop.disp, RAX);
                        return;
                    }
                }
            }
        }
        if (n->op == T_ASSIGN && elem_t->kind != TY_ARRAY && !is_aggregate_type(elem_t) &&
            elem_t->kind != TY_SLICE && elem_t != &ty_str) {
            int32_t imm32 = 0;
            if (fits_imm32(n->rhs, &imm32) && (elem_t->size == 1 || elem_t->size == 2 || elem_t->size == 4 || elem_t->size == 8)) {
                gen_lvalue_addr(cg, n->lhs);
                x_store_imm_sized(RAX, 0, imm32, elem_t->size);
                return;
            }
            if (is_simple_expr(n->rhs)) {
                gen_lvalue_addr(cg, n->lhs);
                gen_simple_into_reg(n->rhs, RCX);
                x_store_sized(RAX, 0, RCX, elem_t->size);
                return;
            }
            if (is_call_free_expr(n->rhs, cg->release) && cg->scratch_depth < 4) {
                gen_lvalue_addr(cg, n->lhs);
                int sreg = R8 + cg->scratch_depth++;
                x_mov_rr(1, sreg, RAX);
                gen_expr(cg, n->rhs);
                cg->scratch_depth--;
                x_store_sized(sreg, 0, RAX, elem_t->size);
                return;
            }
        }
        gen_lvalue_addr(cg, n->lhs);
        int s_addr = push_temp(cg);
        if (n->op == T_ASSIGN) {
            gen_init_at_addr(cg, s_addr, n->rhs, elem_t);
            cg->temp_depth--;
            return;
        }
        gen_expr(cg, n->rhs);
        x_mov_rr(1, RCX, RAX); // RCX = rhs
        pop_temp(cg, s_addr, R8);
        x_load_sized(RAX, R8, 0, elem_t->size, elem_t->is_signed);
        int s_addr2 = push_temp(cg); // preserve R8 across gen_int_op if needed
        x_store(RBP, slot_disp(s_addr2), R8);
        if (elem_t->kind == TY_PTR) {
            scale_reg_by_size(RCX, elem_t->elem->size, RDX);
            x_alu_rr(n->op == T_PLUS_ASSIGN ? ALU_ADD : ALU_SUB, 1, RAX, RCX);
        } else if (elem_t->kind == TY_FLOAT) {
            gen_float_op(assign_to_binop(n->op), elem_t);
        } else {
            gen_int_op(cg, assign_to_binop(n->op), elem_t, n->pos);
        }
        pop_temp(cg, s_addr2, R8);
        x_store_sized(R8, 0, RAX, elem_t->size);
        return;
    }

    Symbol *s = n->sym;
    if (n->op == T_ASSIGN) {
        if (s->type->kind == TY_ARRAY || is_aggregate_type(s->type)) {
            if (s->is_global) x_lea_rip(RAX, SEC_DATA, s->data_off);
            else              x_lea(RAX, RBP, slot_disp(s->slot));
            int s_addr = push_temp(cg);
            gen_init_at_addr(cg, s_addr, n->rhs, s->type);
            cg->temp_depth--;
            return;
        }
        if (s->type->kind == TY_SLICE || s->type == &ty_str) {
            gen_collection_ptr_len(cg, n->rhs);
            store_var(s, RAX);
            return;
        }
        if (s->xmm_reg >= 0 && s->type == &ty_f64) {
            uint64_t fbits = 0;
            if (is_direct_xmm_const(n->rhs, &fbits) && fbits == 0) {
                x_xorpd(s->xmm_reg, s->xmm_reg);
                return;
            }
            if (can_eval_xmm_in_place(n->rhs, s->xmm_reg)) {
                gen_float_xmm(cg, n->rhs, s->xmm_reg);
                return;
            }
            if (can_eval_xmm(cg, n->rhs, 0)) {
                gen_float_xmm(cg, n->rhs, 0);
                x_movsd_rr(s->xmm_reg, 0);
                return;
            }
        }
        if (s->hw_reg >= 0 && is_simple_expr(n->rhs)) {
            gen_simple_into_reg(n->rhs, s->hw_reg);
            return;
        }
        if (s->hw_reg >= 0 && s->type->kind != TY_FLOAT) {
            MemOp rmop;
            if (match_fast_mem_op(cg, n->rhs, &rmop)) {
                emit_mem_load(s->hw_reg, rmop);
                return;
            }
        }
        // 3-operand LEA for `dst = a + b`, `dst = a + imm`, `dst = a - imm` on 64-bit integers.
        if (s->hw_reg >= 0 && !s->is_const_alias && s->type->kind == TY_INT && s->type->size == 8 &&
            n->rhs->kind == N_BINARY &&
            ((n->rhs->op == T_PLUSW || n->rhs->op == T_MINUSW) ||
             (cg->release && (n->rhs->op == T_PLUS || n->rhs->op == T_MINUS)))) {
            Node *rl = n->rhs->lhs, *rr = n->rhs->rhs;
            bool lreg = (rl->kind == N_IDENT && !rl->implicit_slice && rl->sym &&
                         !rl->sym->is_const_alias && rl->sym->hw_reg >= 0);
            bool rreg = (rr->kind == N_IDENT && !rr->implicit_slice && rr->sym &&
                         !rr->sym->is_const_alias && rr->sym->hw_reg >= 0);
            int32_t imm32 = 0;
            if (lreg && fits_imm32(rr, &imm32)) {
                if (n->rhs->op == T_PLUS || n->rhs->op == T_PLUSW) {
                    x_lea(s->hw_reg, rl->sym->hw_reg, imm32);
                    return;
                }
                if (imm32 != INT32_MIN) {
                    x_lea(s->hw_reg, rl->sym->hw_reg, -imm32);
                    return;
                }
            }
            if ((n->rhs->op == T_PLUS || n->rhs->op == T_PLUSW) && lreg && rreg) {
                x_lea_sib(s->hw_reg, rl->sym->hw_reg, rr->sym->hw_reg, 1);
                return;
            }
        }
        if (cg->release && s->hw_reg >= 0 && !s->is_const_alias &&
            s->type->kind == TY_INT && s->type->size == 8 &&
            try_gen_additive_spine(cg, n->rhs, s)) {
            return;
        }
        gen_expr(cg, n->rhs);
        store_var(s, RAX);
        return;
    }

    // Fast in-memory compound assignment for 64-bit stack variables (`sp += 1`, `sp -= 1`).
    int32_t imm32 = 0;
    if (s->hw_reg < 0 && !s->is_global && s->type->kind == TY_INT && s->type->size == 8 &&
        fits_imm32(n->rhs, &imm32)) {
        TokKind binop = assign_to_binop(n->op);
        if (binop == T_AMP || binop == T_PIPE || binop == T_CARET ||
            ((binop == T_PLUS || binop == T_PLUSW || binop == T_MINUS || binop == T_MINUSW) &&
             (cg->release || binop == T_PLUSW || binop == T_MINUSW))) {
            int alu = (binop == T_PLUS || binop == T_PLUSW)   ? ALU_ADD
                    : (binop == T_MINUS || binop == T_MINUSW) ? ALU_SUB
                    : (binop == T_AMP)                        ? ALU_AND
                    : (binop == T_PIPE)                       ? ALU_OR : ALU_XOR;
            x_alu_mi(alu, 1, RBP, slot_disp(s->slot), imm32);
            return;
        }
    }

    // Fast in-register compound assignment (`i += 1`, `x -= 2`, `mask |= 4`, `x <<= 1`, ...).
    if (s->hw_reg >= 0 && s->type->kind == TY_INT) {
        int r = s->hw_reg;
        TokKind binop = assign_to_binop(n->op);
        if ((binop == T_SHL || binop == T_SHR) && n->rhs->is_const) {
            int bits = s->type->size * 8;
            if (n->rhs->cval >= 0 && n->rhs->cval < bits) {
                if (n->rhs->cval > 0) {
                    int ext = (binop == T_SHL) ? 4 : (s->type->is_signed ? 7 : 5);
                    x_shift_imm(ext, 1, r, (uint8_t)n->rhs->cval);
                }
                normalize_reg(r, s->type);
                return;
            }
        }
        if (fits_imm32(n->rhs, &imm32)) {
            if ((binop == T_STAR || binop == T_STARW) && (cg->release || binop == T_STARW)) {
                if (imm32 == 0) {
                    x_mov_ri(r, 0);
                } else if (imm32 == 1) {
                    // no-op
                } else if (imm32 > 0 && (imm32 & (imm32 - 1)) == 0) {
                    int k = 0;
                    while ((1 << k) < imm32) k++;
                    x_shift_imm(4, 1, r, (uint8_t)k);
                } else {
                    x_imul_rri(1, r, r, imm32);
                }
                normalize_reg(r, s->type);
                return;
            }
            if ((binop == T_SLASH || binop == T_PERCENT) && imm32 > 0 && (imm32 & (imm32 - 1)) == 0 &&
                (!s->type->is_signed || s->known_nonneg)) {
                if (binop == T_SLASH) {
                    if (imm32 > 1) {
                        int k = 0;
                        while ((1 << k) < imm32) k++;
                        x_shift_imm(5, 1, r, (uint8_t)k);
                    }
                } else {
                    if (imm32 == 1) x_mov_ri(r, 0);
                    else            x_alu_ri(ALU_AND, 1, r, imm32 - 1);
                }
                normalize_reg(r, s->type);
                return;
            }
            if (binop == T_AMP || binop == T_PIPE || binop == T_CARET) {
                int alu = (binop == T_AMP) ? ALU_AND : (binop == T_PIPE) ? ALU_OR : ALU_XOR;
                x_alu_ri(alu, 1, r, imm32);
                normalize_reg(r, s->type);
                return;
            }
            if (binop == T_PLUS || binop == T_PLUSW || binop == T_MINUS || binop == T_MINUSW) {
                bool is_wrap = (binop == T_PLUSW || binop == T_MINUSW);
                int alu = (binop == T_PLUS || binop == T_PLUSW) ? ALU_ADD : ALU_SUB;
                if (is_wrap || cg->release) {
                    x_alu_ri(alu, 1, r, imm32);
                    if (!(alu == ALU_ADD && imm32 == 1 && s == cg->no_ovf_inc_sym)) {
                        normalize_reg(r, s->type);
                    }
                    return;
                }
                if (s->type->size == 8) {
                    x_alu_ri(alu, 1, r, imm32);
                    emit_trap_if(cg, s->type->is_signed ? CC_O : CC_B, n->pos,
                                 alu == ALU_ADD ? "integer addition overflow" : "integer subtraction overflow");
                    return;
                }
            }
        }
        if ((cg->release || binop == T_PLUSW || binop == T_MINUSW || binop == T_STARW ||
             binop == T_AMP || binop == T_PIPE || binop == T_CARET) &&
            (binop == T_PLUS || binop == T_PLUSW || binop == T_MINUS || binop == T_MINUSW ||
             binop == T_STAR || binop == T_STARW || binop == T_AMP || binop == T_PIPE || binop == T_CARET)) {
            int rhs_reg = RAX;
            if (n->rhs->kind == N_IDENT && !n->rhs->implicit_slice && n->rhs->sym && n->rhs->sym->hw_reg >= 0) {
                rhs_reg = n->rhs->sym->hw_reg;
            } else {
                gen_expr(cg, n->rhs);
            }
            if (binop == T_STAR || binop == T_STARW) {
                x_imul_rr(1, r, rhs_reg);
            } else {
                int alu = (binop == T_PLUS || binop == T_PLUSW)   ? ALU_ADD
                        : (binop == T_MINUS || binop == T_MINUSW) ? ALU_SUB
                        : (binop == T_AMP)                        ? ALU_AND
                        : (binop == T_PIPE)                       ? ALU_OR : ALU_XOR;
                x_alu_rr(alu, 1, r, rhs_reg);
            }
            normalize_reg(r, s->type);
            return;
        }
    }

    // Fast XMM compound assignment (`acc += f64_expr`, `acc *= f64_expr`).
    if (s->type == &ty_f64) {
        TokKind binop = assign_to_binop(n->op);
        if (binop == T_PLUS || binop == T_MINUS || binop == T_STAR || binop == T_SLASH) {
            uint8_t op = (binop == T_PLUS)  ? 0x58
                       : (binop == T_MINUS) ? 0x5C
                       : (binop == T_STAR)  ? 0x59 : 0x5E;
            if (s->xmm_reg >= 0) {
                uint64_t fbits = 0;
                if (is_direct_xmm_reg(n->rhs)) {
                    x_sse_sd(op, s->xmm_reg, n->rhs->sym->xmm_reg);
                    return;
                }
                if (is_direct_xmm_const(n->rhs, &fbits)) {
                    int hx = find_hoisted_fconst(cg, fbits);
                    if (hx >= 0) x_sse_sd(op, s->xmm_reg, hx);
                    else         x_sse_sd_rip(op, s->xmm_reg, SEC_RDATA, add_f64_const(cg, fbits));
                    return;
                }
                if (can_eval_xmm(cg, n->rhs, 0)) {
                    gen_float_xmm(cg, n->rhs, 0);
                } else {
                    gen_expr(cg, n->rhs);
                    x_movq_xmm_gpr(0, RAX);
                }
                x_sse_sd(op, s->xmm_reg, 0);
                return;
            }
            if (can_eval_xmm(cg, n->rhs, 1)) {
                if (s->hw_reg >= 0) {
                    x_movq_xmm_gpr(0, s->hw_reg);
                } else {
                    load_var(s, RAX);
                    x_movq_xmm_gpr(0, RAX);
                }
                gen_float_xmm(cg, n->rhs, 1);
                x_sse_sd(op, 0, 1);
                if (s->hw_reg >= 0) {
                    x_movq_gpr_xmm(s->hw_reg, 0);
                } else {
                    x_movq_gpr_xmm(RAX, 0);
                    store_var(s, RAX);
                }
                return;
            }
        }
    }

    if (is_simple_expr(n->rhs)) {
        load_var(s, RAX);
        gen_simple_into_reg(n->rhs, RCX);
    } else {
        gen_expr(cg, n->rhs);
        x_mov_rr(1, RCX, RAX);
        load_var(s, RAX);
    }
    if (s->type->kind == TY_PTR) {
        scale_reg_by_size(RCX, s->type->elem->size, RDX);
        x_alu_rr(n->op == T_PLUS_ASSIGN ? ALU_ADD : ALU_SUB, 1, RAX, RCX);
    } else if (s->type->kind == TY_FLOAT) {
        gen_float_op(assign_to_binop(n->op), s->type);
    } else {
        gen_int_op(cg, assign_to_binop(n->op), s->type, n->pos);
    }
    store_var(s, RAX);
}

// ---------------------------------------------------------------------------
// Compile-time u8 Character-Class LUT, Range-Check Folding & Branchless If
// ---------------------------------------------------------------------------

static bool is_u8_type(Type *t) {
    return t && t->kind == TY_INT && t->size == 1 && !t->is_signed;
}

static bool same_pure_u8_expr(Node *a, Node *b) {
    if (!a || !b || !is_u8_type(a->type) || !is_u8_type(b->type)) return false;
    if (a->kind == N_IDENT && b->kind == N_IDENT && !a->implicit_slice && !b->implicit_slice) {
        return a->sym && a->sym == b->sym;
    }
    if (a->kind == N_INDEX && b->kind == N_INDEX &&
        a->lhs && b->lhs && a->lhs->kind == N_IDENT && b->lhs->kind == N_IDENT &&
        !a->lhs->implicit_slice && !b->lhs->implicit_slice && a->lhs->sym && a->lhs->sym == b->lhs->sym &&
        a->rhs && b->rhs) {
        if (a->rhs->kind == N_IDENT && b->rhs->kind == N_IDENT &&
            !a->rhs->implicit_slice && !b->rhs->implicit_slice && a->rhs->sym == b->rhs->sym) {
            return true;
        }
        if (a->rhs->kind == N_BINARY && b->rhs->kind == N_BINARY && a->rhs->op == b->rhs->op &&
            (a->rhs->op == T_PLUS || a->rhs->op == T_MINUS) &&
            a->rhs->lhs && b->rhs->lhs && a->rhs->lhs->kind == N_IDENT && b->rhs->lhs->kind == N_IDENT &&
            a->rhs->lhs->sym == b->rhs->lhs->sym &&
            a->rhs->rhs && b->rhs->rhs && a->rhs->rhs->is_const && b->rhs->rhs->is_const &&
            a->rhs->rhs->cval == b->rhs->rhs->cval) {
            return true;
        }
    }
    return false;
}

static bool is_pure_u8_target(Node *n) {
    if (!n || !is_u8_type(n->type)) return false;
    if (n->kind == N_IDENT && !n->implicit_slice && n->sym && !n->sym->is_const_alias) return true;
    if (n->kind == N_INDEX && n->lhs && n->lhs->kind == N_IDENT && !n->lhs->implicit_slice && n->lhs->sym && n->rhs) {
        if (n->rhs->kind == N_IDENT && !n->rhs->implicit_slice && n->rhs->sym) return true;
        if (n->rhs->kind == N_BINARY && (n->rhs->op == T_PLUS || n->rhs->op == T_MINUS) &&
            n->rhs->lhs && n->rhs->lhs->kind == N_IDENT && !n->rhs->lhs->implicit_slice && n->rhs->lhs->sym &&
            n->rhs->rhs && n->rhs->rhs->is_const) {
            return true;
        }
    }
    return false;
}

// Analyzes whether `n` is a pure boolean predicate over a single u8 expression `target`,
// optionally unwrapping single-return-expr u8->bool helper calls (e.g. `is_space`, `fmt_is_alpha`).
static bool analyze_u8_pred(Node *n, Symbol *bound_param, Node **target, int *cmp_count, int depth) {
    if (!n || depth > 16) return false;
    if (n->kind == N_UNARY && n->op == T_BANG) {
        return analyze_u8_pred(n->lhs, bound_param, target, cmp_count, depth + 1);
    }
    if (n->kind == N_BINARY && (n->op == T_ANDAND || n->op == T_OROR)) {
        return analyze_u8_pred(n->lhs, bound_param, target, cmp_count, depth + 1) &&
               analyze_u8_pred(n->rhs, bound_param, target, cmp_count, depth + 1);
    }
    if (n->kind == N_BINARY &&
        (n->op == T_EQ || n->op == T_NE || n->op == T_LT || n->op == T_LE || n->op == T_GT || n->op == T_GE)) {
        Node *var_side = NULL;
        Node *const_side = NULL;
        if (n->rhs && n->rhs->is_const && n->lhs && is_u8_type(n->lhs->type)) {
            var_side = n->lhs; const_side = n->rhs;
        } else if (n->lhs && n->lhs->is_const && n->rhs && is_u8_type(n->rhs->type)) {
            var_side = n->rhs; const_side = n->lhs;
        } else {
            return false;
        }
        (void)const_side;
        if (bound_param) {
            if (var_side->kind != N_IDENT || var_side->implicit_slice || var_side->sym != bound_param) return false;
        } else {
            if (!is_pure_u8_target(var_side)) return false;
            if (!*target) *target = var_side;
            else if (!same_pure_u8_expr(*target, var_side)) return false;
        }
        (*cmp_count)++;
        return true;
    }
    if (n->kind == N_CALL && n->sym && !n->sym->is_extern && n->sym->decl &&
        n->sym->decl->body && n->sym->decl->body->kind == N_BLOCK &&
        n->sym->decl->body->list.len == 1 && n->list.len == 1) {
        Node *callee = n->sym->decl;
        Node *ret = callee->body->list.items[0];
        Symbol *ps = callee->list.items[0]->sym;
        if (!ret || ret->kind != N_RETURN || !ret->lhs || !ps || !is_u8_type(ps->type)) return false;
        Node *arg = n->list.items[0];
        if (bound_param) {
            if (arg->kind != N_IDENT || arg->implicit_slice || arg->sym != bound_param) return false;
        } else {
            if (!is_pure_u8_target(arg)) return false;
            if (!*target) *target = arg;
            else if (!same_pure_u8_expr(*target, arg)) return false;
        }
        return analyze_u8_pred(ret->lhs, ps, target, cmp_count, depth + 1);
    }
    return false;
}

static bool eval_u8_pred(Node *n, uint8_t v) {
    if (n->kind == N_UNARY && n->op == T_BANG) {
        return !eval_u8_pred(n->lhs, v);
    }
    if (n->kind == N_BINARY && n->op == T_ANDAND) {
        return eval_u8_pred(n->lhs, v) && eval_u8_pred(n->rhs, v);
    }
    if (n->kind == N_BINARY && n->op == T_OROR) {
        return eval_u8_pred(n->lhs, v) || eval_u8_pred(n->rhs, v);
    }
    if (n->kind == N_BINARY) {
        int64_t l = (n->lhs->is_const) ? (int64_t)n->lhs->cval : (int64_t)v;
        int64_t r = (n->rhs->is_const) ? (int64_t)n->rhs->cval : (int64_t)v;
        switch (n->op) {
        case T_EQ: return l == r;
        case T_NE: return l != r;
        case T_LT: return l < r;
        case T_LE: return l <= r;
        case T_GT: return l > r;
        case T_GE: return l >= r;
        default: return false;
        }
    }
    if (n->kind == N_CALL && n->sym && n->sym->decl && n->sym->decl->body) {
        return eval_u8_pred(n->sym->decl->body->list.items[0]->lhs, v);
    }
    return false;
}

static bool match_u8_pred_lut(CG *cg, Node *n, Node **out_target, uint32_t *out_off) {
    Node *target = NULL;
    int cmp_count = 0;
    if (!analyze_u8_pred(n, NULL, &target, &cmp_count, 0) || !target || cmp_count < 3) {
        return false;
    }
    uint8_t lut[256];
    for (int v = 0; v < 256; v++) {
        lut[v] = eval_u8_pred(n, (uint8_t)v) ? 1 : 0;
    }
    *out_target = target;
    *out_off = add_u8_lut(cg, lut);
    return true;
}

static bool try_gen_u8_pred_lut_val(CG *cg, Node *n) {
    Node *target = NULL;
    uint32_t off = 0;
    if (!match_u8_pred_lut(cg, n, &target, &off)) return false;
    if (target->kind == N_IDENT && !target->implicit_slice && target->sym &&
        !target->sym->is_const_alias && target->sym->hw_reg >= 0) {
        x_lea_rip(RCX, SEC_RDATA, off);
        x_load_sib_sized(RAX, RCX, target->sym->hw_reg, 1, 1, false);
        return true;
    }
    gen_expr(cg, target);
    x_lea_rip(RCX, SEC_RDATA, off);
    x_load_sib_sized(RAX, RCX, RAX, 1, 1, false);
    return true;
}

static bool try_gen_u8_pred_lut_jump(CG *cg, Node *n, int target_lbl, bool jump_if_true) {
    Node *target = NULL;
    uint32_t off = 0;
    if (!match_u8_pred_lut(cg, n, &target, &off)) return false;
    if (target->kind == N_IDENT && !target->implicit_slice && target->sym &&
        !target->sym->is_const_alias && target->sym->hw_reg >= 0) {
        x_lea_rip(RCX, SEC_RDATA, off);
        x_cmp_sib_imm8(RCX, target->sym->hw_reg, 1, 0, 0);
        x_jcc(jump_if_true ? CC_NE : CC_E, target_lbl);
        return true;
    }
    gen_expr(cg, target);
    x_lea_rip(RCX, SEC_RDATA, off);
    x_cmp_sib_imm8(RCX, RAX, 1, 0, 0);
    x_jcc(jump_if_true ? CC_NE : CC_E, target_lbl);
    return true;
}

// Matches `(x >= lo && x <= hi)` (or strict variants, or 1-arg helper returning it)
// where `lo <= hi`, `lo` fits negated in int32, and `hi - lo <= INT32_MAX`.
static bool match_int_range_check(Node *n, Node **out_x, int64_t *out_lo, int64_t *out_hi) {
    // Unwrap single-statement 1-arg predicate helper (e.g. `fmt_is_digit(c)`).
    if (n->kind == N_CALL && n->sym && !n->sym->is_extern && n->sym->decl &&
        n->sym->decl->body && n->sym->decl->body->kind == N_BLOCK &&
        n->sym->decl->body->list.len == 1 && n->list.len == 1) {
        Node *ret = n->sym->decl->body->list.items[0];
        Symbol *ps = n->sym->decl->list.items[0]->sym;
        if (ret && ret->kind == N_RETURN && ret->lhs && ps && ps->type && ps->type->kind == TY_INT) {
            Node *inner_x = NULL;
            int64_t lo = 0, hi = 0;
            if (match_int_range_check(ret->lhs, &inner_x, &lo, &hi) &&
                inner_x && inner_x->kind == N_IDENT && !inner_x->implicit_slice && inner_x->sym == ps) {
                *out_x = n->list.items[0];
                *out_lo = lo;
                *out_hi = hi;
                return true;
            }
        }
        return false;
    }
    if (!n || n->kind != N_BINARY || n->op != T_ANDAND || !n->lhs || !n->rhs) return false;
    if (n->lhs->kind != N_BINARY || n->rhs->kind != N_BINARY) return false;
    Node *a = n->lhs, *b = n->rhs;
    if (!a->lhs || !a->rhs || !b->lhs || !b->rhs) return false;
    if (!a->lhs->type || a->lhs->type->kind != TY_INT || !b->lhs->type || b->lhs->type->kind != TY_INT) return false;
    if (a->lhs->type->is_signed != b->lhs->type->is_signed) return false;

    Node *ax = NULL, *bx = NULL;
    int64_t lo = 0, hi = 0;
    bool got_lo = false, got_hi = false;
    Node *parts[2] = {a, b};
    for (int k = 0; k < 2; k++) {
        Node *p = parts[k];
        TokKind op = p->op;
        Node *vx = NULL;
        int64_t c = 0;
        if (p->rhs->is_const) {
            vx = p->lhs; c = (int64_t)p->rhs->cval;
        } else if (p->lhs->is_const) {
            vx = p->rhs; c = (int64_t)p->lhs->cval;
            if (op == T_LT) op = T_GT;
            else if (op == T_LE) op = T_GE;
            else if (op == T_GT) op = T_LT;
            else if (op == T_GE) op = T_LE;
        } else {
            return false;
        }
        if (op == T_GE)      { if (got_lo) return false; lo = c;     got_lo = true; }
        else if (op == T_GT) { if (got_lo || c == INT64_MAX) return false; lo = c + 1; got_lo = true; }
        else if (op == T_LE) { if (got_hi) return false; hi = c;     got_hi = true; }
        else if (op == T_LT) { if (got_hi || c == INT64_MIN) return false; hi = c - 1; got_hi = true; }
        else return false;
        if (k == 0) ax = vx; else bx = vx;
    }
    if (!got_lo || !got_hi || !ax || !bx) return false;
    bool same = false;
    if (ax->kind == N_IDENT && bx->kind == N_IDENT && !ax->implicit_slice && !bx->implicit_slice &&
        ax->sym && ax->sym == bx->sym) {
        same = true;
    } else if (same_pure_u8_expr(ax, bx)) {
        same = true;
    }
    if (!same) return false;
    if (lo > hi) return false;
    uint64_t span = (uint64_t)hi - (uint64_t)lo;
    if (span > (uint64_t)INT32_MAX) return false;
    if (-lo < INT32_MIN || -lo > INT32_MAX) return false;
    *out_x = ax;
    *out_lo = lo;
    *out_hi = hi;
    return true;
}

// Emits a fused conditional jump to `target` when `cond` evaluates to `jump_if_true`.
static void gen_cond_jump(CG *cg, Node *cond, int target, bool jump_if_true) {
    if (cond->kind == N_UNARY && cond->op == T_BANG) {
        gen_cond_jump(cg, cond->lhs, target, !jump_if_true);
        return;
    }
    if (try_gen_u8_pred_lut_jump(cg, cond, target, jump_if_true)) {
        return;
    }
    {
        Node *rx = NULL;
        int64_t lo = 0, hi = 0;
        if (match_int_range_check(cond, &rx, &lo, &hi)) {
            int r = RAX;
            if (rx->kind == N_IDENT && !rx->implicit_slice && rx->sym &&
                !rx->sym->is_const_alias && rx->sym->hw_reg >= 0) {
                r = rx->sym->hw_reg;
            } else {
                gen_expr(cg, rx);
            }
            if (lo == 0) {
                x_alu_ri(ALU_CMP, 1, r, (int32_t)hi);
            } else {
                x_lea(RAX, r, (int32_t)(-lo));
                x_alu_ri(ALU_CMP, 1, RAX, (int32_t)(hi - lo));
            }
            x_jcc(jump_if_true ? CC_BE : CC_A, target);
            return;
        }
    }
    if (cond->kind == N_BINARY && cond->op == T_ANDAND) {
        if (!jump_if_true) {
            gen_cond_jump(cg, cond->lhs, target, false);
            gen_cond_jump(cg, cond->rhs, target, false);
        } else {
            int l_skip = x_label();
            gen_cond_jump(cg, cond->lhs, l_skip, false);
            gen_cond_jump(cg, cond->rhs, target, true);
            x_bind(l_skip);
        }
        return;
    }
    if (cond->kind == N_BINARY && cond->op == T_OROR) {
        if (jump_if_true) {
            gen_cond_jump(cg, cond->lhs, target, true);
            gen_cond_jump(cg, cond->rhs, target, true);
        } else {
            int l_true = x_label();
            gen_cond_jump(cg, cond->lhs, l_true, true);
            gen_cond_jump(cg, cond->rhs, target, false);
            x_bind(l_true);
        }
        return;
    }
    if (cond->kind == N_BINARY && cond->lhs->type == &ty_str &&
        (cond->op == T_EQ || cond->op == T_NE)) {
        Node *dyn = NULL, *lit = NULL;
        if (cond->rhs->kind == N_STR && cond->rhs->str_len <= 8)      { dyn = cond->lhs; lit = cond->rhs; }
        else if (cond->lhs->kind == N_STR && cond->lhs->str_len <= 8) { dyn = cond->rhs; lit = cond->lhs; }
        if (dyn && lit) {
            gen_expr(cg, dyn); // RAX = ptr, RDX = len
            x_mov_rr(1, R10, RAX);
            x_mov_rr(1, R11, RDX);
            bool want_eq = (cond->op == T_EQ) ? jump_if_true : !jump_if_true;
            emit_str_lit_cmp_jump(R10, R11, lit->str, lit->str_len, target, want_eq, false);
            return;
        }
    }
    if (cond->kind == N_BINARY && cond->lhs->type->kind == TY_FLOAT &&
        (cond->op == T_LT || cond->op == T_LE || cond->op == T_GT || cond->op == T_GE)) {
        uint64_t fbits = 0;
        bool rhs_xmm = is_direct_xmm_reg(cond->rhs);
        bool rhs_const = is_direct_xmm_const(cond->rhs, &fbits);
        int rhs_hoisted = rhs_const ? find_hoisted_fconst(cg, fbits) : -1;
        bool rhs_const_gt = (cond->op == T_GT || cond->op == T_GE) && rhs_const;
        if (can_eval_xmm(cg, cond->lhs, 0) &&
            (rhs_xmm || rhs_hoisted >= 0 || rhs_const_gt || can_eval_xmm(cg, cond->rhs, 1))) {
            int lx = 0;
            if (is_direct_xmm_reg(cond->lhs)) {
                lx = cond->lhs->sym->xmm_reg;
            } else {
                gen_float_xmm(cg, cond->lhs, 0);
            }
            if (rhs_xmm || rhs_hoisted >= 0) {
                int rx = rhs_xmm ? cond->rhs->sym->xmm_reg : rhs_hoisted;
                if (cond->op == T_GT) {
                    x_ucomisd(lx, rx);
                    x_jcc(jump_if_true ? CC_A : CC_BE, target);
                } else if (cond->op == T_GE) {
                    x_ucomisd(lx, rx);
                    x_jcc(jump_if_true ? CC_AE : CC_B, target);
                } else if (cond->op == T_LT) {
                    x_ucomisd(rx, lx);
                    x_jcc(jump_if_true ? CC_A : CC_BE, target);
                } else { // T_LE
                    x_ucomisd(rx, lx);
                    x_jcc(jump_if_true ? CC_AE : CC_B, target);
                }
                return;
            }
            if (rhs_const_gt) {
                x_ucomisd_rip(lx, SEC_RDATA, add_f64_const(cg, fbits));
                if (cond->op == T_GT) x_jcc(jump_if_true ? CC_A : CC_BE, target);
                else                  x_jcc(jump_if_true ? CC_AE : CC_B, target);
                return;
            }
            gen_float_xmm(cg, cond->rhs, 1);
            if (cond->op == T_GT) {
                x_ucomisd(lx, 1);
                x_jcc(jump_if_true ? CC_A : CC_BE, target);
            } else if (cond->op == T_GE) {
                x_ucomisd(lx, 1);
                x_jcc(jump_if_true ? CC_AE : CC_B, target);
            } else if (cond->op == T_LT) {
                x_ucomisd(1, lx);
                x_jcc(jump_if_true ? CC_A : CC_BE, target);
            } else { // T_LE
                x_ucomisd(1, lx);
                x_jcc(jump_if_true ? CC_AE : CC_B, target);
            }
            return;
        }
    }
    if (cond->kind == N_BINARY && cond->lhs->type->kind != TY_FLOAT &&
        cond->lhs->type != &ty_str &&
        (cond->op == T_EQ || cond->op == T_NE || cond->op == T_LT ||
         cond->op == T_LE || cond->op == T_GT || cond->op == T_GE)) {
        int cc = CC_E;
        bool s = cond->lhs->type->is_signed;
        switch (cond->op) {
        case T_EQ: cc = CC_E; break;
        case T_NE: cc = CC_NE; break;
        case T_LT: cc = s ? CC_L  : CC_B;  break;
        case T_LE: cc = s ? CC_LE : CC_BE; break;
        case T_GT: cc = s ? CC_G  : CC_A;  break;
        case T_GE: cc = s ? CC_GE : CC_AE; break;
        default: break;
        }
        if (!jump_if_true) cc ^= 1;

        int32_t imm32 = 0;
        bool lhs_in_reg = (cond->lhs->kind == N_IDENT && !cond->lhs->implicit_slice &&
                           !cond->lhs->sym->is_const_alias && cond->lhs->sym->hw_reg >= 0);
        bool rhs_in_reg = (cond->rhs->kind == N_IDENT && !cond->rhs->implicit_slice &&
                           !cond->rhs->sym->is_const_alias && cond->rhs->sym->hw_reg >= 0);
        Symbol *lhs_orig = (lhs_in_reg && cond->lhs->sym->alias_of) ? cond->lhs->sym->alias_of : (lhs_in_reg ? cond->lhs->sym : NULL);
        Symbol *rhs_orig = (rhs_in_reg && cond->rhs->sym->alias_of) ? cond->rhs->sym->alias_of : (rhs_in_reg ? cond->rhs->sym : NULL);

        MemOp lmop, rmop;
        bool lhs_mem = (!lhs_in_reg && match_fast_mem_op(cg, cond->lhs, &lmop) && lmop.size == 8);
        bool rhs_mem = (!rhs_in_reg && match_fast_mem_op(cg, cond->rhs, &rmop) && rmop.size == 8);

        if (lhs_in_reg && fits_imm32(cond->rhs, &imm32)) {
            if (imm32 == 0) x_test_rr(1, cond->lhs->sym->hw_reg, cond->lhs->sym->hw_reg);
            else            x_alu_ri(ALU_CMP, 1, cond->lhs->sym->hw_reg, imm32);
        } else if (lhs_in_reg && rhs_in_reg) {
            x_alu_rr(ALU_CMP, 1, cond->lhs->sym->hw_reg, cond->rhs->sym->hw_reg);
        } else if (lhs_in_reg && rhs_mem && mem_op_independent_of(rmop, cond->lhs)) {
            if (rmop.is_sib) x_alu_rm_sib_disp(ALU_CMP, 1, cond->lhs->sym->hw_reg, rmop.base, rmop.index, rmop.scale, rmop.disp);
            else             x_alu_rm(ALU_CMP, 1, cond->lhs->sym->hw_reg, rmop.base, rmop.disp);
        } else if (rhs_in_reg && lhs_mem && mem_op_independent_of(lmop, cond->rhs)) {
            if (lmop.is_sib) x_alu_mr_sib_disp(ALU_CMP, 1, lmop.base, lmop.index, lmop.scale, lmop.disp, cond->rhs->sym->hw_reg);
            else             x_alu_mr(ALU_CMP, 1, lmop.base, lmop.disp, cond->rhs->sym->hw_reg);
        } else if (lhs_mem && fits_imm32(cond->rhs, &imm32)) {
            if (lmop.is_sib) x_alu_mi_sib_disp(ALU_CMP, 1, lmop.base, lmop.index, lmop.scale, lmop.disp, imm32);
            else             x_alu_mi(ALU_CMP, 1, lmop.base, lmop.disp, imm32);
        } else if (lhs_mem && rhs_mem && mem_op_independent_of(rmop, cond->lhs)) {
            if (lmop.is_sib) x_load_sib_disp_sized(RAX, lmop.base, lmop.index, lmop.scale, lmop.disp, 8, lmop.is_signed);
            else             x_load_sized(RAX, lmop.base, lmop.disp, 8, lmop.is_signed);
            if (rmop.is_sib) x_alu_rm_sib_disp(ALU_CMP, 1, RAX, rmop.base, rmop.index, rmop.scale, rmop.disp);
            else             x_alu_rm(ALU_CMP, 1, RAX, rmop.base, rmop.disp);
        } else if (lhs_in_reg && is_simple_expr(cond->rhs)) {
            gen_simple_into_reg(cond->rhs, RCX);
            x_alu_rr(ALU_CMP, 1, cond->lhs->sym->hw_reg, RCX);
        } else if (lhs_in_reg && is_call_free_expr(cond->rhs, cg->release) &&
                   !node_modifies_or_addrs_sym(cond->rhs, cond->lhs->sym) &&
                   !node_modifies_or_addrs_sym(cond->rhs, lhs_orig)) {
            gen_expr(cg, cond->rhs);
            x_alu_rr(ALU_CMP, 1, cond->lhs->sym->hw_reg, RAX);
        } else if (rhs_in_reg && is_call_free_expr(cond->lhs, cg->release) &&
                   !node_modifies_or_addrs_sym(cond->lhs, cond->rhs->sym) &&
                   !node_modifies_or_addrs_sym(cond->lhs, rhs_orig)) {
            gen_expr(cg, cond->lhs);
            x_alu_rr(ALU_CMP, 1, RAX, cond->rhs->sym->hw_reg);
        } else if (fits_imm32(cond->rhs, &imm32)) {
            gen_expr(cg, cond->lhs);
            if (imm32 == 0) x_test_rr(1, RAX, RAX);
            else            x_alu_ri(ALU_CMP, 1, RAX, imm32);
        } else if (is_simple_expr(cond->rhs)) {
            gen_expr(cg, cond->lhs);
            gen_simple_into_reg(cond->rhs, RCX);
            x_alu_rr(ALU_CMP, 1, RAX, RCX);
        } else if (is_simple_expr(cond->lhs) && is_call_free_expr(cond->rhs, cg->release)) {
            gen_expr(cg, cond->rhs);
            gen_simple_into_reg(cond->lhs, RCX);
            x_alu_rr(ALU_CMP, 1, RCX, RAX);
        } else if (is_call_free_expr(cond->rhs, cg->release) && cg->scratch_depth < 4) {
            gen_expr(cg, cond->lhs);
            int sreg = R8 + cg->scratch_depth++;
            x_mov_rr(1, sreg, RAX);
            gen_expr(cg, cond->rhs);
            cg->scratch_depth--;
            x_alu_rr(ALU_CMP, 1, sreg, RAX);
        } else {
            gen_expr(cg, cond->lhs);
            int slot = push_temp(cg);
            gen_expr(cg, cond->rhs);
            x_mov_rr(1, RCX, RAX);
            pop_temp(cg, slot, RAX);
            x_alu_rr(ALU_CMP, 1, RAX, RCX);
        }
        x_jcc(cc, target);
        return;
    }

    if (cond->kind == N_IDENT && !cond->implicit_slice && cond->sym->hw_reg >= 0) {
        x_test_rr(0, cond->sym->hw_reg, cond->sym->hw_reg);
        x_jcc(jump_if_true ? CC_NE : CC_E, target);
        return;
    }

    gen_expr(cg, cond);
    x_test_rr(0, RAX, RAX);
    x_jcc(jump_if_true ? CC_NE : CC_E, target);
}

static bool match_unroll_mem_term(Node *t, Symbol *idx_sym, Node **out_mem,
                                  int64_t *out_mul, int *out_shift) {
    if (!t || !t->type || t->type->kind != TY_INT || t->type->size != 8) return false;
    Node *mem = NULL;
    int64_t mul = 1;
    int sh = 0;
    if (t->kind == N_INDEX) {
        mem = t;
    } else if (t->kind == N_BINARY && (t->op == T_STAR || t->op == T_STARW)) {
        int32_t imm = 0;
        if (t->lhs && t->lhs->kind == N_INDEX && fits_imm32(t->rhs, &imm)) {
            mem = t->lhs;
            mul = imm;
        } else if (t->rhs && t->rhs->kind == N_INDEX && fits_imm32(t->lhs, &imm)) {
            mem = t->rhs;
            mul = imm;
        } else {
            return false;
        }
    } else if (t->kind == N_BINARY && t->op == T_SHL && t->lhs && t->lhs->kind == N_INDEX &&
               t->rhs && t->rhs->is_const && t->rhs->cval >= 0 && t->rhs->cval < 64) {
        mem = t->lhs;
        sh = (int)t->rhs->cval;
    } else {
        return false;
    }

    if (!mem || !mem->type || mem->type->kind != TY_INT || mem->type->size != 8) return false;
    if (!mem->lhs || mem->lhs->kind != N_IDENT || mem->lhs->implicit_slice || !mem->lhs->sym) return false;
    if (mem->lhs->sym == idx_sym || mem->lhs->sym == idx_sym->alias_of) return false;
    if (!mem->rhs || mem->rhs->kind != N_IDENT || mem->rhs->implicit_slice || mem->rhs->sym != idx_sym) {
        return false;
    }

    *out_mem = mem;
    *out_mul = mul;
    *out_shift = sh;
    return true;
}

typedef struct {
    Node *inv[8];
    int inv_sign[8];
    int inv_count;
    Node *mem;
    bool mem_neg;
    int64_t mem_mul;
    int mem_shift;
    bool has_mem;
} UnrollPlan;

static bool collect_unroll_terms(Node *t, int sign, Symbol *idx_sym, Symbol *acc_sym, UnrollPlan *p) {
    if (!t || !t->type || t->type->kind != TY_INT || t->type->size != 8) return false;
    if (t->kind == N_BINARY &&
        (t->op == T_PLUS || t->op == T_PLUSW || t->op == T_MINUS || t->op == T_MINUSW)) {
        int rsign = (t->op == T_PLUS || t->op == T_PLUSW) ? sign : -sign;
        return collect_unroll_terms(t->lhs, sign, idx_sym, acc_sym, p) &&
               collect_unroll_terms(t->rhs, rsign, idx_sym, acc_sym, p);
    }

    Node *mem = NULL;
    int64_t mul = 1;
    int sh = 0;
    if (match_unroll_mem_term(t, idx_sym, &mem, &mul, &sh)) {
        if (p->has_mem) return false;
        p->mem = mem;
        p->mem_neg = (sign < 0);
        p->mem_mul = mul;
        p->mem_shift = sh;
        p->has_mem = true;
        return true;
    }

    Symbol *idx_orig = idx_sym->alias_of ? idx_sym->alias_of : idx_sym;
    Symbol *acc_orig = acc_sym->alias_of ? acc_sym->alias_of : acc_sym;
    if (p->inv_count >= 8 || !is_call_free_expr(t, true) ||
        node_reads_sym(t, idx_sym) || node_reads_sym(t, idx_orig) ||
        node_reads_sym(t, acc_sym) || node_reads_sym(t, acc_orig) ||
        node_modifies_or_addrs_sym(t, idx_sym) || node_modifies_or_addrs_sym(t, idx_orig) ||
        node_modifies_or_addrs_sym(t, acc_sym) || node_modifies_or_addrs_sym(t, acc_orig)) {
        return false;
    }
    p->inv[p->inv_count] = t;
    p->inv_sign[p->inv_count] = sign;
    p->inv_count++;
    return true;
}

// Emits a SIMD vectorized inner loop (AVX2 16x i64/iter with runtime CPUID check,
// SSE2 8x i64/iter fallback) for `--release` forward unit-step range loops whose body
// is `acc += ... + base[i] * C`. Loop-invariant terms are hoisted completely outside
// the inner loop. Always leaves remaining 0..15/0..7 elements for the scalar loop.
static bool try_gen_unrolled_slice_sum_loop(CG *cg, Node *n, bool hi_imm, int32_t end_imm,
                                            int fixed_end_reg, int32_t end_disp,
                                            int l_cond, int l_brk) {
    if (!cg->release || !n->sym || n->sym->is_const_alias || n->sym->hw_reg < 0) return false;
    if (!n->type || n->type->kind != TY_INT || n->type->size != 8) return false;
    if (!n->body || n->body->kind != N_BLOCK || n->body->list.len != 1) return false;

    Node *stmt = n->body->list.items[0];
    if (!stmt || stmt->kind != N_ASSIGN || stmt->lhs) return false;
    Symbol *acc_sym = stmt->sym;
    if (!acc_sym || acc_sym->is_const_alias || acc_sym->hw_reg < 0 ||
        !acc_sym->type || acc_sym->type->kind != TY_INT || acc_sym->type->size != 8) {
        return false;
    }

    Symbol *idx_sym = n->sym;
    if (acc_sym == idx_sym || acc_sym == idx_sym->alias_of || acc_sym->hw_reg == idx_sym->hw_reg) {
        return false;
    }

    Node *rhs = NULL;
    if (stmt->op == T_PLUS_ASSIGN) {
        rhs = stmt->rhs;
    } else if (stmt->op == T_ASSIGN && stmt->rhs && stmt->rhs->kind == N_BINARY &&
               (stmt->rhs->op == T_PLUS || stmt->rhs->op == T_PLUSW) &&
               stmt->rhs->lhs && stmt->rhs->lhs->kind == N_IDENT &&
               !stmt->rhs->lhs->implicit_slice && stmt->rhs->lhs->sym == acc_sym) {
        rhs = stmt->rhs->rhs;
    } else {
        return false;
    }

    UnrollPlan p = {0};
    if (!collect_unroll_terms(rhs, 1, idx_sym, acc_sym, &p) || !p.has_mem) return false;

    Symbol *base_sym = p.mem->lhs->sym;
    if (base_sym == acc_sym || base_sym == acc_sym->alias_of ||
        base_sym == idx_sym || base_sym == idx_sym->alias_of) {
        return false;
    }
    Type *bt = base_sym->type;
    if (bt->kind != TY_SLICE && bt->kind != TY_PTR &&
        !(bt->kind == TY_ARRAY && is_range_loop_in_bounds(cg, p.mem->lhs, p.mem->rhs))) {
        return false;
    }

    int r_i = idx_sym->hw_reg;
    int r_acc = acc_sym->hw_reg;

    if (hi_imm)                  x_mov_ri(R11, (uint64_t)(int64_t)end_imm);
    else if (fixed_end_reg >= 0) x_mov_rr(1, R11, fixed_end_reg);
    else                         x_load(R11, RBP, end_disp);

    x_alu_rr(ALU_SUB, 1, R11, r_i); // R11 = trip_count
    x_alu_ri(ALU_CMP, 1, R11, 8);
    x_jcc(CC_B, l_cond);

    // Load base pointer into breg, then compute R9 = &base[r_i].
    int breg = R9;
    if ((bt->kind == TY_SLICE || bt->kind == TY_PTR) && base_sym->hw_reg >= 0) {
        breg = base_sym->hw_reg;
    } else if (bt->kind == TY_SLICE) {
        x_load(R9, RBP, slot_disp(base_sym->slot));
    } else if (bt->kind == TY_ARRAY) {
        if (base_sym->is_global)             x_lea_rip(R9, SEC_DATA, base_sym->data_off);
        else if (base_sym->kind == SYM_PARAM) x_load(R9, RBP, slot_disp(base_sym->slot));
        else                                 x_lea(R9, RBP, slot_disp(base_sym->slot));
    } else {
        load_var(base_sym, R9);
    }
    x_lea_sib(R9, breg, r_i, 8);

    int l_sse2 = x_label();
    int l_vec_done = x_label();

    // Runtime CPUID dispatch: AVX2 16x i64/iter (128 bytes/iter) vs SSE2 8x i64/iter (64 bytes/iter).
    x_test_rip8(SEC_DATA, cg->avx2_flag_off, 1);
    x_jcc(CC_E, l_sse2);
    x_mov_rr(1, R10, R11);
    x_shift_imm(5, 1, R10, 4); // R10 = trip_count / 16
    x_test_rr(1, R10, R10);
    x_jcc(CC_E, l_sse2);

    x_vpxor_y(0, 0, 0);
    x_vpxor_y(1, 1, 1);
    x_vpxor_y(2, 2, 2);
    x_vpxor_y(3, 3, 3);
    int l_avx2 = x_label();
    x_align_loop(16);
    x_bind(l_avx2);
    x_vpaddq_ym(0, 0, R9, 0);
    x_vpaddq_ym(1, 1, R9, 32);
    x_vpaddq_ym(2, 2, R9, 64);
    x_vpaddq_ym(3, 3, R9, 96);
    x_alu_ri(ALU_ADD, 1, R9, 128);
    x_alu_ri(ALU_SUB, 1, R10, 1);
    x_jcc(CC_NE, l_avx2);

    x_vpaddq_y(0, 0, 1);
    x_vpaddq_y(2, 2, 3);
    x_vpaddq_y(0, 0, 2);
    x_vextracti128(1, 0, 1);
    x_paddq(0, 1);
    x_pshufd(1, 0, 0xEE);
    x_paddq(0, 1);
    x_movq_gpr_xmm(RAX, 0);
    x_vzeroupper();
    x_mov_rr(1, R10, R11);
    x_alu_ri(ALU_AND, 1, R10, -16); // R10 = processed elements
    x_alu_rr(ALU_ADD, 1, r_i, R10);
    x_jmp(l_vec_done);

    // SSE2 fallback: 8x i64/iter (64 bytes/iter) using volatile XMM0..XMM5.
    x_bind(l_sse2);
    x_mov_rr(1, R10, R11);
    x_shift_imm(5, 1, R10, 3); // R10 = trip_count / 8
    x_pxor(0, 0);
    x_pxor(1, 1);
    x_pxor(2, 2);
    x_pxor(3, 3);
    int l_sse2_loop = x_label();
    x_align_loop(16);
    x_bind(l_sse2_loop);
    x_movdqu_load(4, R9, 0);
    x_paddq(0, 4);
    x_movdqu_load(5, R9, 16);
    x_paddq(1, 5);
    x_movdqu_load(4, R9, 32);
    x_paddq(2, 4);
    x_movdqu_load(5, R9, 48);
    x_paddq(3, 5);
    x_alu_ri(ALU_ADD, 1, R9, 64);
    x_alu_ri(ALU_SUB, 1, R10, 1);
    x_jcc(CC_NE, l_sse2_loop);

    x_paddq(0, 1);
    x_paddq(2, 3);
    x_paddq(0, 2);
    x_pshufd(1, 0, 0xEE);
    x_paddq(0, 1);
    x_movq_gpr_xmm(RAX, 0);
    x_mov_rr(1, R10, R11);
    x_alu_ri(ALU_AND, 1, R10, -8); // R10 = processed elements
    x_alu_rr(ALU_ADD, 1, r_i, R10);

    x_bind(l_vec_done);
    if (p.mem_shift > 0) {
        x_shift_imm(4, 1, RAX, (uint8_t)p.mem_shift);
    } else if (p.mem_mul != 1) {
        if (p.mem_mul > 0 && (p.mem_mul & (p.mem_mul - 1)) == 0) {
            int k = 0;
            while ((1LL << k) < p.mem_mul) k++;
            x_shift_imm(4, 1, RAX, (uint8_t)k);
        } else {
            x_imul_rri(1, RAX, RAX, (int32_t)p.mem_mul);
        }
    }
    x_alu_rr(p.mem_neg ? ALU_SUB : ALU_ADD, 1, r_acc, RAX);

    // Add hoisted loop-invariant term ONCE: `r_acc += inv * vec_elems`.
    if (p.inv_count > 0) {
        x_push(R10);
        gen_expr(cg, p.inv[0]);
        if (p.inv_sign[0] < 0) x_f7(3, 1, RAX);
        for (int k = 1; k < p.inv_count; k++) {
            int sreg = R8;
            x_mov_rr(1, sreg, RAX);
            cg->scratch_depth++;
            gen_expr(cg, p.inv[k]);
            cg->scratch_depth--;
            if (p.inv_sign[k] < 0) x_alu_rr(ALU_SUB, 1, sreg, RAX);
            else                   x_alu_rr(ALU_ADD, 1, sreg, RAX);
            x_mov_rr(1, RAX, sreg);
        }
        x_pop(R10);
        x_imul_rr(1, RAX, R10);
        x_alu_rr(ALU_ADD, 1, r_acc, RAX);
    }

    if (hi_imm)                  x_alu_ri(ALU_CMP, 1, r_i, end_imm);
    else if (fixed_end_reg >= 0) x_alu_rr(ALU_CMP, 1, r_i, fixed_end_reg);
    else                         x_alu_rm(ALU_CMP, 1, r_i, RBP, end_disp);
    x_jcc(CC_E, l_brk);
    return true;
}

// ---------------------------------------------------------------------------
// Unified SSE2/AVX2 Arithmetic & Inlined-Function Reduction Loop Vectorizer
// ---------------------------------------------------------------------------

typedef enum {
    VK_IND,      // induction variable vector [i, i+1, ...]
    VK_CONST,    // 64-bit constant cval
    VK_INV,      // loop-invariant scalar AST Node* expr
    VK_ADD, VK_SUB, VK_AND, VK_OR, VK_XOR,
    VK_SHL,      // lhs << cval
    VK_SRL,      // logical lhs >> cval
    VK_MIN_S64,  // signed 64-bit min(lhs, rhs)
    VK_MAX_S64,  // signed 64-bit max(lhs, rhs)
    VK_MIN_U15,  // fast 1-insn min when both proven in [0, 32767]
    VK_MAX_U15   // fast 1-insn max when both proven in [0, 32767]
} VKind;

typedef struct {
    VKind kind;
    int lhs, rhs;
    int64_t cval;
    Node *inv_node;
    bool nonneg;
    uint64_t max_val;
    int use_count;
} VNode;

typedef struct {
    Symbol *sym;
    int vid;     // >= 0: bound to VGraph node; -2: bound to accumulator `acc`
} VBinding;

typedef struct {
    VNode nodes[64];
    int n_nodes;
    VBinding binds[32];
    int n_binds;
    Symbol *idx_sym;
    Symbol *acc_sym;
    bool idx_nonneg;
    bool has_s64_minmax;
} VGraph;

static int vg_add(VGraph *g, VKind kind, int lhs, int rhs, int64_t cval, Node *inv_node) {
    // Deduplicate constants & induction variable.
    if (kind == VK_IND) {
        for (int i = 0; i < g->n_nodes; i++) {
            if (g->nodes[i].kind == VK_IND) return i;
        }
    } else if (kind == VK_CONST) {
        for (int i = 0; i < g->n_nodes; i++) {
            if (g->nodes[i].kind == VK_CONST && g->nodes[i].cval == cval) return i;
        }
    }
    if (g->n_nodes >= 64) return -1;
    VNode vn = {0};
    vn.kind = kind;
    vn.lhs = lhs;
    vn.rhs = rhs;
    vn.cval = cval;
    vn.inv_node = inv_node;
    vn.max_val = UINT64_MAX;
    if (kind == VK_IND) {
        vn.nonneg = g->idx_nonneg;
    } else if (kind == VK_CONST) {
        vn.nonneg = (cval >= 0);
        if (cval >= 0) vn.max_val = (uint64_t)cval;
    } else if (kind == VK_AND) {
        if (g->nodes[lhs].nonneg || g->nodes[rhs].nonneg) {
            vn.nonneg = true;
            uint64_t ma = g->nodes[lhs].nonneg ? g->nodes[lhs].max_val : UINT64_MAX;
            uint64_t mb = g->nodes[rhs].nonneg ? g->nodes[rhs].max_val : UINT64_MAX;
            vn.max_val = ma < mb ? ma : mb;
        }
    } else if (kind == VK_SRL) {
        vn.nonneg = true;
        if (g->nodes[lhs].nonneg) vn.max_val = g->nodes[lhs].max_val >> cval;
    } else if (kind == VK_MIN_S64 || kind == VK_MAX_S64) {
        bool u15 = g->nodes[lhs].nonneg && g->nodes[rhs].nonneg &&
                   g->nodes[lhs].max_val <= 32767 && g->nodes[rhs].max_val <= 32767;
        if (u15) {
            vn.kind = (kind == VK_MIN_S64) ? VK_MIN_U15 : VK_MAX_U15;
            vn.nonneg = true;
            uint64_t ma = g->nodes[lhs].max_val, mb = g->nodes[rhs].max_val;
            vn.max_val = (kind == VK_MIN_S64) ? (ma < mb ? ma : mb) : (ma > mb ? ma : mb);
        } else {
            g->has_s64_minmax = true;
        }
    }
    int id = g->n_nodes++;
    g->nodes[id] = vn;
    return id;
}

static int vg_lookup(VGraph *g, Symbol *s) {
    for (int i = g->n_binds - 1; i >= 0; i--) {
        if (g->binds[i].sym == s) return g->binds[i].vid;
    }
    return -1;
}

static bool vg_bind(VGraph *g, Symbol *s, int vid) {
    if (g->n_binds >= 32) return false;
    g->binds[g->n_binds].sym = s;
    g->binds[g->n_binds].vid = vid;
    g->n_binds++;
    return true;
}

static int vg_lower_expr(CG *cg, VGraph *g, Node *n, int depth);

// Lowers a branchless clamp/min/max function body (`if x < lo { return lo } ... return x`)
// into `VK_MIN_S64` / `VK_MAX_S64` nodes (auto-upgraded to `U15` when range fits [0, 32767]).
static int vg_lower_clamp_chain(CG *cg, VGraph *g, Node *body, int depth) {
    if (!body || body->kind != N_BLOCK || body->list.len < 2 || body->list.len > 3) return -1;
    Node *last = body->list.items[body->list.len - 1];
    if (!last || last->kind != N_RETURN || !last->lhs) return -1;
    int cur = vg_lower_expr(cg, g, last->lhs, depth);
    if (cur < 0) return -1;

    // Extract 1 or 2 `if x < lo { return lo }` / `if x > hi { return hi }` guards.
    typedef struct { TokKind op; int lhs_id; int val_id; } Guard;
    Guard guards[2];
    int ng = body->list.len - 1;
    for (int i = 0; i < ng; i++) {
        Node *st = body->list.items[i];
        if (!st || st->kind != N_IF || st->els || !st->body || st->body->kind != N_BLOCK ||
            st->body->list.len != 1) return -1;
        Node *ret = st->body->list.items[0];
        if (!ret || ret->kind != N_RETURN || !ret->lhs) return -1;
        Node *cond = st->cond;
        if (!cond || cond->kind != N_BINARY || !cond->lhs || !cond->rhs ||
            !cond->lhs->type || cond->lhs->type->kind != TY_INT || cond->lhs->type->size != 8 ||
            !cond->lhs->type->is_signed) return -1;
        if (cond->op != T_LT && cond->op != T_LE && cond->op != T_GT && cond->op != T_GE) return -1;
        int lid = vg_lower_expr(cg, g, cond->lhs, depth);
        int rid = vg_lower_expr(cg, g, cond->rhs, depth);
        int vid = vg_lower_expr(cg, g, ret->lhs, depth);
        if (lid < 0 || rid < 0 || vid < 0 || lid != cur || rid != vid) return -1;
        guards[i] = (Guard){cond->op, lid, vid};
    }

    if (ng == 1) {
        if (guards[0].op == T_LT || guards[0].op == T_LE) return vg_add(g, VK_MAX_S64, cur, guards[0].val_id, 0, NULL);
        return vg_add(g, VK_MIN_S64, cur, guards[0].val_id, 0, NULL);
    }
    // Two-guard clamp: require opposite directions and constant bounds with lo <= hi.
    bool g0_lo = (guards[0].op == T_LT || guards[0].op == T_LE);
    bool g1_lo = (guards[1].op == T_LT || guards[1].op == T_LE);
    if (g0_lo == g1_lo) return -1;
    int lo_id = g0_lo ? guards[0].val_id : guards[1].val_id;
    int hi_id = g0_lo ? guards[1].val_id : guards[0].val_id;
    if (g->nodes[lo_id].kind != VK_CONST || g->nodes[hi_id].kind != VK_CONST) return -1;
    if (g->nodes[lo_id].cval > g->nodes[hi_id].cval) return -1;
    int t = vg_add(g, VK_MIN_S64, cur, hi_id, 0, NULL);
    if (t < 0) return -1;
    return vg_add(g, VK_MAX_S64, t, lo_id, 0, NULL);
}

static int vg_lower_expr(CG *cg, VGraph *g, Node *n, int depth) {
    if (!n || depth > 4 || !n->type || n->type->kind != TY_INT || n->type->size != 8) return -1;
    if (n->is_const) {
        return vg_add(g, VK_CONST, -1, -1, (int64_t)n->cval, NULL);
    }
    switch (n->kind) {
    case N_INT:
        return vg_add(g, VK_CONST, -1, -1, (int64_t)n->cval, NULL);
    case N_IDENT: {
        if (n->implicit_slice || !n->sym) return -1;
        if (n->sym->is_const_alias) {
            return vg_add(g, VK_CONST, -1, -1, (int64_t)n->sym->cval, NULL);
        }
        int bound = vg_lookup(g, n->sym);
        if (bound >= 0) return bound;
        if (bound == -2) return -1; // unexpected acc inside sub-expression
        if (n->sym == g->idx_sym) return vg_add(g, VK_IND, -1, -1, 0, NULL);
        if (n->sym == g->acc_sym || (g->acc_sym->alias_of && n->sym == g->acc_sym->alias_of)) return -1;
        if (is_call_free_expr(n, true)) {
            return vg_add(g, VK_INV, -1, -1, 0, n);
        }
        return -1;
    }
    case N_BINARY: {
        int l = vg_lower_expr(cg, g, n->lhs, depth);
        if (l < 0) return -1;
        if (n->op == T_SHL && n->rhs && n->rhs->is_const && n->rhs->cval >= 0 && n->rhs->cval < 64) {
            if (n->rhs->cval == 0) return l;
            return vg_add(g, VK_SHL, l, -1, (int64_t)n->rhs->cval, NULL);
        }
        if (n->op == T_SHR && n->rhs && n->rhs->is_const && n->rhs->cval >= 0 && n->rhs->cval < 64 &&
            (!n->type->is_signed || g->nodes[l].nonneg)) {
            if (n->rhs->cval == 0) return l;
            return vg_add(g, VK_SRL, l, -1, (int64_t)n->rhs->cval, NULL);
        }
        if ((n->op == T_STAR || n->op == T_STARW) && n->rhs && n->rhs->is_const) {
            int64_t c = (int64_t)n->rhs->cval;
            if (c == 1) return l;
            if (c > 0 && (c & (c - 1)) == 0) {
                int k = 0;
                while ((1LL << k) < c) k++;
                return vg_add(g, VK_SHL, l, -1, k, NULL);
            }
            if (c == 3 || c == 5 || c == 9) {
                int sh = (c == 3) ? 1 : (c == 5) ? 2 : 3;
                int s = vg_add(g, VK_SHL, l, -1, sh, NULL);
                return s < 0 ? -1 : vg_add(g, VK_ADD, s, l, 0, NULL);
            }
            return -1;
        }
        if ((n->op == T_SLASH || n->op == T_PERCENT) && n->rhs && n->rhs->is_const) {
            int64_t c = (int64_t)n->rhs->cval;
            if (c > 0 && (c & (c - 1)) == 0 && (!n->type->is_signed || g->nodes[l].nonneg)) {
                if (c == 1) return (n->op == T_SLASH) ? l : vg_add(g, VK_CONST, -1, -1, 0, NULL);
                if (n->op == T_SLASH) {
                    int k = 0;
                    while ((1LL << k) < c) k++;
                    return vg_add(g, VK_SRL, l, -1, k, NULL);
                }
                int m = vg_add(g, VK_CONST, -1, -1, c - 1, NULL);
                return m < 0 ? -1 : vg_add(g, VK_AND, l, m, 0, NULL);
            }
            return -1;
        }
        int r = vg_lower_expr(cg, g, n->rhs, depth);
        if (r < 0) return -1;
        switch (n->op) {
        case T_PLUS:  case T_PLUSW:  return vg_add(g, VK_ADD, l, r, 0, NULL);
        case T_MINUS: case T_MINUSW: return vg_add(g, VK_SUB, l, r, 0, NULL);
        case T_AMP:   return vg_add(g, VK_AND, l, r, 0, NULL);
        case T_PIPE:  return vg_add(g, VK_OR,  l, r, 0, NULL);
        case T_CARET: return vg_add(g, VK_XOR, l, r, 0, NULL);
        default: return -1;
        }
    }
    case N_CALL: {
        if (depth >= 3 || !n->sym || n->sym->is_extern || !n->sym->decl || !n->sym->decl->body) return -1;
        Node *callee = n->sym->decl;
        if (callee->list.len != n->list.len) return -1;
        int arg_ids[8];
        if (n->list.len > 8) return -1;
        for (int i = 0; i < n->list.len; i++) {
            arg_ids[i] = vg_lower_expr(cg, g, n->list.items[i], depth + 1);
            if (arg_ids[i] < 0) return -1;
        }
        int saved_binds = g->n_binds;
        for (int i = 0; i < n->list.len; i++) {
            Symbol *ps = callee->list.items[i]->sym;
            if (!ps || node_modifies_or_addrs_sym(callee->body, ps)) { g->n_binds = saved_binds; return -1; }
            if (!vg_bind(g, ps, arg_ids[i])) { g->n_binds = saved_binds; return -1; }
        }
        int res = -1;
        if (callee->body->list.len == 1 && callee->body->list.items[0]->kind == N_RETURN &&
            callee->body->list.items[0]->lhs) {
            res = vg_lower_expr(cg, g, callee->body->list.items[0]->lhs, depth + 1);
        } else {
            res = vg_lower_clamp_chain(cg, g, callee->body, depth + 1);
        }
        g->n_binds = saved_binds;
        return res;
    }
    default:
        return -1;
    }
}

// Extracts `delta` from an additive chain containing `acc` exactly once (`acc + delta`).
static bool vg_extract_acc_delta(CG *cg, VGraph *g, Node *n, int depth, int *out_delta, bool *found_acc) {
    if (!n || !n->type || n->type->kind != TY_INT || n->type->size != 8) return false;
    if (n->kind == N_IDENT && !n->implicit_slice && n->sym) {
        if (n->sym == g->acc_sym || vg_lookup(g, n->sym) == -2) {
            if (*found_acc) return false;
            *found_acc = true;
            *out_delta = -1; // identity 0
            return true;
        }
    }
    if (n->kind == N_BINARY && (n->op == T_PLUS || n->op == T_PLUSW || n->op == T_MINUS || n->op == T_MINUSW)) {
        bool fl = false, fr = false;
        int dl = -1, dr = -1;
        if (vg_extract_acc_delta(cg, g, n->lhs, depth, &dl, &fl) && fl) {
            int rv = vg_lower_expr(cg, g, n->rhs, depth);
            if (rv < 0) return false;
            *found_acc = true;
            if (dl < 0) {
                if (n->op == T_PLUS || n->op == T_PLUSW) {
                    *out_delta = rv;
                } else {
                    int z = vg_add(g, VK_CONST, -1, -1, 0, NULL);
                    *out_delta = z < 0 ? -1 : vg_add(g, VK_SUB, z, rv, 0, NULL);
                }
            } else {
                *out_delta = vg_add(g, (n->op == T_PLUS || n->op == T_PLUSW) ? VK_ADD : VK_SUB, dl, rv, 0, NULL);
            }
            return *out_delta >= 0;
        }
        if ((n->op == T_PLUS || n->op == T_PLUSW) &&
            vg_extract_acc_delta(cg, g, n->rhs, depth, &dr, &fr) && fr) {
            int lv = vg_lower_expr(cg, g, n->lhs, depth);
            if (lv < 0) return false;
            *found_acc = true;
            *out_delta = (dr < 0) ? lv : vg_add(g, VK_ADD, lv, dr, 0, NULL);
            return *out_delta >= 0;
        }
    }
    return false;
}

static bool vg_lower_block_to_delta(CG *cg, VGraph *g, Node *body, int depth, int *out_delta, bool *out_neg) {
    if (!body || body->kind != N_BLOCK || body->list.len == 0 || body->list.len > 6) return false;
    int saved_binds = g->n_binds;
    for (int i = 0; i < body->list.len - 1; i++) {
        Node *st = body->list.items[i];
        if (!st || st->kind != N_VAR || !st->sym || !st->rhs) { g->n_binds = saved_binds; return false; }
        if (st->sym->addr_taken || node_modifies_or_addrs_sym(body, st->sym)) { g->n_binds = saved_binds; return false; }
        int vid = vg_lower_expr(cg, g, st->rhs, depth);
        if (vid < 0 || !vg_bind(g, st->sym, vid)) { g->n_binds = saved_binds; return false; }
    }
    Node *last = body->list.items[body->list.len - 1];
    if (depth == 0) {
        if (!last || last->kind != N_ASSIGN || last->lhs || last->sym != g->acc_sym) {
            g->n_binds = saved_binds;
            return false;
        }
        if (last->op == T_PLUS_ASSIGN || last->op == T_MINUS_ASSIGN) {
            int d = vg_lower_expr(cg, g, last->rhs, depth);
            g->n_binds = saved_binds;
            if (d < 0) return false;
            *out_delta = d;
            *out_neg = (last->op == T_MINUS_ASSIGN);
            return true;
        }
        if (last->op == T_ASSIGN) {
            // Direct `acc = acc + expr` or `acc = mix_step(acc, i)`.
            if (last->rhs && last->rhs->kind == N_CALL && last->rhs->sym &&
                !last->rhs->sym->is_extern && last->rhs->sym->decl && last->rhs->sym->decl->body) {
                Node *call = last->rhs;
                Node *callee = call->sym->decl;
                if (callee->list.len == call->list.len && call->list.len <= 8) {
                    int arg_ids[8];
                    bool ok = true;
                    for (int i = 0; i < call->list.len; i++) {
                        Node *a = call->list.items[i];
                        if (a->kind == N_IDENT && !a->implicit_slice && a->sym == g->acc_sym) {
                            arg_ids[i] = -2;
                        } else {
                            arg_ids[i] = vg_lower_expr(cg, g, a, depth + 1);
                            if (arg_ids[i] < 0) { ok = false; break; }
                        }
                    }
                    if (ok) {
                        int sb2 = g->n_binds;
                        for (int i = 0; i < call->list.len && ok; i++) {
                            Symbol *ps = callee->list.items[i]->sym;
                            if (!ps || node_modifies_or_addrs_sym(callee->body, ps) || !vg_bind(g, ps, arg_ids[i])) {
                                ok = false;
                            }
                        }
                        if (ok && vg_lower_block_to_delta(cg, g, callee->body, depth + 1, out_delta, out_neg)) {
                            g->n_binds = saved_binds;
                            return true;
                        }
                        g->n_binds = sb2;
                    }
                }
            }
            bool found = false;
            int d = -1;
            if (vg_extract_acc_delta(cg, g, last->rhs, depth, &d, &found) && found && d >= 0) {
                g->n_binds = saved_binds;
                *out_delta = d;
                *out_neg = false;
                return true;
            }
        }
        g->n_binds = saved_binds;
        return false;
    }
    // Inside inlined callee (`depth > 0`): last stmt must be `return acc + delta`.
    if (last && last->kind == N_RETURN && last->lhs) {
        bool found = false;
        int d = -1;
        if (vg_extract_acc_delta(cg, g, last->lhs, depth, &d, &found) && found && d >= 0) {
            g->n_binds = saved_binds;
            *out_delta = d;
            *out_neg = false;
            return true;
        }
    }
    g->n_binds = saved_binds;
    return false;
}

// Evaluates `VGraph` for one lane (`ind_reg` = 0 or 1) using `avx2` (256-bit YMM) or SSE2 (128-bit XMM),
// returning the register holding `root_id` (or -1 if dry_run ran out of temp regs).
static int vg_emit_lane(VGraph *g, int root_id, int ind_reg, const int const_reg[64],
                        int pool_start, bool avx2, bool dry_run) {
    int rem_uses[64];
    int reg_of[64];
    bool reg_busy[16] = {0};
    for (int i = 0; i < g->n_nodes; i++) {
        rem_uses[i] = g->nodes[i].use_count;
        reg_of[i] = -1;
    }
    for (int r = 0; r < pool_start; r++) reg_busy[r] = true;

    for (int i = 0; i <= root_id; i++) {
        VNode *vn = &g->nodes[i];
        if (vn->kind == VK_IND) { reg_of[i] = ind_reg; continue; }
        if (vn->kind == VK_CONST || vn->kind == VK_INV) { reg_of[i] = const_reg[i]; continue; }
        if (vn->use_count == 0 && i != root_id) continue;

        int lreg = (vn->lhs >= 0) ? reg_of[vn->lhs] : -1;
        int rreg = (vn->rhs >= 0) ? reg_of[vn->rhs] : -1;
        bool l_is_temp = (vn->lhs >= 0 && lreg >= pool_start);
        bool r_is_temp = (vn->rhs >= 0 && rreg >= pool_start);

        // Decrement operand use counts; can reuse a dying temp reg in-place!
        if (vn->lhs >= 0) rem_uses[vn->lhs]--;
        if (vn->rhs >= 0) rem_uses[vn->rhs]--;

        int dst = -1;
        if (l_is_temp && rem_uses[vn->lhs] == 0) {
            dst = lreg;
        } else {
            for (int r = pool_start; r < 16; r++) {
                if (!reg_busy[r]) { dst = r; break; }
            }
            if (dst < 0) return -1;
            reg_busy[dst] = true;
        }

        if (!dry_run) {
            if (avx2) {
                switch (vn->kind) {
                case VK_ADD:     x_vpaddq_y(dst, lreg, rreg); break;
                case VK_SUB:     x_vpsubq_y(dst, lreg, rreg); break;
                case VK_AND:     x_vpand_y(dst, lreg, rreg); break;
                case VK_OR:      x_vpor_y(dst, lreg, rreg); break;
                case VK_XOR:     x_vpxor_y(dst, lreg, rreg); break;
                case VK_SHL:     x_vpsllq_imm_y(dst, lreg, (uint8_t)vn->cval); break;
                case VK_SRL:     x_vpsrlq_imm_y(dst, lreg, (uint8_t)vn->cval); break;
                case VK_MIN_U15: x_vpminuw_y(dst, lreg, rreg); break;
                case VK_MAX_U15: x_vpmaxuw_y(dst, lreg, rreg); break;
                case VK_MIN_S64:
                case VK_MAX_S64: {
                    int mreg = -1;
                    for (int r = pool_start; r < 16; r++) {
                        if (!reg_busy[r] && r != dst && r != lreg && r != rreg) { mreg = r; break; }
                    }
                    if (mreg < 0) return -1;
                    x_vpcmpgtq_y(mreg, lreg, rreg); // all-1s where l > r
                    if (vn->kind == VK_MIN_S64) x_vpblendvb_y(dst, lreg, rreg, mreg);
                    else                        x_vpblendvb_y(dst, rreg, lreg, mreg);
                    break;
                }
                default: break;
                }
            } else {
                // SSE2 2-operand form: move lhs into dst if dst != lreg.
                if (dst != lreg) x_movdqa_rr(dst, lreg);
                switch (vn->kind) {
                case VK_ADD:     x_paddq(dst, rreg); break;
                case VK_SUB:     x_psubq(dst, rreg); break;
                case VK_AND:     x_pand(dst, rreg); break;
                case VK_OR:      x_por(dst, rreg); break;
                case VK_XOR:     x_pxor(dst, rreg); break;
                case VK_SHL:     x_psllq_imm(dst, (uint8_t)vn->cval); break;
                case VK_SRL:     x_psrlq_imm(dst, (uint8_t)vn->cval); break;
                case VK_MIN_U15: x_pminsw(dst, rreg); break;
                case VK_MAX_U15: x_pmaxsw(dst, rreg); break;
                default: return -1;
                }
            }
        } else if (avx2 && (vn->kind == VK_MIN_S64 || vn->kind == VK_MAX_S64)) {
            int mreg = -1;
            for (int r = pool_start; r < 16; r++) {
                if (!reg_busy[r] && r != dst && r != lreg && r != rreg) { mreg = r; break; }
            }
            if (mreg < 0) return -1;
        }

        if (l_is_temp && rem_uses[vn->lhs] == 0 && lreg != dst) reg_busy[lreg] = false;
        if (r_is_temp && rem_uses[vn->rhs] == 0 && rreg != dst) reg_busy[rreg] = false;
        reg_of[i] = dst;
    }
    return reg_of[root_id];
}

static bool try_gen_vec_arith_reduction_loop(CG *cg, Node *n, bool hi_imm, int32_t end_imm,
                                             int fixed_end_reg, int32_t end_disp,
                                             int l_cond, int l_brk) {
    if (!cg->release || !n->sym || n->sym->is_const_alias || n->sym->hw_reg < 0) return false;
    if (!n->type || n->type->kind != TY_INT || n->type->size != 8) return false;
    if (!n->body || n->body->kind != N_BLOCK || n->body->list.len == 0 || n->body->list.len > 6) return false;

    Node *last = n->body->list.items[n->body->list.len - 1];
    if (!last || last->kind != N_ASSIGN || last->lhs || !last->sym) return false;
    Symbol *acc_sym = last->sym;
    if (acc_sym->is_const_alias || acc_sym->hw_reg < 0 ||
        !acc_sym->type || acc_sym->type->kind != TY_INT || acc_sym->type->size != 8) {
        return false;
    }
    Symbol *idx_sym = n->sym;
    if (acc_sym == idx_sym || acc_sym == idx_sym->alias_of || acc_sym->hw_reg == idx_sym->hw_reg) return false;

    VGraph g = {0};
    g.idx_sym = idx_sym;
    g.acc_sym = acc_sym;
    g.idx_nonneg = idx_sym->known_nonneg;

    int root_id = -1;
    bool neg_acc = false;
    if (!vg_lower_block_to_delta(cg, &g, n->body, 0, &root_id, &neg_acc) || root_id < 0) {
        return false;
    }

    // Compute exact reference counts for all nodes reachable from `root_id`.
    bool reach[64] = {0};
    reach[root_id] = true;
    for (int i = root_id; i >= 0; i--) {
        if (!reach[i]) continue;
        int l = g.nodes[i].lhs, r = g.nodes[i].rhs;
        if (l >= 0) { reach[l] = true; g.nodes[l].use_count++; }
        if (r >= 0) { reach[r] = true; g.nodes[r].use_count++; }
    }

    // Assign hoisted constant/invariant registers starting at XMM/YMM 5.
    int const_reg[64];
    for (int i = 0; i < 64; i++) const_reg[i] = -1;
    int next_reg = 5;
    for (int i = 0; i <= root_id; i++) {
        if (!reach[i]) continue;
        if (g.nodes[i].kind == VK_CONST || g.nodes[i].kind == VK_INV) {
            if (next_reg >= 12) return false; // keep at least 4 temp regs (12..15)
            const_reg[i] = next_reg++;
        }
    }

    // Dry-run register allocation check for AVX2 (and SSE2 if no general 64-bit min/max).
    bool ok_avx2 = vg_emit_lane(&g, root_id, 0, const_reg, next_reg, true, true) >= 0;
    bool ok_sse2 = !g.has_s64_minmax && (vg_emit_lane(&g, root_id, 0, const_reg, next_reg, false, true) >= 0);
    if (!ok_avx2 && !ok_sse2) return false;

    int r_i = idx_sym->hw_reg;
    int r_acc = acc_sym->hw_reg;

    // R11 = trip_count = end - r_i.
    if (hi_imm)                  x_mov_ri(R11, (uint64_t)(int64_t)end_imm);
    else if (fixed_end_reg >= 0) x_mov_rr(1, R11, fixed_end_reg);
    else                         x_load(R11, RBP, end_disp);
    x_alu_rr(ALU_SUB, 1, R11, r_i);
    x_alu_ri(ALU_CMP, 1, R11, ok_sse2 ? 4 : 8);
    x_jcc(CC_B, l_cond);

    // Save non-volatile XMM6..XMM15 on stack around the vectorized loop (160 bytes, 16-byte aligned).
    x_alu_ri(ALU_SUB, 1, RSP, 160);
    for (int k = 0; k < 10; k++) {
        x_movups_store(RSP, k * 16, XMM6 + k);
    }

    int l_sse2 = x_label();
    int l_done = x_label();

    if (ok_avx2) {
        x_test_rip8(SEC_DATA, cg->avx2_flag_off, 1);
        x_jcc(CC_E, ok_sse2 ? l_sse2 : l_done);
        x_mov_rr(1, R10, R11);
        x_shift_imm(5, 1, R10, 3); // R10 = trip_count / 8 (2x unrolled 4-wide YMM)
        x_test_rr(1, R10, R10);
        x_jcc(CC_E, ok_sse2 ? l_sse2 : l_done);

        static const int64_t ramp4[4] = {0, 1, 2, 3};
        static const int64_t four1 = 4;
        static const int64_t eight1 = 8;
        uint32_t off_ramp4  = add_rdata_bytes(cg, ramp4, sizeof(ramp4), 8);
        uint32_t off_four1  = add_rdata_bytes(cg, &four1, 8, 8);
        uint32_t off_eight1 = add_rdata_bytes(cg, &eight1, 8, 8);

        // YMM0 = [i, i+1, i+2, i+3], YMM1 = [i+4..i+7], YMM2 = acc0 = 0, YMM3 = acc1 = 0, YMM4 = [8,8,8,8].
        x_movq_xmm_gpr(0, r_i);
        x_vpbroadcastq_y(0, 0);
        x_vmovdqu_rip_y(4, SEC_RDATA, off_ramp4);
        x_vpaddq_y(0, 0, 4);
        x_vpbroadcastq_rip_y(4, SEC_RDATA, off_four1);
        x_vpaddq_y(1, 0, 4);
        x_vpxor_y(2, 2, 2);
        x_vpxor_y(3, 3, 3);
        x_vpbroadcastq_rip_y(4, SEC_RDATA, off_eight1);

        // Load hoisted broadcast constants & invariants into YMM[5..next_reg-1].
        for (int i = 0; i <= root_id; i++) {
            if (const_reg[i] < 0) continue;
            if (g.nodes[i].kind == VK_CONST) {
                uint64_t v = (uint64_t)g.nodes[i].cval;
                uint32_t off = add_rdata_bytes(cg, &v, 8, 8);
                x_vpbroadcastq_rip_y(const_reg[i], SEC_RDATA, off);
            } else {
                x_push(R10);
                x_push(R11);
                gen_expr(cg, g.nodes[i].inv_node);
                x_pop(R11);
                x_pop(R10);
                x_movq_xmm_gpr(const_reg[i], RAX);
                x_vpbroadcastq_y(const_reg[i], const_reg[i]);
            }
        }

        int l_avx_loop = x_label();
        x_align_loop(16);
        x_bind(l_avx_loop);
        int res0 = vg_emit_lane(&g, root_id, 0, const_reg, next_reg, true, false);
        if (neg_acc) x_vpsubq_y(2, 2, res0);
        else         x_vpaddq_y(2, 2, res0);
        int res1 = vg_emit_lane(&g, root_id, 1, const_reg, next_reg, true, false);
        if (neg_acc) x_vpsubq_y(3, 3, res1);
        else         x_vpaddq_y(3, 3, res1);
        x_vpaddq_y(0, 0, 4);
        x_vpaddq_y(1, 1, 4);
        x_alu_ri(ALU_SUB, 1, R10, 1);
        x_jcc(CC_NE, l_avx_loop);

        x_vpaddq_y(2, 2, 3);
        x_vextracti128(3, 2, 1);
        x_paddq(2, 3);
        x_pshufd(3, 2, 0xEE);
        x_paddq(2, 3);
        x_movq_gpr_xmm(RAX, 2);
        x_vzeroupper();
        x_alu_rr(ALU_ADD, 1, r_acc, RAX);
        x_mov_rr(1, R10, R11);
        x_alu_ri(ALU_AND, 1, R10, -8);
        x_alu_rr(ALU_ADD, 1, r_i, R10);
        x_jmp(l_done);
    }

    if (ok_sse2) {
        x_bind(l_sse2);
        x_mov_rr(1, R10, R11);
        x_shift_imm(5, 1, R10, 2); // R10 = trip_count / 4 (2x unrolled 2-wide XMM)

        static const int64_t ramp2[2] = {0, 1};
        static const int64_t two2[2]  = {2, 2};
        static const int64_t four2[2] = {4, 4};
        uint32_t off_ramp2 = add_rdata_bytes(cg, ramp2, sizeof(ramp2), 8);
        uint32_t off_two2  = add_rdata_bytes(cg, two2,  sizeof(two2),  8);
        uint32_t off_four2 = add_rdata_bytes(cg, four2, sizeof(four2), 8);

        x_movq_xmm_gpr(0, r_i);
        x_punpcklqdq(0, 0);
        x_movdqu_rip(4, SEC_RDATA, off_ramp2);
        x_paddq(0, 4);
        x_movdqa_rr(1, 0);
        x_movdqu_rip(4, SEC_RDATA, off_two2);
        x_paddq(1, 4);
        x_pxor(2, 2);
        x_pxor(3, 3);
        x_movdqu_rip(4, SEC_RDATA, off_four2);

        for (int i = 0; i <= root_id; i++) {
            if (const_reg[i] < 0) continue;
            if (g.nodes[i].kind == VK_CONST) {
                int64_t pair[2] = {g.nodes[i].cval, g.nodes[i].cval};
                uint32_t off = add_rdata_bytes(cg, pair, sizeof(pair), 8);
                x_movdqu_rip(const_reg[i], SEC_RDATA, off);
            } else {
                x_push(R10);
                x_push(R11);
                gen_expr(cg, g.nodes[i].inv_node);
                x_pop(R11);
                x_pop(R10);
                x_movq_xmm_gpr(const_reg[i], RAX);
                x_punpcklqdq(const_reg[i], const_reg[i]);
            }
        }

        int l_sse_loop = x_label();
        x_align_loop(16);
        x_bind(l_sse_loop);
        int res0 = vg_emit_lane(&g, root_id, 0, const_reg, next_reg, false, false);
        if (neg_acc) x_psubq(2, res0);
        else         x_paddq(2, res0);
        int res1 = vg_emit_lane(&g, root_id, 1, const_reg, next_reg, false, false);
        if (neg_acc) x_psubq(3, res1);
        else         x_paddq(3, res1);
        x_paddq(0, 4);
        x_paddq(1, 4);
        x_alu_ri(ALU_SUB, 1, R10, 1);
        x_jcc(CC_NE, l_sse_loop);

        x_paddq(2, 3);
        x_pshufd(3, 2, 0xEE);
        x_paddq(2, 3);
        x_movq_gpr_xmm(RAX, 2);
        x_alu_rr(ALU_ADD, 1, r_acc, RAX);
        x_mov_rr(1, R10, R11);
        x_alu_ri(ALU_AND, 1, R10, -4);
        x_alu_rr(ALU_ADD, 1, r_i, R10);
    }

    x_bind(l_done);
    for (int k = 0; k < 10; k++) {
        x_movups_load(XMM6 + k, RSP, k * 16);
    }
    x_alu_ri(ALU_ADD, 1, RSP, 160);

    if (hi_imm)                  x_alu_ri(ALU_CMP, 1, r_i, end_imm);
    else if (fixed_end_reg >= 0) x_alu_rr(ALU_CMP, 1, r_i, fixed_end_reg);
    else                         x_alu_rm(ALU_CMP, 1, r_i, RBP, end_disp);
    x_jcc(CC_E, l_brk);
    return true;
}

// ---------------------------------------------------------------------------
// Unified AVX2 (4-wide f64) / SSE2 (2-wide f64) Outer-Loop FP SIMD Vectorizer
// Vectorizes `--release` unit-step range loops whose body computes pure f64
// expressions of `f64(x)` and accumulates the iteration count of an early-exit
// bounded f64 recurrence (`loop it < bound { ... if fp_cmp { return it } ... }`).
// 100% IEEE-754 bit-exact with scalar execution.
// ---------------------------------------------------------------------------

typedef enum {
    FK_IND,    // outer induction f64(x) in reg 0
    FK_CONST,  // f64 literal (fbits)
    FK_INV,    // loop-invariant f64 AST expression
    FK_STATE,  // inner loop-carried f64 state var (state_idx = fbits)
    FK_ADD,
    FK_SUB,
    FK_MUL,
    FK_DIV,
    FK_NEG     // lhs ^ rhs (rhs is sign-bit constant 0x8000000000000000)
} FKind;

typedef struct {
    FKind kind;
    int lhs, rhs;
    uint64_t fbits;
    Node *inv_node;
    int tier;       // 0 = hoisted (const/inv), 1 = outer (per vector step), 2 = inner (per iter)
    int use_count;
} FNode;

typedef struct {
    Symbol *sym;
    int fid;
} FBind;

typedef struct {
    FNode nodes[64];
    int n_nodes;
    FBind binds[32];
    int n_binds;
    Symbol *idx_sym;
    Symbol *acc_sym;
    Node *outer_body;
    int n_state;
    Symbol *state_syms[4];
    int state_init[4];
    int state_node[4];
    int state_next[4];
    int cond_lhs;
    int cond_rhs;
    TokKind cond_op;
} FGraph;

static int fg_add(FGraph *g, FKind kind, int lhs, int rhs, uint64_t fbits, Node *inv_node) {
    if (kind == FK_IND) {
        for (int i = 0; i < g->n_nodes; i++) {
            if (g->nodes[i].kind == FK_IND) return i;
        }
    } else if (kind == FK_CONST) {
        for (int i = 0; i < g->n_nodes; i++) {
            if (g->nodes[i].kind == FK_CONST && g->nodes[i].fbits == fbits) return i;
        }
    } else if (kind == FK_INV && inv_node && inv_node->kind == N_IDENT && inv_node->sym) {
        for (int i = 0; i < g->n_nodes; i++) {
            if (g->nodes[i].kind == FK_INV && g->nodes[i].inv_node &&
                g->nodes[i].inv_node->kind == N_IDENT && g->nodes[i].inv_node->sym == inv_node->sym) {
                return i;
            }
        }
    }
    if (g->n_nodes >= 64) return -1;
    FNode fn = {0};
    fn.kind = kind;
    fn.lhs = lhs;
    fn.rhs = rhs;
    fn.fbits = fbits;
    fn.inv_node = inv_node;
    if (kind == FK_CONST || kind == FK_INV) {
        fn.tier = 0;
    } else if (kind == FK_IND) {
        fn.tier = 1;
    } else if (kind == FK_STATE) {
        fn.tier = 2;
    } else {
        int tl = (lhs >= 0) ? g->nodes[lhs].tier : 0;
        int tr = (rhs >= 0) ? g->nodes[rhs].tier : 0;
        int tm = tl > tr ? tl : tr;
        fn.tier = (tm == 2) ? 2 : 1;
    }
    int id = g->n_nodes++;
    g->nodes[id] = fn;
    return id;
}

static int fg_lookup(FGraph *g, Symbol *s) {
    for (int i = g->n_binds - 1; i >= 0; i--) {
        if (g->binds[i].sym == s) return g->binds[i].fid;
    }
    return -1;
}

static bool fg_bind(FGraph *g, Symbol *s, int fid) {
    for (int i = g->n_binds - 1; i >= 0; i--) {
        if (g->binds[i].sym == s) {
            g->binds[i].fid = fid;
            return true;
        }
    }
    if (g->n_binds >= 32) return false;
    g->binds[g->n_binds].sym = s;
    g->binds[g->n_binds].fid = fid;
    g->n_binds++;
    return true;
}

static int fg_lower_expr(FGraph *g, Node *n, int depth) {
    if (!n || depth > 8 || n->type != &ty_f64) return -1;
    if (n->kind == N_FLOAT || n->is_const) {
        uint64_t fbits = 0;
        memcpy(&fbits, &n->fval, 8);
        return fg_add(g, FK_CONST, -1, -1, fbits, NULL);
    }
    if (n->kind == N_CONV && n->lhs && n->lhs->kind == N_IDENT && !n->lhs->implicit_slice &&
        n->lhs->sym == g->idx_sym) {
        return fg_add(g, FK_IND, -1, -1, 0, NULL);
    }
    if (n->kind == N_IDENT && !n->implicit_slice && n->sym) {
        if (n->sym->is_const_alias) {
            uint64_t fbits = 0;
            memcpy(&fbits, &n->sym->fval, 8);
            return fg_add(g, FK_CONST, -1, -1, fbits, NULL);
        }
        int b = fg_lookup(g, n->sym);
        if (b >= 0) return b;
        if (n->sym == g->idx_sym || n->sym == g->acc_sym ||
            (g->acc_sym->alias_of && n->sym == g->acc_sym->alias_of)) {
            return -1;
        }
        if (!node_modifies_or_addrs_sym(g->outer_body, n->sym)) {
            return fg_add(g, FK_INV, -1, -1, 0, n);
        }
        return -1;
    }
    if (n->kind == N_UNARY && n->op == T_MINUS) {
        int l = fg_lower_expr(g, n->lhs, depth + 1);
        if (l < 0) return -1;
        int sb = fg_add(g, FK_CONST, -1, -1, 0x8000000000000000ULL, NULL);
        if (sb < 0) return -1;
        return fg_add(g, FK_NEG, l, sb, 0, NULL);
    }
    if (n->kind == N_BINARY) {
        int l = fg_lower_expr(g, n->lhs, depth + 1);
        int r = fg_lower_expr(g, n->rhs, depth + 1);
        if (l < 0 || r < 0) return -1;
        if (n->op == T_STAR) {
            // IEEE-754 exact `2.0 * x` / `x * 2.0` -> `x + x` (saves a multiply & hoisted 2.0).
            if (g->nodes[l].kind == FK_CONST && g->nodes[l].fbits == 0x4000000000000000ULL) {
                return fg_add(g, FK_ADD, r, r, 0, NULL);
            }
            if (g->nodes[r].kind == FK_CONST && g->nodes[r].fbits == 0x4000000000000000ULL) {
                return fg_add(g, FK_ADD, l, l, 0, NULL);
            }
            return fg_add(g, FK_MUL, l, r, 0, NULL);
        }
        if (n->op == T_PLUS)  return fg_add(g, FK_ADD, l, r, 0, NULL);
        if (n->op == T_MINUS) return fg_add(g, FK_SUB, l, r, 0, NULL);
        if (n->op == T_SLASH) return fg_add(g, FK_DIV, l, r, 0, NULL);
    }
    return -1;
}

static void fg_emit_op(FKind kind, int dst, int lreg, int rreg, bool avx2) {
    if (avx2) {
        switch (kind) {
        case FK_ADD: x_vaddpd_y(dst, lreg, rreg); break;
        case FK_SUB: x_vsubpd_y(dst, lreg, rreg); break;
        case FK_MUL: x_vmulpd_y(dst, lreg, rreg); break;
        case FK_DIV: x_vdivpd_y(dst, lreg, rreg); break;
        case FK_NEG: x_vpxor_y(dst, lreg, rreg); break;
        default: break;
        }
    } else {
        if (dst != lreg) x_movdqa_rr(dst, lreg);
        switch (kind) {
        case FK_ADD: x_addpd(dst, rreg); break;
        case FK_SUB: x_subpd(dst, rreg); break;
        case FK_MUL: x_mulpd(dst, rreg); break;
        case FK_DIV: x_divpd(dst, rreg); break;
        case FK_NEG: x_pxor(dst, rreg); break;
        default: break;
        }
    }
}

// Emits tier-1 (outer per-vector-step) nodes that feed `outer_live` or `state_init`,
// placing persistent outer values into `fixed_reg[i]` and initializing `state_reg[0..n_state-1]`.
static bool fg_emit_outer_step(FGraph *g, const int fixed_reg[64], const int state_reg[4],
                               const bool reach_outer[64], int pool_start, bool avx2, bool dry_run) {
    int rem_uses[64] = {0};
    int reg_of[64];
    bool reg_busy[16] = {0};
    for (int i = 0; i < 64; i++) reg_of[i] = fixed_reg[i];
    for (int r = 0; r < pool_start; r++) reg_busy[r] = true;

    for (int i = 0; i < g->n_nodes; i++) {
        if (!reach_outer[i] || g->nodes[i].tier != 1) continue;
        if (g->nodes[i].kind == FK_IND) continue;
        if (g->nodes[i].lhs >= 0) rem_uses[g->nodes[i].lhs]++;
        if (g->nodes[i].rhs >= 0) rem_uses[g->nodes[i].rhs]++;
    }
    for (int k = 0; k < g->n_state; k++) {
        int id = g->state_init[k];
        if (id >= 0 && g->nodes[id].tier == 1) rem_uses[id]++;
    }

    for (int i = 0; i < g->n_nodes; i++) {
        FNode *fn = &g->nodes[i];
        if (!reach_outer[i] || fn->tier != 1 || fn->kind == FK_IND) continue;
        int lreg = reg_of[fn->lhs];
        int rreg = reg_of[fn->rhs];
        bool l_tmp = (fn->lhs >= 0 && lreg >= pool_start);
        bool r_tmp = (fn->rhs >= 0 && rreg >= pool_start);
        if (fn->lhs >= 0) rem_uses[fn->lhs]--;
        if (fn->rhs >= 0) rem_uses[fn->rhs]--;

        int dst = fixed_reg[i];
        if (dst < 0) {
            if (l_tmp && rem_uses[fn->lhs] == 0) {
                dst = lreg;
            } else if (!avx2 && (fn->kind == FK_ADD || fn->kind == FK_MUL || fn->kind == FK_NEG) &&
                       r_tmp && rem_uses[fn->rhs] == 0) {
                dst = rreg;
                int t = lreg; lreg = rreg; rreg = t;
            } else {
                for (int r = pool_start; r < 16; r++) {
                    if (!reg_busy[r]) { dst = r; break; }
                }
                if (dst < 0) return false;
                reg_busy[dst] = true;
            }
        }
        if (!dry_run) {
            fg_emit_op(fn->kind, dst, lreg, rreg, avx2);
        }
        if (l_tmp && rem_uses[fn->lhs] == 0 && lreg != dst) reg_busy[lreg] = false;
        if (r_tmp && rem_uses[fn->rhs] == 0 && rreg != dst) reg_busy[rreg] = false;
        reg_of[i] = dst;
    }

    // Initialize inner state registers for this vector block.
    if (!dry_run) {
        for (int k = 0; k < g->n_state; k++) {
            int id = g->state_init[k];
            int sr = state_reg[k];
            if (g->nodes[id].kind == FK_CONST && g->nodes[id].fbits == 0) {
                if (avx2) x_vpxor_y(sr, sr, sr);
                else      x_pxor(sr, sr);
            } else {
                int src = reg_of[id];
                if (avx2) x_vmovapd_y(sr, src);
                else      x_movdqa_rr(sr, src);
            }
        }
    }
    return true;
}

// Emits the tier-2 inner loop body, split around the early-exit branch so shared
// temps (like `zr2`, `zi2`) stay live across the branch without recomputation.
static bool fg_emit_inner_step(FGraph *g, const int fixed_reg[64], const int state_reg[4],
                               const bool reach_inner[64], const bool pre_branch[64],
                               int pool_start, int l_inner_done, bool avx2, bool dry_run) {
    int rem_uses[64] = {0};
    int reg_of[64];
    bool reg_busy[16] = {0};
    for (int i = 0; i < 64; i++) reg_of[i] = fixed_reg[i];
    for (int r = 0; r < pool_start; r++) reg_busy[r] = true;

    for (int i = 0; i < g->n_nodes; i++) {
        if (!reach_inner[i] || g->nodes[i].tier != 2 || g->nodes[i].kind == FK_STATE) continue;
        if (g->nodes[i].lhs >= 0) rem_uses[g->nodes[i].lhs]++;
        if (g->nodes[i].rhs >= 0) rem_uses[g->nodes[i].rhs]++;
    }
    rem_uses[g->cond_lhs]++;
    rem_uses[g->cond_rhs]++;
    for (int k = 0; k < g->n_state; k++) rem_uses[g->state_next[k]]++;

    // Pass 1: nodes needed before the early-exit check.
    for (int i = 0; i < g->n_nodes; i++) {
        FNode *fn = &g->nodes[i];
        if (!reach_inner[i] || fn->tier != 2 || fn->kind == FK_STATE || !pre_branch[i]) continue;
        int lreg = reg_of[fn->lhs];
        int rreg = reg_of[fn->rhs];
        bool l_tmp = (fn->lhs >= 0 && lreg >= pool_start);
        bool r_tmp = (fn->rhs >= 0 && rreg >= pool_start);
        if (fn->lhs >= 0) rem_uses[fn->lhs]--;
        if (fn->rhs >= 0) rem_uses[fn->rhs]--;

        int dst = -1;
        if (l_tmp && rem_uses[fn->lhs] == 0) {
            dst = lreg;
        } else if (!avx2 && (fn->kind == FK_ADD || fn->kind == FK_MUL || fn->kind == FK_NEG) &&
                   r_tmp && rem_uses[fn->rhs] == 0) {
            dst = rreg;
            int t = lreg; lreg = rreg; rreg = t;
        } else {
            for (int r = pool_start; r < 16; r++) {
                if (!reg_busy[r]) { dst = r; break; }
            }
            if (dst < 0) return false;
            reg_busy[dst] = true;
        }
        if (!dry_run) fg_emit_op(fn->kind, dst, lreg, rreg, avx2);
        if (l_tmp && rem_uses[fn->lhs] == 0 && lreg != dst) reg_busy[lreg] = false;
        if (r_tmp && rem_uses[fn->rhs] == 0 && rreg != dst) reg_busy[rreg] = false;
        reg_of[i] = dst;
    }

    // Escape condition compare -> active &= ~escaped -> early exit if all lanes inactive.
    int clreg = reg_of[g->cond_lhs];
    int crreg = reg_of[g->cond_rhs];
    bool cl_tmp = (clreg >= pool_start);
    bool cr_tmp = (crreg >= pool_start);
    rem_uses[g->cond_lhs]--;
    rem_uses[g->cond_rhs]--;

    // Ordered escape predicate (matches `ucomisd` NaN semantics bit-for-bit):
    // GT: b < a (pred 1); GE: b <= a (pred 2); LT: a < b (pred 1); LE: a <= b (pred 2);
    // EQ: a == b (pred 0); NE: a != b (pred 4, unordered).
    int cmp_a = clreg, cmp_b = crreg;
    uint8_t pred = 1;
    bool a_tmp = cl_tmp, b_tmp = cr_tmp;
    int a_id = g->cond_lhs, b_id = g->cond_rhs;
    switch (g->cond_op) {
    case T_GT: cmp_a = crreg; cmp_b = clreg; a_tmp = cr_tmp; b_tmp = cl_tmp; a_id = g->cond_rhs; b_id = g->cond_lhs; pred = 1; break;
    case T_GE: cmp_a = crreg; cmp_b = clreg; a_tmp = cr_tmp; b_tmp = cl_tmp; a_id = g->cond_rhs; b_id = g->cond_lhs; pred = 2; break;
    case T_LT: pred = 1; break;
    case T_LE: pred = 2; break;
    case T_EQ: pred = 0; break;
    case T_NE: pred = 4; break;
    default: return false;
    }

    int esc_reg = -1;
    if (a_tmp && rem_uses[a_id] == 0) {
        esc_reg = cmp_a;
    } else if (avx2 && b_tmp && rem_uses[b_id] == 0) {
        esc_reg = cmp_b;
    } else {
        for (int r = pool_start; r < 16; r++) {
            if (!reg_busy[r]) { esc_reg = r; break; }
        }
        if (esc_reg < 0) return false;
        reg_busy[esc_reg] = true;
    }
    if (!dry_run) {
        if (avx2) {
            x_vcmppd_y(esc_reg, cmp_a, cmp_b, pred);
            x_vpandn_y(2, esc_reg, 2); // YMM2 (active) &= ~esc_reg
            x_vmovmskpd_y(RAX, 2);
            x_test_rr(0, RAX, RAX);
            x_jcc(CC_E, l_inner_done);
            x_vpsubq_y(1, 1, 2);       // YMM1 (total_cnt) += active lanes (active is -1 per active lane)
        } else {
            if (esc_reg != cmp_a) x_movdqa_rr(esc_reg, cmp_a);
            x_cmppd(esc_reg, cmp_b, pred);
            x_pandn(esc_reg, 2);       // esc_reg = ~esc_reg & XMM2 (active)
            x_movdqa_rr(2, esc_reg);
            x_movmskpd(RAX, 2);
            x_test_rr(0, RAX, RAX);
            x_jcc(CC_E, l_inner_done);
            x_psubq(1, 2);             // XMM1 (total_cnt) += active lanes
        }
    }
    if (a_tmp && rem_uses[a_id] == 0 && cmp_a != esc_reg) reg_busy[cmp_a] = false;
    if (b_tmp && rem_uses[b_id] == 0 && cmp_b != esc_reg) reg_busy[cmp_b] = false;
    reg_busy[esc_reg] = false;

    // Pass 2: remaining tier-2 nodes computing next state values.
    for (int i = 0; i < g->n_nodes; i++) {
        FNode *fn = &g->nodes[i];
        if (!reach_inner[i] || fn->tier != 2 || fn->kind == FK_STATE || pre_branch[i]) continue;
        int lreg = reg_of[fn->lhs];
        int rreg = reg_of[fn->rhs];
        bool l_tmp = (fn->lhs >= 0 && lreg >= pool_start);
        bool r_tmp = (fn->rhs >= 0 && rreg >= pool_start);
        if (fn->lhs >= 0) rem_uses[fn->lhs]--;
        if (fn->rhs >= 0) rem_uses[fn->rhs]--;

        int dst = -1;
        if (l_tmp && rem_uses[fn->lhs] == 0) {
            dst = lreg;
        } else if (!avx2 && (fn->kind == FK_ADD || fn->kind == FK_MUL || fn->kind == FK_NEG) &&
                   r_tmp && rem_uses[fn->rhs] == 0) {
            dst = rreg;
            int t = lreg; lreg = rreg; rreg = t;
        } else {
            for (int r = pool_start; r < 16; r++) {
                if (!reg_busy[r]) { dst = r; break; }
            }
            if (dst < 0) return false;
            reg_busy[dst] = true;
        }
        if (!dry_run) fg_emit_op(fn->kind, dst, lreg, rreg, avx2);
        if (l_tmp && rem_uses[fn->lhs] == 0 && lreg != dst) reg_busy[lreg] = false;
        if (r_tmp && rem_uses[fn->rhs] == 0 && rreg != dst) reg_busy[rreg] = false;
        reg_of[i] = dst;
    }

    // Parallel move of `reg_of[state_next[k]]` -> `state_reg[k]` (cycle-safe).
    int src_r[4];
    for (int k = 0; k < g->n_state; k++) src_r[k] = reg_of[g->state_next[k]];
    for (int k = 0; k < g->n_state; k++) {
        int dst = state_reg[k];
        // If any later state `j > k` still needs to read `dst`, stash it into a free temp first.
        for (int j = k + 1; j < g->n_state; j++) {
            if (src_r[j] == dst) {
                int tmp = -1;
                for (int r = pool_start; r < 16; r++) {
                    if (!reg_busy[r]) { tmp = r; break; }
                }
                if (tmp < 0) return false;
                reg_busy[tmp] = true;
                if (!dry_run) {
                    if (avx2) x_vmovapd_y(tmp, dst);
                    else      x_movdqa_rr(tmp, dst);
                }
                for (int m = j; m < g->n_state; m++) {
                    if (src_r[m] == dst) src_r[m] = tmp;
                }
                break;
            }
        }
        if (!dry_run && src_r[k] != dst) {
            if (avx2) x_vmovapd_y(dst, src_r[k]);
            else      x_movdqa_rr(dst, src_r[k]);
        }
        if (src_r[k] >= pool_start) reg_busy[src_r[k]] = false;
    }
    return true;
}

static bool try_gen_vec_fp_loop(CG *cg, Node *n, bool hi_imm, int32_t end_imm,
                                int fixed_end_reg, int32_t end_disp,
                                int l_cond, int l_brk) {
    if (!cg->release || !n->sym || n->sym->is_const_alias || n->sym->hw_reg < 0) return false;
    if (!n->type || n->type->kind != TY_INT || (n->type->size != 4 && n->type->size != 8)) return false;
    if (!n->body || n->body->kind != N_BLOCK || n->body->list.len == 0 || n->body->list.len > 6) return false;

    Node *last = n->body->list.items[n->body->list.len - 1];
    if (!last || last->kind != N_ASSIGN || last->lhs || !last->sym) return false;
    if (last->op != T_PLUS_ASSIGN && last->op != T_MINUS_ASSIGN) return false;
    Symbol *acc_sym = last->sym;
    if (acc_sym->is_const_alias || acc_sym->hw_reg < 0 ||
        !acc_sym->type || acc_sym->type->kind != TY_INT || acc_sym->type->size != 8) {
        return false;
    }
    Symbol *idx_sym = n->sym;
    if (acc_sym == idx_sym || acc_sym == idx_sym->alias_of || acc_sym->hw_reg == idx_sym->hw_reg) return false;
    bool neg_acc = (last->op == T_MINUS_ASSIGN);

    // Unwrap optional widening conversion `i64(call(...))`.
    Node *call = last->rhs;
    if (call && call->kind == N_CONV && call->lhs && call->type && call->type->kind == TY_INT && call->type->size == 8) {
        call = call->lhs;
    }
    if (!call || call->kind != N_CALL || !call->sym || call->sym->is_extern ||
        !call->sym->decl || !call->sym->decl->body || call->sym->decl->body->kind != N_BLOCK) {
        return false;
    }
    Node *callee = call->sym->decl;
    if (callee->list.len != call->list.len || call->list.len > 8) return false;
    if (!call->type || call->type->kind != TY_INT) return false;

    // Lower outer pre-statements (`var cr = ...`).
    FGraph g = {0};
    g.idx_sym = idx_sym;
    g.acc_sym = acc_sym;
    g.outer_body = n->body;

    for (int i = 0; i < n->body->list.len - 1; i++) {
        Node *st = n->body->list.items[i];
        if (!st || st->kind != N_VAR || !st->sym || !st->rhs || st->sym->type != &ty_f64) return false;
        if (st->sym->addr_taken || node_modifies_or_addrs_sym(n->body, st->sym)) return false;
        int fid = fg_lower_expr(&g, st->rhs, 0);
        if (fid < 0 || !fg_bind(&g, st->sym, fid)) return false;
    }

    // Lower call arguments: f64 args bind to FGraph nodes; integer args can supply the loop bound.
    Node *int_arg_nodes[8] = {0};
    Symbol *int_param_syms[8] = {0};
    int n_int_args = 0;
    for (int i = 0; i < call->list.len; i++) {
        Symbol *ps = callee->list.items[i]->sym;
        Node *arg = call->list.items[i];
        if (!ps || node_modifies_or_addrs_sym(callee->body, ps)) return false;
        if (ps->type == &ty_f64) {
            int fid = fg_lower_expr(&g, arg, 0);
            if (fid < 0 || !fg_bind(&g, ps, fid)) return false;
        } else if (ps->type && ps->type->kind == TY_INT) {
            if (!is_call_free_expr(arg, cg->release) ||
                node_reads_sym(arg, idx_sym) || node_reads_sym(arg, acc_sym)) {
                return false;
            }
            int_param_syms[n_int_args] = ps;
            int_arg_nodes[n_int_args] = arg;
            n_int_args++;
        } else {
            return false;
        }
    }

    // Match callee body:
    //   var s0: f64 = ...; ...; var it = 0; loop it < bound { ... } return bound
    Node *cbody = callee->body;
    if (cbody->list.len < 3 || cbody->list.len > 10) return false;
    Node *c_ret = cbody->list.items[cbody->list.len - 1];
    Node *c_loop = cbody->list.items[cbody->list.len - 2];
    if (!c_ret || c_ret->kind != N_RETURN || !c_ret->lhs) return false;
    if (!c_loop || c_loop->kind != N_LOOP_COND || !c_loop->cond || !c_loop->body || c_loop->body->kind != N_BLOCK) {
        return false;
    }

    Symbol *it_sym = NULL;
    for (int i = 0; i < cbody->list.len - 2; i++) {
        Node *st = cbody->list.items[i];
        if (!st || st->kind != N_VAR || !st->sym || !st->rhs || st->sym->addr_taken) return false;
        if (st->sym->type == &ty_f64) {
            if (g.n_state >= 4) return false;
            int init_id = fg_lower_expr(&g, st->rhs, 0);
            if (init_id < 0) return false;
            int sid = fg_add(&g, FK_STATE, -1, -1, (uint64_t)g.n_state, NULL);
            if (sid < 0 || !fg_bind(&g, st->sym, sid)) return false;
            g.state_syms[g.n_state] = st->sym;
            g.state_init[g.n_state] = init_id;
            g.state_node[g.n_state] = sid;
            g.state_next[g.n_state] = sid; // default unchanged
            g.n_state++;
        } else if (st->sym->type && st->sym->type->kind == TY_INT && !it_sym &&
                   st->rhs->is_const && st->rhs->cval == 0) {
            it_sym = st->sym;
        } else {
            return false;
        }
    }
    if (!it_sym || g.n_state == 0) return false;

    // Match `loop it < bound` and `return bound`.
    if (c_loop->cond->kind != N_BINARY || c_loop->cond->op != T_LT ||
        !c_loop->cond->lhs || c_loop->cond->lhs->kind != N_IDENT || c_loop->cond->lhs->sym != it_sym) {
        return false;
    }
    Node *bound_expr = c_loop->cond->rhs;
    Node *caller_bound_node = NULL;
    if (bound_expr && bound_expr->is_const) {
        if (!c_ret->lhs->is_const || c_ret->lhs->cval != bound_expr->cval) return false;
        caller_bound_node = bound_expr;
    } else if (bound_expr && bound_expr->kind == N_IDENT && !bound_expr->implicit_slice && bound_expr->sym) {
        if (c_ret->lhs->kind != N_IDENT || c_ret->lhs->sym != bound_expr->sym) return false;
        for (int i = 0; i < n_int_args; i++) {
            if (int_param_syms[i] == bound_expr->sym) {
                caller_bound_node = int_arg_nodes[i];
                break;
            }
        }
        if (!caller_bound_node) return false;
    } else {
        return false;
    }

    // Match inner loop body:
    //   [var t: f64 = ...]*
    //   if f64_a <cmp> f64_b { return it }
    //   [state_k = ...; | var t: f64 = ...]*
    //   it += 1
    Node *lbody = c_loop->body;
    if (lbody->list.len < 3 || lbody->list.len > 12) return false;
    Node *inc_st = lbody->list.items[lbody->list.len - 1];
    if (!inc_st || inc_st->kind != N_ASSIGN || inc_st->lhs || inc_st->sym != it_sym) return false;
    bool ok_inc = (inc_st->op == T_PLUS_ASSIGN && inc_st->rhs && inc_st->rhs->is_const && inc_st->rhs->cval == 1);
    if (!ok_inc) return false;

    bool seen_guard = false;
    for (int i = 0; i < lbody->list.len - 1; i++) {
        Node *st = lbody->list.items[i];
        if (!st) return false;
        if (st->kind == N_VAR && st->sym && st->rhs && st->sym->type == &ty_f64 && !st->sym->addr_taken) {
            if (node_modifies_or_addrs_sym(lbody, st->sym)) return false;
            int fid = fg_lower_expr(&g, st->rhs, 0);
            if (fid < 0 || !fg_bind(&g, st->sym, fid)) return false;
        } else if (!seen_guard && st->kind == N_IF && !st->els && st->cond && st->cond->kind == N_BINARY &&
                   st->body && st->body->kind == N_BLOCK && st->body->list.len == 1) {
            Node *r = st->body->list.items[0];
            if (!r || r->kind != N_RETURN || !r->lhs || r->lhs->kind != N_IDENT || r->lhs->sym != it_sym) {
                return false;
            }
            TokKind op = st->cond->op;
            if (op != T_GT && op != T_GE && op != T_LT && op != T_LE && op != T_EQ && op != T_NE) return false;
            int cl = fg_lower_expr(&g, st->cond->lhs, 0);
            int cr = fg_lower_expr(&g, st->cond->rhs, 0);
            if (cl < 0 || cr < 0) return false;
            g.cond_lhs = cl;
            g.cond_rhs = cr;
            g.cond_op = op;
            seen_guard = true;
        } else if (seen_guard && st->kind == N_ASSIGN && !st->lhs && st->sym && st->op == T_ASSIGN &&
                   st->sym->type == &ty_f64) {
            int sidx = -1;
            for (int k = 0; k < g.n_state; k++) {
                if (g.state_syms[k] == st->sym) { sidx = k; break; }
            }
            if (sidx < 0) return false;
            int fid = fg_lower_expr(&g, st->rhs, 0);
            if (fid < 0 || !fg_bind(&g, st->sym, fid)) return false;
            g.state_next[sidx] = fid;
        } else {
            return false;
        }
    }
    if (!seen_guard) return false;

    // Compute reachability for inner (tier 2), pre_branch, and outer (tier 1) subgraphs.
    bool reach_inner[64] = {0};
    bool pre_branch[64] = {0};
    bool outer_live[64] = {0};
    bool reach_outer[64] = {0};

    pre_branch[g.cond_lhs] = true;
    pre_branch[g.cond_rhs] = true;
    reach_inner[g.cond_lhs] = true;
    reach_inner[g.cond_rhs] = true;
    for (int k = 0; k < g.n_state; k++) reach_inner[g.state_next[k]] = true;

    for (int i = g.n_nodes - 1; i >= 0; i--) {
        if (pre_branch[i] && g.nodes[i].tier == 2) {
            if (g.nodes[i].lhs >= 0) pre_branch[g.nodes[i].lhs] = true;
            if (g.nodes[i].rhs >= 0) pre_branch[g.nodes[i].rhs] = true;
        }
        if (reach_inner[i]) {
            if (g.nodes[i].tier == 2) {
                if (g.nodes[i].lhs >= 0) reach_inner[g.nodes[i].lhs] = true;
                if (g.nodes[i].rhs >= 0) reach_inner[g.nodes[i].rhs] = true;
            } else if (g.nodes[i].tier == 1) {
                outer_live[i] = true;
                reach_outer[i] = true;
            }
        }
    }
    for (int k = 0; k < g.n_state; k++) {
        int id = g.state_init[k];
        if (g.nodes[id].tier == 1) reach_outer[id] = true;
    }
    for (int i = g.n_nodes - 1; i >= 0; i--) {
        if (reach_outer[i] && g.nodes[i].tier == 1) {
            if (g.nodes[i].lhs >= 0) reach_outer[g.nodes[i].lhs] = true;
            if (g.nodes[i].rhs >= 0) reach_outer[g.nodes[i].rhs] = true;
        }
    }

    // Mark which tier-0 (hoisted const/inv) nodes actually need a register.
    bool need_hoist[64] = {0};
    for (int i = 0; i < g.n_nodes; i++) {
        if (reach_outer[i] && g.nodes[i].tier == 1) {
            if (g.nodes[i].lhs >= 0 && g.nodes[g.nodes[i].lhs].tier == 0) need_hoist[g.nodes[i].lhs] = true;
            if (g.nodes[i].rhs >= 0 && g.nodes[g.nodes[i].rhs].tier == 0) need_hoist[g.nodes[i].rhs] = true;
        }
        if (reach_inner[i] && g.nodes[i].tier == 2) {
            if (g.nodes[i].lhs >= 0 && g.nodes[g.nodes[i].lhs].tier == 0) need_hoist[g.nodes[i].lhs] = true;
            if (g.nodes[i].rhs >= 0 && g.nodes[g.nodes[i].rhs].tier == 0) need_hoist[g.nodes[i].rhs] = true;
        }
    }
    if (g.nodes[g.cond_lhs].tier == 0) need_hoist[g.cond_lhs] = true;
    if (g.nodes[g.cond_rhs].tier == 0) need_hoist[g.cond_rhs] = true;
    for (int k = 0; k < g.n_state; k++) {
        int id = g.state_init[k];
        if (g.nodes[id].tier == 0 && !(g.nodes[id].kind == FK_CONST && g.nodes[id].fbits == 0)) {
            need_hoist[id] = true;
        }
        int nid = g.state_next[k];
        if (g.nodes[nid].tier == 0) need_hoist[nid] = true;
    }

    // Assign fixed registers:
    //   0 = vx, 1 = total_cnt, 2 = active
    //   3.. = hoisted consts/invs, outer_live values, state regs, then temp pool up to 15.
    int fixed_reg[64];
    for (int i = 0; i < 64; i++) fixed_reg[i] = -1;
    for (int i = 0; i < g.n_nodes; i++) {
        if (g.nodes[i].kind == FK_IND) fixed_reg[i] = 0;
    }
    int next_reg = 3;
    int inv_nodes[16];
    int n_inv = 0;
    for (int i = 0; i < g.n_nodes; i++) {
        if (!need_hoist[i]) continue;
        if (next_reg >= 14) return false;
        fixed_reg[i] = next_reg++;
        if (g.nodes[i].kind == FK_INV) {
            if (n_inv >= 16) return false;
            inv_nodes[n_inv++] = i;
        }
    }
    for (int i = 0; i < g.n_nodes; i++) {
        if (!outer_live[i] || g.nodes[i].kind == FK_IND) continue;
        if (next_reg >= 14) return false;
        fixed_reg[i] = next_reg++;
    }
    int state_reg[4];
    for (int k = 0; k < g.n_state; k++) {
        if (next_reg >= 14) return false;
        state_reg[k] = next_reg++;
        fixed_reg[g.state_node[k]] = state_reg[k];
    }
    int pool_start = next_reg;
    if (pool_start > 14) return false; // keep at least 2 temp regs

    // Dry-run register allocation for both AVX2 and SSE2.
    bool ok_avx2 = fg_emit_outer_step(&g, fixed_reg, state_reg, reach_outer, pool_start, true, true) &&
                   fg_emit_inner_step(&g, fixed_reg, state_reg, reach_inner, pre_branch, pool_start, 0, true, true);
    bool ok_sse2 = fg_emit_outer_step(&g, fixed_reg, state_reg, reach_outer, pool_start, false, true) &&
                   fg_emit_inner_step(&g, fixed_reg, state_reg, reach_inner, pre_branch, pool_start, 0, false, true);
    if (!ok_avx2 && !ok_sse2) return false;

    int r_i = idx_sym->hw_reg;
    int r_acc = acc_sym->hw_reg;

    // For 64-bit induction variables, require |i|, |end| <= 2^52 so f64(x) is 100% exact.
    if (n->type->size == 8) {
        x_mov_ri(RAX, (uint64_t)(1LL << 52));
        if (n->type->is_signed) {
            x_alu_rr(ALU_CMP, 1, r_i, RAX);
            x_jcc(CC_G, l_cond);
            x_f7(3, 1, RAX); // -2^52
            x_alu_rr(ALU_CMP, 1, r_i, RAX);
            x_jcc(CC_L, l_cond);
            x_f7(3, 1, RAX); // +2^52
        }
        if (hi_imm)                  x_mov_ri(R8, (uint64_t)(int64_t)end_imm);
        else if (fixed_end_reg >= 0) x_mov_rr(1, R8, fixed_end_reg);
        else                         x_load(R8, RBP, end_disp);
        x_alu_rr(ALU_CMP, 1, R8, RAX);
        x_jcc(n->type->is_signed ? CC_G : CC_A, l_cond);
    }

    // Evaluate `max_iter` bound into R9; if <= 0, fall back to scalar.
    gen_expr(cg, caller_bound_node);
    x_mov_rr(1, R9, RAX);
    x_test_rr(1, R9, R9);
    x_jcc(CC_LE, l_cond);

    // R8 = trip_count = end - r_i.
    if (hi_imm)                  x_mov_ri(R8, (uint64_t)(int64_t)end_imm);
    else if (fixed_end_reg >= 0) x_mov_rr(1, R8, fixed_end_reg);
    else                         x_load(R8, RBP, end_disp);
    x_alu_rr(ALU_SUB, 1, R8, r_i);
    x_alu_ri(ALU_CMP, 1, R8, ok_sse2 ? 2 : 4);
    x_jcc(CC_B, l_cond);

    // Allocate aligned stack save area: [RSP+0..159] = XMM6..XMM15, [RSP+160..] = evaluated f64 invariants.
    int32_t frame_sz = (160 + n_inv * 8 + 15) & ~15;
    x_alu_ri(ALU_SUB, 1, RSP, frame_sz);
    for (int k = 0; k < 10; k++) {
        x_movups_store(RSP, k * 16, XMM6 + k);
    }
    // Evaluate all f64 invariants BEFORE modifying any XMM6..XMM15 register!
    for (int k = 0; k < n_inv; k++) {
        x_push(R8);
        x_push(R9);
        gen_expr(cg, g.nodes[inv_nodes[k]].inv_node);
        x_pop(R9);
        x_pop(R8);
        x_store(RSP, 160 + k * 8, RAX);
    }

    int l_sse2 = x_label();
    int l_done = x_label();

    if (ok_avx2) {
        x_test_rip8(SEC_DATA, cg->avx2_flag_off, 1);
        x_jcc(CC_E, ok_sse2 ? l_sse2 : l_done);
        x_mov_rr(1, R11, R8);
        x_shift_imm(5, 1, R11, 2); // R11 = trip_count / 4
        x_test_rr(1, R11, R11);
        x_jcc(CC_E, ok_sse2 ? l_sse2 : l_done);

        static const double ramp4d[4] = {0.0, 1.0, 2.0, 3.0};
        static const double four4d = 4.0;
        uint32_t off_ramp4d = add_rdata_bytes(cg, ramp4d, sizeof(ramp4d), 8);
        uint32_t off_four4d = add_rdata_bytes(cg, &four4d, 8, 8);

        // YMM0 = [f64(i), f64(i+1), f64(i+2), f64(i+3)], YMM1 = total_cnt = 0.
        x_cvtsi2sd(0, r_i);
        x_vpbroadcastq_y(0, 0);
        x_vmovdqu_rip_y(2, SEC_RDATA, off_ramp4d);
        x_vaddpd_y(0, 0, 2);
        x_vpxor_y(1, 1, 1);

        // Load hoisted constants & invariants into fixed_reg[i].
        for (int i = 0; i < g.n_nodes; i++) {
            if (!need_hoist[i]) continue;
            if (g.nodes[i].kind == FK_CONST) {
                uint32_t off = add_f64_const(cg, g.nodes[i].fbits);
                x_vpbroadcastq_rip_y(fixed_reg[i], SEC_RDATA, off);
            }
        }
        for (int k = 0; k < n_inv; k++) {
            int id = inv_nodes[k];
            x_load(RAX, RSP, 160 + k * 8);
            x_movq_xmm_gpr(fixed_reg[id], RAX);
            x_vpbroadcastq_y(fixed_reg[id], fixed_reg[id]);
        }

        int l_avx_outer = x_label();
        int l_avx_inner = x_label();
        int l_avx_inner_done = x_label();
        x_align_loop(16);
        x_bind(l_avx_outer);
        fg_emit_outer_step(&g, fixed_reg, state_reg, reach_outer, pool_start, true, false);
        x_vpcmpeqd_y(2, 2, 2); // YMM2 (active) = all 1s
        x_mov_rr(1, R10, R9);  // R10 = max_iter

        x_align_loop(16);
        x_bind(l_avx_inner);
        fg_emit_inner_step(&g, fixed_reg, state_reg, reach_inner, pre_branch, pool_start, l_avx_inner_done, true, false);
        x_alu_ri(ALU_SUB, 1, R10, 1);
        x_jcc(CC_NE, l_avx_inner);

        x_bind(l_avx_inner_done);
        x_vpbroadcastq_rip_y(2, SEC_RDATA, off_four4d);
        x_vaddpd_y(0, 0, 2);
        x_alu_ri(ALU_SUB, 1, R11, 1);
        x_jcc(CC_NE, l_avx_outer);

        // Horizontal sum of 4 i64 lane counts in YMM1 -> RAX.
        x_vextracti128(2, 1, 1);
        x_paddq(1, 2);
        x_pshufd(2, 1, 0xEE);
        x_paddq(1, 2);
        x_movq_gpr_xmm(RAX, 1);
        x_vzeroupper();
        x_alu_rr(neg_acc ? ALU_SUB : ALU_ADD, 1, r_acc, RAX);
        x_mov_rr(1, R10, R8);
        x_alu_ri(ALU_AND, 1, R10, -4);
        x_alu_rr(ALU_ADD, 1, r_i, R10);
        x_jmp(l_done);
    }

    if (ok_sse2) {
        x_bind(l_sse2);
        x_mov_rr(1, R11, R8);
        x_shift_imm(5, 1, R11, 1); // R11 = trip_count / 2

        static const double ramp2d[2] = {0.0, 1.0};
        static const double two2d[2]  = {2.0, 2.0};
        uint32_t off_ramp2d = add_rdata_bytes(cg, ramp2d, sizeof(ramp2d), 8);
        uint32_t off_two2d  = add_rdata_bytes(cg, two2d,  sizeof(two2d),  8);

        x_cvtsi2sd(0, r_i);
        x_punpcklqdq(0, 0);
        x_movdqu_rip(2, SEC_RDATA, off_ramp2d);
        x_addpd(0, 2);
        x_pxor(1, 1);

        for (int i = 0; i < g.n_nodes; i++) {
            if (!need_hoist[i]) continue;
            if (g.nodes[i].kind == FK_CONST) {
                uint64_t pair[2] = {g.nodes[i].fbits, g.nodes[i].fbits};
                uint32_t off = add_rdata_bytes(cg, pair, sizeof(pair), 8);
                x_movdqu_rip(fixed_reg[i], SEC_RDATA, off);
            }
        }
        for (int k = 0; k < n_inv; k++) {
            int id = inv_nodes[k];
            x_load(RAX, RSP, 160 + k * 8);
            x_movq_xmm_gpr(fixed_reg[id], RAX);
            x_punpcklqdq(fixed_reg[id], fixed_reg[id]);
        }

        int l_sse_outer = x_label();
        int l_sse_inner = x_label();
        int l_sse_inner_done = x_label();
        x_align_loop(16);
        x_bind(l_sse_outer);
        fg_emit_outer_step(&g, fixed_reg, state_reg, reach_outer, pool_start, false, false);
        x_pcmpeqd(2, 2); // XMM2 (active) = all 1s
        x_mov_rr(1, R10, R9);

        x_align_loop(16);
        x_bind(l_sse_inner);
        fg_emit_inner_step(&g, fixed_reg, state_reg, reach_inner, pre_branch, pool_start, l_sse_inner_done, false, false);
        x_alu_ri(ALU_SUB, 1, R10, 1);
        x_jcc(CC_NE, l_sse_inner);

        x_bind(l_sse_inner_done);
        x_movdqu_rip(2, SEC_RDATA, off_two2d);
        x_addpd(0, 2);
        x_alu_ri(ALU_SUB, 1, R11, 1);
        x_jcc(CC_NE, l_sse_outer);

        x_pshufd(2, 1, 0xEE);
        x_paddq(1, 2);
        x_movq_gpr_xmm(RAX, 1);
        x_alu_rr(neg_acc ? ALU_SUB : ALU_ADD, 1, r_acc, RAX);
        x_mov_rr(1, R10, R8);
        x_alu_ri(ALU_AND, 1, R10, -2);
        x_alu_rr(ALU_ADD, 1, r_i, R10);
    }

    x_bind(l_done);
    for (int k = 0; k < 10; k++) {
        x_movups_load(XMM6 + k, RSP, k * 16);
    }
    x_alu_ri(ALU_ADD, 1, RSP, frame_sz);

    if (hi_imm)                  x_alu_ri(ALU_CMP, 1, r_i, end_imm);
    else if (fixed_end_reg >= 0) x_alu_rr(ALU_CMP, 1, r_i, fixed_end_reg);
    else                         x_alu_rm(ALU_CMP, 1, r_i, RBP, end_disp);
    x_jcc(CC_E, l_brk);
    return true;
}

// Spec §6.6: range loop `loop i in a..b [by s]` and `rev(...)`.
// Evaluates a, b, s once; checks s > 0; computes exact trip count with
// unsigned division so the loop counter arithmetic can NEVER overflow.
static void gen_range_loop(CG *cg, Node *n) {
    Type *t = n->type;
    int s_start = n->slot_start;
    int s_end   = n->slot_end;
    int s_step  = n->slot_step;

    int l_cond = x_label();
    int l_cont = x_label();
    int l_brk  = x_label();
    n->label_continue = l_cont;
    n->label_break    = l_brk;
    n->defer_depth    = cg->defers.len;

    // Fast path for forward unit-step range loops `loop i in a..b`:
    // No division needed; increments `i` by 1 until `i == end`.
    if (!n->rev && (!n->by || (n->by->is_const && n->by->cval == 1))) {
        int32_t end_imm = 0;
        bool hi_imm = fits_imm32(n->hi, &end_imm);
        bool hi_reg_var = (!hi_imm && n->hi->kind == N_IDENT && !n->hi->implicit_slice &&
                           n->hi->sym && !n->hi->sym->is_const_alias && n->hi->sym->hw_reg >= 0 &&
                           n->hi->sym != n->sym &&
                           !node_modifies_or_addrs_sym(n->body, n->hi->sym) &&
                           (!n->hi->sym->alias_of || !node_modifies_or_addrs_sym(n->body, n->hi->sym->alias_of)));
        int end_reg = -1;
        bool pushed_end_reg = false;
        if (!hi_imm && !hi_reg_var && cg->num_free_callee > 0) {
            end_reg = cg->free_callee_regs[--cg->num_free_callee];
            pushed_end_reg = true;
        }
        int fixed_end_reg = hi_reg_var ? n->hi->sym->hw_reg : end_reg;

        gen_expr(cg, n->lo);
        x_store(RBP, slot_disp(s_start), RAX);
        gen_expr(cg, n->hi);
        if (end_reg >= 0) x_mov_rr(1, end_reg, RAX);
        else if (!hi_imm && !hi_reg_var) x_store(RBP, slot_disp(s_end), RAX);
        x_mov_rr(1, RCX, RAX);
        x_load(RAX, RBP, slot_disp(s_start));
        x_alu_rr(ALU_CMP, 1, RAX, RCX);
        x_jcc(t->is_signed ? CC_GE : CC_AE, l_brk);

        store_var(n->sym, RAX);

        bool orig_nonneg = n->sym->known_nonneg;
        if (is_nonneg_expr(n->lo) && !node_modifies_or_addrs_sym(n->body, n->sym)) {
            n->sym->known_nonneg = true;
        }

        if (cg->num_range_loops < 8) cg->range_loops[cg->num_range_loops++] = n;
        if (!try_gen_unrolled_slice_sum_loop(cg, n, hi_imm, end_imm, fixed_end_reg, slot_disp(s_end), l_cond, l_brk) &&
            !try_gen_vec_arith_reduction_loop(cg, n, hi_imm, end_imm, fixed_end_reg, slot_disp(s_end), l_cond, l_brk)) {
            try_gen_vec_fp_loop(cg, n, hi_imm, end_imm, fixed_end_reg, slot_disp(s_end), l_cond, l_brk);
        }

        x_align_loop(16);
        x_bind(l_cond);
        gen_block(cg, n->body);
        if (cg->num_range_loops > 0 && cg->range_loops[cg->num_range_loops - 1] == n) cg->num_range_loops--;
        n->sym->known_nonneg = orig_nonneg;

        x_bind(l_cont);
        if (n->sym->hw_reg >= 0) {
            int r = n->sym->hw_reg;
            x_alu_ri(ALU_ADD, 1, r, 1);
            if (hi_imm)                  x_alu_ri(ALU_CMP, 1, r, end_imm);
            else if (fixed_end_reg >= 0) x_alu_rr(ALU_CMP, 1, r, fixed_end_reg);
            else                         x_alu_rm(ALU_CMP, 1, r, RBP, slot_disp(s_end));
            x_jcc(CC_NE, l_cond);
        } else {
            load_var(n->sym, RAX);
            x_alu_ri(ALU_ADD, 1, RAX, 1);
            store_var(n->sym, RAX);
            if (hi_imm)                  x_alu_ri(ALU_CMP, 1, RAX, end_imm);
            else if (fixed_end_reg >= 0) x_alu_rr(ALU_CMP, 1, RAX, fixed_end_reg);
            else                         x_alu_rm(ALU_CMP, 1, RAX, RBP, slot_disp(s_end));
            x_jcc(CC_NE, l_cond);
        }
        x_bind(l_brk);
        if (pushed_end_reg) cg->free_callee_regs[cg->num_free_callee++] = end_reg;
        return;
    }

    // 1. Evaluate `lo`, `hi`, `by` once, in order.
    gen_expr(cg, n->lo);
    x_store(RBP, slot_disp(s_start), RAX);
    gen_expr(cg, n->hi);
    x_store(RBP, slot_disp(s_end), RAX);
    if (n->by) {
        gen_expr(cg, n->by);
        if (!n->by->is_const) {
            if (t->is_signed) {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_LE, n->by->pos, "range loop step must be > 0");
            } else {
                x_test_rr(1, RAX, RAX);
                emit_trap_if(cg, CC_E, n->by->pos, "range loop step must be > 0");
            }
        }
    } else {
        x_mov_ri(RAX, 1);
    }
    x_store(RBP, slot_disp(s_step), RAX);

    // 2. If start >= end, skip the loop entirely.
    x_load(RAX, RBP, slot_disp(s_start));
    x_load(RCX, RBP, slot_disp(s_end));
    x_alu_rr(ALU_CMP, 1, RAX, RCX);
    x_jcc(t->is_signed ? CC_GE : CC_AE, l_brk);

    // 3. Trip count = (uint64(end - start) - 1) / uint64(step) + 1.
    //    Since start < end, uint64(end - start) >= 1, so -1 never underflows,
    //    and +1 at the end can only wrap to 0 if there are 2^64 iterations.
    x_mov_rr(1, RAX, RCX);
    x_alu_rm(ALU_SUB, 1, RAX, RBP, slot_disp(s_start)); // RAX = end - start
    x_alu_ri(ALU_SUB, 1, RAX, 1);                       // RAX = (end - start) - 1
    x_mov_ri(RDX, 0);
    x_load(RCX, RBP, slot_disp(s_step));
    x_f7(6, 1, RCX);                                    // unsigned div -> RAX = (diff - 1) / step
    if (n->rev) {
        // For rev(a..b by s), initial i = start + RAX * step; cur = RAX + 1.
        x_mov_rr(1, R8, RAX);
        x_imul_rr(1, RAX, RCX);
        x_alu_rm(ALU_ADD, 1, RAX, RBP, slot_disp(s_start));
        normalize_rax(t);
        store_var(n->sym, RAX);                         // i = last element
        x_alu_ri(ALU_ADD, 1, R8, 1);
        x_store(RBP, slot_disp(s_end), R8);             // s_end holds remaining count
    } else {
        x_alu_ri(ALU_ADD, 1, RAX, 1);
        x_store(RBP, slot_disp(s_end), RAX);            // s_end holds remaining count
        x_load(RAX, RBP, slot_disp(s_start));
        store_var(n->sym, RAX);                         // i = start
    }

    // 4. Loop body & step.
    x_bind(l_cond);
    gen_block(cg, n->body);

    x_bind(l_cont);
    x_load(RAX, RBP, slot_disp(s_end));
    x_alu_ri(ALU_SUB, 1, RAX, 1);
    x_jcc(CC_E, l_brk);
    x_store(RBP, slot_disp(s_end), RAX);

    load_var(n->sym, RAX);
    if (n->rev) x_alu_rm(ALU_SUB, 1, RAX, RBP, slot_disp(s_step));
    else        x_alu_rm(ALU_ADD, 1, RAX, RBP, slot_disp(s_step));
    normalize_rax(t);
    store_var(n->sym, RAX);
    x_jmp(l_cond);

    x_bind(l_brk);
}

static void gen_iter_loop(CG *cg, Node *n) {
    Type *elem_t = n->type;
    int s_ptr = n->slot_start;
    int s_len = n->slot_end;
    int s_idx = n->slot_step;

    // 1. Evaluate collection once -> (RAX = ptr, RDX = len).
    gen_collection_ptr_len(cg, n->lhs);
    x_store(RBP, slot_disp(s_ptr), RAX);
    x_store(RBP, slot_disp(s_len), RDX);
    x_mov_ri(RAX, 0);
    x_store(RBP, slot_disp(s_idx), RAX);

    int l_cond = x_label(), l_cont = x_label(), l_brk = x_label();
    n->label_continue = l_cont;
    n->label_break    = l_brk;
    n->defer_depth    = cg->defers.len;

    x_bind(l_cond);
    x_load(RAX, RBP, slot_disp(s_idx));
    x_load(RCX, RBP, slot_disp(s_len));
    x_alu_rr(ALU_CMP, 1, RAX, RCX);
    x_jcc(CC_AE, l_brk);

    // Load current element `ptr[idx]`.
    if (n->sym2) {
        // `loop i, x in arr`: n->sym = i, n->sym2 = x
        store_var(n->sym, RAX);
    }
    scale_reg_by_size(RAX, elem_t->size, RDX);
    x_load(RCX, RBP, slot_disp(s_ptr));
    x_alu_rr(ALU_ADD, 1, RAX, RCX);
    Symbol *val_sym = n->sym2 ? n->sym2 : n->sym;
    if (is_aggregate_type(elem_t)) {
        x_push(RSI);
        x_push(RDI);
        x_mov_rr(1, RSI, RAX);
        x_lea(RDI, RBP, slot_disp(val_sym->slot));
        x_mov_ri(RCX, (uint64_t)elem_t->size);
        x_rep_movsb();
        x_pop(RDI);
        x_pop(RSI);
    } else if (elem_t == &ty_str || elem_t->kind == TY_SLICE) {
        x_load(RDX, RAX, 8);
        x_load(RAX, RAX, 0);
        store_var(val_sym, RAX);
    } else {
        x_load_sized(RAX, RAX, 0, elem_t->size, elem_t->is_signed);
        store_var(val_sym, RAX);
    }

    gen_block(cg, n->body);

    x_bind(l_cont);
    x_load(RAX, RBP, slot_disp(s_idx));
    x_alu_ri(ALU_ADD, 1, RAX, 1);
    x_store(RBP, slot_disp(s_idx), RAX);
    x_jmp(l_cond);

    x_bind(l_brk);
}

static void emit_defers_from(CG *cg, int limit) {
    int saved_len = cg->defers.len;
    for (int i = saved_len - 1; i >= limit; i--) {
        cg->defers.len = i;
        Node *dbody = cg->defers.items[i];
        if (dbody->kind == N_BLOCK) gen_block(cg, dbody);
        else                        gen_stmt(cg, dbody);
    }
    cg->defers.len = saved_len;
}

static int count_ast_nodes(Node *n, int limit) {
    if (!n || limit <= 0) return 0;
    int c = 1;
    if (c > limit) return c;
    Node *kids[] = {n->lhs, n->rhs, n->cond, n->body, n->els, n->lo, n->hi, n->by, n->init, n->step};
    for (int i = 0; i < (int)(sizeof(kids) / sizeof(kids[0])); i++) {
        if (kids[i]) {
            c += count_ast_nodes(kids[i], limit - c + 1);
            if (c > limit) return c;
        }
    }
    for (int i = 0; i < n->list.len; i++) {
        c += count_ast_nodes(n->list.items[i], limit - c + 1);
        if (c > limit) return c;
    }
    return c;
}

static bool node_has_any_call(Node *n) {
    if (!n) return false;
    if (n->kind == N_CALL && n->builtin != B_LEN && n->builtin != B_SIZEOF && n->builtin != B_ALIGNOF) {
        return true;
    }
    if (node_has_any_call(n->lhs) || node_has_any_call(n->rhs) ||
        node_has_any_call(n->cond) || node_has_any_call(n->body) ||
        node_has_any_call(n->els) || node_has_any_call(n->lo) ||
        node_has_any_call(n->hi) || node_has_any_call(n->by) ||
        node_has_any_call(n->init) || node_has_any_call(n->step)) {
        return true;
    }
    for (int i = 0; i < n->list.len; i++) {
        if (node_has_any_call(n->list.items[i])) return true;
    }
    return false;
}

static void collect_loop_f64_consts(Node *n, uint64_t out[3], int *cnt) {
    if (!n || *cnt >= 3) return;
    // Skip `2.0` in `2.0 * x` / `x * 2.0` since it's reduced to `addsd x, x`.
    if (n->kind == N_BINARY && n->op == T_STAR && n->type == &ty_f64) {
        if (is_f64_two(n->lhs)) { collect_loop_f64_consts(n->rhs, out, cnt); return; }
        if (is_f64_two(n->rhs)) { collect_loop_f64_consts(n->lhs, out, cnt); return; }
    }
    uint64_t bits = 0;
    if (is_direct_xmm_const(n, &bits) && bits != 0) {
        for (int i = 0; i < *cnt; i++) {
            if (out[i] == bits) return;
        }
        if (*cnt < 3) out[(*cnt)++] = bits;
        return;
    }
    collect_loop_f64_consts(n->lhs, out, cnt);
    collect_loop_f64_consts(n->rhs, out, cnt);
    collect_loop_f64_consts(n->cond, out, cnt);
    collect_loop_f64_consts(n->body, out, cnt);
    collect_loop_f64_consts(n->els, out, cnt);
    for (int i = 0; i < n->list.len; i++) {
        collect_loop_f64_consts(n->list.items[i], out, cnt);
    }
}

static int count_sym_writes_check_inc1(Node *n, Symbol *s, bool *only_inc1) {
    if (!n || !s) return 0;
    int c = 0;
    if (n->kind == N_ASSIGN && !n->lhs && n->sym == s) {
        c = 1;
        if (!(n->op == T_PLUS_ASSIGN && n->rhs && n->rhs->is_const && n->rhs->cval == 1)) {
            *only_inc1 = false;
        }
    }
    c += count_sym_writes_check_inc1(n->lhs, s, only_inc1);
    c += count_sym_writes_check_inc1(n->rhs, s, only_inc1);
    c += count_sym_writes_check_inc1(n->cond, s, only_inc1);
    c += count_sym_writes_check_inc1(n->body, s, only_inc1);
    c += count_sym_writes_check_inc1(n->els, s, only_inc1);
    for (int i = 0; i < n->list.len; i++) {
        c += count_sym_writes_check_inc1(n->list.items[i], s, only_inc1);
    }
    return c;
}

static void emit_cold_ret_stubs(CG *cg, bool need_skip_jmp) {
    if (cg->num_cold_ret_stubs <= cg->cold_stub_base) return;
    if (need_skip_jmp) {
        x_jmp(cg->cur_epilogue);
    }
    int base = cg->cold_stub_base;
    int total = cg->num_cold_ret_stubs;
    // Reset before emitting stubs so stubs themselves don't recurse or skip epilogue jumps wrongly.
    cg->num_cold_ret_stubs = base;
    for (int i = base; i < total; i++) {
        x_bind(cg->cold_ret_stubs[i].label);
        gen_stmt(cg, cg->cold_ret_stubs[i].ret_stmt);
    }
}

// Returns true if `cond` can be evaluated branchlessly into RAX (0 or 1) without clobbering R8.
static bool can_eval_cond_branchless(CG *cg, Node *cond) {
    if (!cond) return false;
    if (cond->kind == N_UNARY && cond->op == T_BANG) {
        return can_eval_cond_branchless(cg, cond->lhs);
    }
    if (cond->kind == N_IDENT && !cond->implicit_slice && cond->sym &&
        !cond->sym->is_const_alias && cond->sym->hw_reg >= 0 && cond->type == &ty_bool) {
        return true;
    }
    {
        Node *t = NULL;
        int cnt = 0;
        if (analyze_u8_pred(cond, NULL, &t, &cnt, 0) && t && cnt >= 3) {
            if (t->kind == N_IDENT && !t->implicit_slice && t->sym && !t->sym->is_const_alias && t->sym->hw_reg >= 0) {
                return true;
            }
            MemOp mop;
            if (match_fast_mem_op(cg, t, &mop) && mop.size == 1) return true;
        }
    }
    {
        Node *rx = NULL;
        int64_t lo = 0, hi = 0;
        if (match_int_range_check(cond, &rx, &lo, &hi) &&
            rx->kind == N_IDENT && !rx->implicit_slice && rx->sym &&
            !rx->sym->is_const_alias && rx->sym->hw_reg >= 0) {
            return true;
        }
    }
    if (cond->kind == N_BINARY && cond->lhs && cond->rhs &&
        cond->lhs->type && cond->lhs->type->kind != TY_FLOAT && cond->lhs->type != &ty_str &&
        (cond->op == T_EQ || cond->op == T_NE || cond->op == T_LT ||
         cond->op == T_LE || cond->op == T_GT || cond->op == T_GE)) {
        bool lreg = (cond->lhs->kind == N_IDENT && !cond->lhs->implicit_slice && cond->lhs->sym &&
                     !cond->lhs->sym->is_const_alias && cond->lhs->sym->hw_reg >= 0);
        bool rreg = (cond->rhs->kind == N_IDENT && !cond->rhs->implicit_slice && cond->rhs->sym &&
                     !cond->rhs->sym->is_const_alias && cond->rhs->sym->hw_reg >= 0);
        int32_t imm = 0;
        if (lreg && (rreg || fits_imm32(cond->rhs, &imm))) return true;
        if (rreg && fits_imm32(cond->lhs, &imm)) return true;
        MemOp mop;
        if (lreg && match_fast_mem_op(cg, cond->rhs, &mop) && mop.size == 8) return true;
        if (rreg && match_fast_mem_op(cg, cond->lhs, &mop) && mop.size == 8) return true;
    }
    return false;
}

// Evaluates a condition accepted by `can_eval_cond_branchless` into RAX (0 or 1), preserving R8.
static void gen_cond_into_rax01(CG *cg, Node *cond) {
    if (cond->kind == N_UNARY && cond->op == T_BANG) {
        gen_cond_into_rax01(cg, cond->lhs);
        x_alu_ri(ALU_XOR, 0, RAX, 1);
        return;
    }
    if (cond->kind == N_IDENT && !cond->implicit_slice && cond->sym &&
        !cond->sym->is_const_alias && cond->sym->hw_reg >= 0 && cond->type == &ty_bool) {
        x_mov_rr(1, RAX, cond->sym->hw_reg);
        return;
    }
    {
        Node *t = NULL;
        uint32_t off = 0;
        if (match_u8_pred_lut(cg, cond, &t, &off)) {
            if (t->kind == N_IDENT && !t->implicit_slice && t->sym &&
                !t->sym->is_const_alias && t->sym->hw_reg >= 0) {
                x_lea_rip(RCX, SEC_RDATA, off);
                x_load_sib_sized(RAX, RCX, t->sym->hw_reg, 1, 1, false);
                return;
            }
            MemOp mop;
            if (match_fast_mem_op(cg, t, &mop) && mop.size == 1) {
                if (mop.is_sib) x_load_sib_disp_sized(RAX, mop.base, mop.index, mop.scale, mop.disp, 1, false);
                else            x_load_sized(RAX, mop.base, mop.disp, 1, false);
                x_lea_rip(RCX, SEC_RDATA, off);
                x_load_sib_sized(RAX, RCX, RAX, 1, 1, false);
                return;
            }
        }
    }
    {
        Node *rx = NULL;
        int64_t lo = 0, hi = 0;
        if (match_int_range_check(cond, &rx, &lo, &hi) &&
            rx->kind == N_IDENT && !rx->implicit_slice && rx->sym &&
            !rx->sym->is_const_alias && rx->sym->hw_reg >= 0) {
            int r = rx->sym->hw_reg;
            if (lo == 0) {
                x_alu_ri(ALU_CMP, 1, r, (int32_t)hi);
            } else {
                x_lea(RAX, r, (int32_t)(-lo));
                x_alu_ri(ALU_CMP, 1, RAX, (int32_t)(hi - lo));
            }
            x_setcc(CC_BE, RAX);
            x_movzx8(RAX, RAX);
            return;
        }
    }
    // Single integer comparison.
    int cc = CC_E;
    bool s = cond->lhs->type->is_signed;
    switch (cond->op) {
    case T_EQ: cc = CC_E; break;
    case T_NE: cc = CC_NE; break;
    case T_LT: cc = s ? CC_L  : CC_B;  break;
    case T_LE: cc = s ? CC_LE : CC_BE; break;
    case T_GT: cc = s ? CC_G  : CC_A;  break;
    case T_GE: cc = s ? CC_GE : CC_AE; break;
    default: break;
    }
    bool lreg = (cond->lhs->kind == N_IDENT && !cond->lhs->implicit_slice && cond->lhs->sym &&
                 !cond->lhs->sym->is_const_alias && cond->lhs->sym->hw_reg >= 0);
    bool rreg = (cond->rhs->kind == N_IDENT && !cond->rhs->implicit_slice && cond->rhs->sym &&
                 !cond->rhs->sym->is_const_alias && cond->rhs->sym->hw_reg >= 0);
    int32_t imm = 0;
    if (lreg && rreg) {
        x_alu_rr(ALU_CMP, 1, cond->lhs->sym->hw_reg, cond->rhs->sym->hw_reg);
    } else if (lreg && fits_imm32(cond->rhs, &imm)) {
        if (imm == 0) x_test_rr(1, cond->lhs->sym->hw_reg, cond->lhs->sym->hw_reg);
        else          x_alu_ri(ALU_CMP, 1, cond->lhs->sym->hw_reg, imm);
    } else if (rreg && fits_imm32(cond->lhs, &imm)) {
        x_mov_ri(RCX, (uint64_t)(int64_t)imm);
        x_alu_rr(ALU_CMP, 1, RCX, cond->rhs->sym->hw_reg);
    } else if (lreg) {
        MemOp mop;
        match_fast_mem_op(cg, cond->rhs, &mop);
        if (mop.is_sib) x_alu_rm_sib_disp(ALU_CMP, 1, cond->lhs->sym->hw_reg, mop.base, mop.index, mop.scale, mop.disp);
        else            x_alu_rm(ALU_CMP, 1, cond->lhs->sym->hw_reg, mop.base, mop.disp);
    } else {
        MemOp mop;
        match_fast_mem_op(cg, cond->lhs, &mop);
        if (mop.is_sib) x_alu_mr_sib_disp(ALU_CMP, 1, mop.base, mop.index, mop.scale, mop.disp, cond->rhs->sym->hw_reg);
        else            x_alu_mr(ALU_CMP, 1, mop.base, mop.disp, cond->rhs->sym->hw_reg);
    }
    x_setcc(cc, RAX);
    x_movzx8(RAX, RAX);
}

static bool is_cmov_val(Node *n) {
    if (!n) return false;
    if (n->kind == N_BOOL || n->is_const) return true;
    if (n->kind == N_IDENT && !n->implicit_slice && n->sym &&
        (n->sym->is_const_alias || n->sym->hw_reg >= 0)) {
        return true;
    }
    return false;
}

static void load_cmov_val(Node *n, int dst) {
    if (n->kind == N_BOOL) {
        x_mov_ri(dst, n->cval ? 1 : 0);
    } else if (n->is_const) {
        x_mov_ri(dst, norm_const_i64(n->cval, n->type));
    } else if (n->sym->is_const_alias) {
        x_mov_ri(dst, norm_const_i64(n->sym->cval, n->type));
    } else {
        x_mov_rr(1, dst, n->sym->hw_reg);
    }
}

static bool is_reg_inc1_stmt(Node *st, Symbol **out_sym, bool *out_sub) {
    if (!st || st->kind != N_ASSIGN || st->lhs || !st->sym ||
        st->sym->is_const_alias || st->sym->hw_reg < 0 ||
        !st->sym->type || st->sym->type->kind != TY_INT || st->sym->type->size != 8) {
        return false;
    }
    if ((st->op == T_PLUS_ASSIGN || st->op == T_MINUS_ASSIGN) &&
        st->rhs && st->rhs->is_const && st->rhs->cval == 1) {
        *out_sym = st->sym;
        *out_sub = (st->op == T_MINUS_ASSIGN);
        return true;
    }
    return false;
}

static bool is_reg_assign_simple(Node *st, Symbol **out_sym, Node **out_val) {
    if (!st || st->kind != N_ASSIGN || st->lhs || !st->sym || st->op != T_ASSIGN ||
        st->sym->is_const_alias || st->sym->hw_reg < 0 ||
        !st->sym->type || st->sym->type->kind == TY_FLOAT || !is_cmov_val(st->rhs)) {
        return false;
    }
    *out_sym = st->sym;
    *out_val = st->rhs;
    return true;
}

// Branchless if-conversion in `--release` using setcc + add/sub and cmovcc.
static bool try_gen_branchless_if(CG *cg, Node *n) {
    if (!cg->release || !n->body || n->body->kind != N_BLOCK) return false;
    if (!can_eval_cond_branchless(cg, n->cond)) return false;

    // Pattern 1: `if cond { r += 1 }` / `if cond { r -= 1 }`
    if (!n->els && n->body->list.len == 1) {
        Symbol *s = NULL;
        bool is_sub = false;
        if (is_reg_inc1_stmt(n->body->list.items[0], &s, &is_sub)) {
            gen_cond_into_rax01(cg, n->cond);
            x_alu_rr(is_sub ? ALU_SUB : ALU_ADD, 1, s->hw_reg, RAX);
            return true;
        }
        // Pattern 2a: `if cond { r = val }`
        Node *val = NULL;
        if (is_reg_assign_simple(n->body->list.items[0], &s, &val)) {
            gen_cond_into_rax01(cg, n->cond);
            load_cmov_val(val, RCX);
            x_test_rr(0, RAX, RAX);
            x_cmovcc(CC_NE, 1, s->hw_reg, RCX);
            return true;
        }
    }

    // Pattern 2b: `if cond { r = a } else { r = b }`
    if (n->els && n->els->kind == N_BLOCK && n->body->list.len == 1 && n->els->list.len == 1) {
        Symbol *s1 = NULL, *s2 = NULL;
        Node *v1 = NULL, *v2 = NULL;
        if (is_reg_assign_simple(n->body->list.items[0], &s1, &v1) &&
            is_reg_assign_simple(n->els->list.items[0], &s2, &v2) && s1 == s2) {
            gen_cond_into_rax01(cg, n->cond);
            load_cmov_val(v1, RCX);
            load_cmov_val(v2, RDX);
            x_test_rr(0, RAX, RAX);
            x_cmovcc(CC_E, 1, RCX, RDX);
            x_mov_rr(1, s1->hw_reg, RCX);
            return true;
        }
    }

    // Pattern 3: `if cond { r1 = c1 } else { if cond2 { r2 += 1; r1 = c2 } }`
    // (Speculative 2-register state-machine if-conversion, e.g. word/token boundary scanners).
    if (n->els && n->els->kind == N_BLOCK && n->body->list.len == 1 && n->els->list.len == 1 &&
        n->els->list.items[0]->kind == N_IF && !n->els->list.items[0]->els) {
        Node *inner = n->els->list.items[0];
        if (inner->body && inner->body->kind == N_BLOCK && inner->body->list.len == 2 &&
            can_eval_cond_branchless(cg, inner->cond)) {
            Symbol *s1 = NULL, *s1b = NULL, *s2 = NULL;
            Node *c1 = NULL, *c2 = NULL;
            bool is_sub = false;
            if (is_reg_assign_simple(n->body->list.items[0], &s1, &c1)) {
                Node *st0 = inner->body->list.items[0];
                Node *st1 = inner->body->list.items[1];
                bool matched = false;
                if (is_reg_inc1_stmt(st0, &s2, &is_sub) && is_reg_assign_simple(st1, &s1b, &c2) && s1b == s1) {
                    matched = true;
                } else if (is_reg_assign_simple(st0, &s1b, &c2) && is_reg_inc1_stmt(st1, &s2, &is_sub) && s1b == s1) {
                    matched = true;
                }
                if (matched && s1 != s2 && s1->hw_reg != s2->hw_reg &&
                    !node_reads_sym(c1, s1) && !node_reads_sym(c1, s2) &&
                    !node_reads_sym(c2, s1) && !node_reads_sym(c2, s2)) {
                    gen_cond_into_rax01(cg, n->cond);
                    x_mov_rr(1, R8, RAX);                 // R8 = cond (0/1)
                    gen_cond_into_rax01(cg, inner->cond); // RAX = cond2 (0/1), R8 preserved
                    x_mov_rr(1, RCX, R8);
                    x_alu_ri(ALU_XOR, 0, RCX, 1);
                    x_alu_rr(ALU_AND, 0, RAX, RCX);       // RAX = !cond && cond2
                    x_alu_rr(is_sub ? ALU_SUB : ALU_ADD, 1, s2->hw_reg, RAX);
                    load_cmov_val(c2, RCX);
                    x_test_rr(0, RAX, RAX);
                    x_cmovcc(CC_NE, 1, s1->hw_reg, RCX);
                    load_cmov_val(c1, RCX);
                    x_test_rr(0, R8, R8);
                    x_cmovcc(CC_NE, 1, s1->hw_reg, RCX);
                    return true;
                }
            }
        }
    }
    return false;
}

static void gen_stmt(CG *cg, Node *n) {
    switch (n->kind) {
    case N_VAR:
        if (n->rhs) {
            Node assign = {0};
            assign.kind = N_ASSIGN;
            assign.pos  = n->pos;
            assign.op   = T_ASSIGN;
            assign.sym  = n->sym;
            assign.type = n->type;
            assign.rhs  = n->rhs;
            gen_assign(cg, &assign);
        }
        return;

    case N_CONST:
    case N_TYPE_ALIAS:
        return;

    case N_ASSIGN:
        gen_assign(cg, n);
        return;

    case N_EXPR_STMT:
        gen_expr(cg, n->lhs);
        return;

    case N_DEFER:
        vec_push(cg->defers, n->body);
        return;

    case N_RETURN:
        if (n->lhs) {
            if (is_aggregate_type(cg->cur_ret_type)) {
                x_load(RAX, RBP, slot_disp(cg->cur_ret_ptr_slot));
                int addr_slot = push_temp(cg);
                gen_init_at_addr(cg, addr_slot, n->lhs, cg->cur_ret_type);
                cg->temp_depth--;
                if (cg->inline_depth == 0 && cg->defers.len > 0) {
                    emit_defers_from(cg, 0);
                }
                x_load(RAX, RBP, slot_disp(cg->cur_ret_ptr_slot));
            } else if (cg->cur_ret_type == &ty_str || cg->cur_ret_type->kind == TY_SLICE) {
                gen_collection_ptr_len(cg, n->lhs);
                if (cg->inline_depth == 0 && cg->defers.len > 0) {
                    int s_ptr = push_temp(cg);
                    x_mov_rr(1, RAX, RDX);
                    int s_len = push_temp(cg);
                    emit_defers_from(cg, 0);
                    pop_temp(cg, s_len, RDX);
                    pop_temp(cg, s_ptr, RAX);
                }
            } else {
                gen_expr(cg, n->lhs);
                if (cg->inline_depth == 0 && cg->defers.len > 0) {
                    int ret_slot = push_temp(cg);
                    emit_defers_from(cg, 0);
                    pop_temp(cg, ret_slot, RAX);
                }
            }
        } else if (cg->inline_depth == 0 && cg->defers.len > 0) {
            emit_defers_from(cg, 0);
        }
        if (!(n == cg->last_top_stmt && (cg->inline_depth > 0 || cg->defers.len == 0) &&
              cg->num_cold_ret_stubs == cg->cold_stub_base)) {
            x_jmp(cg->cur_epilogue);
        }
        return;

    case N_BREAK:
        if (cg->defers.len > n->target->defer_depth) {
            emit_defers_from(cg, n->target->defer_depth);
        }
        x_jmp(n->target->label_break);
        return;

    case N_CONTINUE:
        if (cg->defers.len > n->target->defer_depth) {
            emit_defers_from(cg, n->target->defer_depth);
        }
        x_jmp(n->target->label_continue);
        return;

    case N_IF: {
        if (try_gen_branchless_if(cg, n)) {
            return;
        }
        // Direct conditional jump for single-statement control-transfer bodies (`if c { break }`, etc.).
        if (!n->els && n->body && n->body->kind == N_BLOCK && n->body->list.len == 1) {
            Node *st = n->body->list.items[0];
            if (st->kind == N_BREAK && cg->defers.len == st->target->defer_depth) {
                gen_cond_jump(cg, n->cond, st->target->label_break, true);
                return;
            }
            if (st->kind == N_CONTINUE && cg->defers.len == st->target->defer_depth) {
                gen_cond_jump(cg, n->cond, st->target->label_continue, true);
                return;
            }
            if (st->kind == N_RETURN && !st->lhs && (cg->inline_depth > 0 || cg->defers.len == 0)) {
                gen_cond_jump(cg, n->cond, cg->cur_epilogue, true);
                return;
            }
            // Sink early `return expr` out of hot loops so the hot path falls straight through.
            if (cg->loop_depth > 0 && st->kind == N_RETURN && st->lhs &&
                (cg->inline_depth > 0 || cg->defers.len == 0) &&
                cg->num_cold_ret_stubs < 16) {
                int l_cold = x_label();
                gen_cond_jump(cg, n->cond, l_cold, true);
                cg->cold_ret_stubs[cg->num_cold_ret_stubs].label = l_cold;
                cg->cold_ret_stubs[cg->num_cold_ret_stubs].ret_stmt = st;
                cg->num_cold_ret_stubs++;
                return;
            }
        }
        int l_else = x_label(), l_end = x_label();
        gen_cond_jump(cg, n->cond, n->els ? l_else : l_end, false);
        gen_block(cg, n->body);
        if (n->els) {
            x_jmp(l_end);
            x_bind(l_else);
            if (n->els->kind == N_IF) gen_stmt(cg, n->els);
            else                      gen_block(cg, n->els);
        }
        x_bind(l_end);
        return;
    }

    case N_MATCH: {
        int l_end = x_label();
        int l_else = n->els ? x_label() : l_end;
        int *l_arms = n->list.len ? xmalloc((size_t)n->list.len * sizeof(int)) : NULL;
        for (int i = 0; i < n->list.len; i++) l_arms[i] = x_label();
        bool is_tagged_enum = (n->cond->type->kind == TY_ENUM && n->cond->type->is_tagged);
        if (n->cond->type == &ty_str) {
            gen_expr(cg, n->cond); // RAX = ptr, RDX = len
            bool has_long = false;
            int min_len = INT32_MAX, max_len = -1, total_pats = 0;
            for (int i = 0; i < n->list.len; i++) {
                Node *arm = n->list.items[i];
                for (int j = 0; j < arm->list.len; j++) {
                    int pl = arm->list.items[j]->str_len;
                    if (pl > 8) has_long = true;
                    if (pl < min_len) min_len = pl;
                    if (pl > max_len) max_len = pl;
                    total_pats++;
                }
            }
            if (!has_long && total_pats >= 4 && max_len >= min_len && (max_len - min_len) <= 8) {
                // O(1) length jump-table dispatch + inline 0..8-byte literal compares!
                x_mov_rr(1, R10, RAX); // R10 = ptr
                x_mov_rr(1, R11, RDX); // R11 = len
                int span = max_len - min_len;
                if (min_len == 0) x_mov_rr(1, RAX, R11);
                else              x_lea(RAX, R11, -min_len);
                x_alu_ri(ALU_CMP, 1, RAX, span);
                x_jcc(CC_A, l_else);

                int l_buckets[9];
                bool has_bucket[9] = {0};
                for (int i = 0; i < n->list.len; i++) {
                    Node *arm = n->list.items[i];
                    for (int j = 0; j < arm->list.len; j++) {
                        has_bucket[arm->list.items[j]->str_len - min_len] = true;
                    }
                }
                for (int b = 0; b <= span; b++) {
                    l_buckets[b] = has_bucket[b] ? x_label() : l_else;
                }
                int l_jbase = x_label();
                buf_align(&cg->strings, 4);
                uint32_t jtbl_off = (uint32_t)cg->strings.len;
                for (int b = 0; b <= span; b++) {
                    uint32_t eoff = (uint32_t)cg->strings.len;
                    buf_u32(&cg->strings, 0);
                    add_jtbl_fixup(cg, eoff, l_buckets[b], l_jbase);
                }
                x_lea_label(RCX, l_jbase);
                x_lea_rip(RDX, SEC_RDATA, jtbl_off);
                x_load_sib_sized(RAX, RDX, RAX, 4, 4, true);
                x_alu_rr(ALU_ADD, 1, RCX, RAX);
                x_jmp_reg(RCX);
                x_bind(l_jbase);
                for (int b = 0; b <= span; b++) {
                    if (!has_bucket[b]) continue;
                    x_bind(l_buckets[b]);
                    int blen = min_len + b;
                    for (int i = 0; i < n->list.len; i++) {
                        Node *arm = n->list.items[i];
                        for (int j = 0; j < arm->list.len; j++) {
                            Node *pat = arm->list.items[j];
                            if (pat->str_len == blen) {
                                emit_str_lit_cmp_jump(R10, R11, pat->str, blen, l_arms[i], true, true);
                            }
                        }
                    }
                    x_jmp(l_else);
                }
            } else if (!has_long) {
                x_mov_rr(1, R10, RAX);
                x_mov_rr(1, R11, RDX);
                for (int i = 0; i < n->list.len; i++) {
                    Node *arm = n->list.items[i];
                    for (int j = 0; j < arm->list.len; j++) {
                        Node *pat = arm->list.items[j];
                        emit_str_lit_cmp_jump(R10, R11, pat->str, pat->str_len, l_arms[i], true, false);
                    }
                }
                x_jmp(l_else);
            } else {
                x_store(RBP, slot_disp(n->slot_start), RAX);
                x_store(RBP, slot_disp(n->slot_end), RDX);
                for (int i = 0; i < n->list.len; i++) {
                    Node *arm = n->list.items[i];
                    for (int j = 0; j < arm->list.len; j++) {
                        Node *pat = arm->list.items[j];
                        if (pat->str_len <= 8) {
                            x_load(R10, RBP, slot_disp(n->slot_start));
                            x_load(R11, RBP, slot_disp(n->slot_end));
                            emit_str_lit_cmp_jump(R10, R11, pat->str, pat->str_len, l_arms[i], true, false);
                        } else {
                            uint32_t off = add_string(cg, pat->str, pat->str_len);
                            x_load(RCX, RBP, slot_disp(n->slot_start));
                            x_load(RDX, RBP, slot_disp(n->slot_end));
                            x_lea_rip(R8, SEC_RDATA, off);
                            x_mov_ri(R9, (uint64_t)pat->str_len);
                            x_call(cg->rt_str_eq);
                            x_test_rr(0, RAX, RAX);
                            x_jcc(CC_NE, l_arms[i]);
                        }
                    }
                }
                x_jmp(l_else);
            }
        } else {
            int scrut_reg = RAX;
            if (is_tagged_enum) {
                gen_expr(cg, n->cond); // RAX = base address of tagged union
                x_store(RBP, slot_disp(n->slot_start), RAX);
                x_load_sized(RAX, RAX, 0, 4, true); // RAX = 32-bit variant tag
            } else if (n->cond->kind == N_IDENT && !n->cond->implicit_slice && n->cond->sym->hw_reg >= 0) {
                scrut_reg = n->cond->sym->hw_reg;
            } else {
                gen_expr(cg, n->cond);
            }
            // Check if patterns form a dense integer/enum range suitable for an O(1) jump table.
            int64_t min_v = INT64_MAX, max_v = INT64_MIN;
            int total_pats = 0;
            bool all_const = true;
            for (int i = 0; i < n->list.len && all_const; i++) {
                Node *arm = n->list.items[i];
                for (int j = 0; j < arm->list.len; j++) {
                    Node *pat = arm->list.items[j];
                    int64_t v = (int64_t)pat->cval;
                    if (v < min_v) min_v = v;
                    if (v > max_v) max_v = v;
                    total_pats++;
                }
            }
            if (all_const && total_pats >= 4 && max_v >= min_v &&
                (uint64_t)max_v - (uint64_t)min_v <= 64 &&
                min_v >= INT32_MIN + 1 && min_v <= INT32_MAX) {
                int span = (int)((uint64_t)max_v - (uint64_t)min_v);
                if (min_v == 0) {
                    if (scrut_reg != RAX) x_mov_rr(1, RAX, scrut_reg);
                } else {
                    x_lea(RAX, scrut_reg, (int32_t)(-min_v));
                }
                x_alu_ri(ALU_CMP, 1, RAX, span);
                x_jcc(CC_A, l_else);

                int l_jbase = x_label();
                int *slot_lbl = xmalloc((size_t)(span + 1) * sizeof(int));
                for (int k = 0; k <= span; k++) slot_lbl[k] = l_else;
                for (int i = n->list.len - 1; i >= 0; i--) {
                    Node *arm = n->list.items[i];
                    for (int j = 0; j < arm->list.len; j++) {
                        int k = (int)((int64_t)arm->list.items[j]->cval - min_v);
                        slot_lbl[k] = l_arms[i];
                    }
                }
                buf_align(&cg->strings, 4);
                uint32_t jtbl_off = (uint32_t)cg->strings.len;
                for (int k = 0; k <= span; k++) {
                    uint32_t eoff = (uint32_t)cg->strings.len;
                    buf_u32(&cg->strings, 0);
                    add_jtbl_fixup(cg, eoff, slot_lbl[k], l_jbase);
                }
                free(slot_lbl);
                x_lea_label(RCX, l_jbase);
                x_lea_rip(RDX, SEC_RDATA, jtbl_off);
                x_load_sib_sized(RAX, RDX, RAX, 4, 4, true);
                x_alu_rr(ALU_ADD, 1, RCX, RAX);
                x_jmp_reg(RCX);
                x_bind(l_jbase);
            } else {
                for (int i = 0; i < n->list.len; i++) {
                    Node *arm = n->list.items[i];
                    for (int j = 0; j < arm->list.len; j++) {
                        Node *pat = arm->list.items[j];
                        int32_t imm32 = 0;
                        if (fits_imm32(pat, &imm32)) {
                            x_alu_ri(ALU_CMP, 1, scrut_reg, imm32);
                        } else {
                            x_mov_ri(RCX, (uint64_t)(int64_t)pat->cval);
                            x_alu_rr(ALU_CMP, 1, scrut_reg, RCX);
                        }
                        x_jcc(CC_E, l_arms[i]);
                    }
                }
                x_jmp(l_else);
            }
        }
        for (int i = 0; i < n->list.len; i++) {
            x_bind(l_arms[i]);
            Node *arm = n->list.items[i];
            if (is_tagged_enum && arm->sym) {
                Symbol *bs = arm->sym;
                Type *bt = bs->type;
                x_load(RAX, RBP, slot_disp(n->slot_start));
                x_alu_ri(ALU_ADD, 1, RAX, n->cond->type->payload_offset);
                if (bt->kind == TY_ARRAY || is_aggregate_type(bt)) {
                    x_push(RSI);
                    x_push(RDI);
                    x_mov_rr(1, RSI, RAX);
                    x_lea(RDI, RBP, slot_disp(bs->slot));
                    x_mov_ri(RCX, (uint64_t)bt->size);
                    x_rep_movsb();
                    x_pop(RDI);
                    x_pop(RSI);
                } else if (bt == &ty_str || bt->kind == TY_SLICE) {
                    x_load(RDX, RAX, 8);
                    x_load(RAX, RAX, 0);
                    store_var(bs, RAX);
                } else {
                    x_load_sized(RAX, RAX, 0, bt->size, bt->is_signed);
                    store_var(bs, RAX);
                }
            }
            gen_block(cg, arm->body);
            x_jmp(l_end);
        }
        if (n->els) {
            x_bind(l_else);
            gen_block(cg, n->els);
        }
        x_bind(l_end);
        free(l_arms);
        return;
    }

    case N_LOOP_INF: {
        int l_top = x_label(), l_brk = x_label();
        n->label_continue = l_top;
        n->label_break    = l_brk;
        n->defer_depth    = cg->defers.len;
        cg->loop_depth++;
        x_align_loop(16);
        x_bind(l_top);
        gen_block(cg, n->body);
        x_jmp(l_top);
        x_bind(l_brk);
        cg->loop_depth--;
        return;
    }

    case N_LOOP_COND: {
        int l_cond = x_label(), l_brk = x_label();
        n->label_continue = l_cond;
        n->label_break    = l_brk;
        n->defer_depth    = cg->defers.len;

        // Hoist up to 3 loop-invariant f64 constants into volatile XMM5..XMM3 inside call-free loops.
        bool hoisted = false;
        if (cg->num_hoisted_fconst == 0 && !node_has_any_call(n->cond) && !node_has_any_call(n->body)) {
            uint64_t fcs[3];
            int nfc = 0;
            collect_loop_f64_consts(n->cond, fcs, &nfc);
            collect_loop_f64_consts(n->body, fcs, &nfc);
            if (nfc > 0) {
                for (int i = 0; i < nfc; i++) {
                    int xr = 5 - i; // XMM5, XMM4, XMM3
                    x_load_sd_rip(xr, SEC_RDATA, add_f64_const(cg, fcs[i]));
                    cg->hoisted_fconst[i].bits = fcs[i];
                    cg->hoisted_fconst[i].xmm  = xr;
                }
                cg->num_hoisted_fconst = nfc;
                cg->xmm_eval_limit = 5 - nfc;
                hoisted = true;
            }
        }

        // Detect safe signed `i32` counter `loop it < bound { ... it += 1 }` (cannot overflow i32).
        Symbol *saved_no_ovf = cg->no_ovf_inc_sym;
        if (cg->release && n->cond && n->cond->kind == N_BINARY && n->cond->op == T_LT &&
            n->cond->lhs->kind == N_IDENT && !n->cond->lhs->implicit_slice &&
            n->cond->lhs->sym && !n->cond->lhs->sym->is_const_alias &&
            n->cond->lhs->sym->hw_reg >= 0 && n->cond->lhs->type == &ty_i32 &&
            n->cond->rhs && n->cond->rhs->type == &ty_i32 &&
            !n->cond->lhs->sym->addr_taken) {
            bool only_inc1 = true;
            if (count_sym_writes_check_inc1(n->body, n->cond->lhs->sym, &only_inc1) == 1 && only_inc1) {
                cg->no_ovf_inc_sym = n->cond->lhs->sym;
            }
        }

        cg->loop_depth++;
        if (count_ast_nodes(n->cond, 16) <= 16) {
            int l_body = x_label();
            gen_cond_jump(cg, n->cond, l_brk, false);
            x_align_loop(16);
            x_bind(l_body);
            gen_block(cg, n->body);
            x_bind(l_cond);
            gen_cond_jump(cg, n->cond, l_body, true);
            x_bind(l_brk);
        } else {
            x_align_loop(16);
            x_bind(l_cond);
            gen_cond_jump(cg, n->cond, l_brk, false);
            gen_block(cg, n->body);
            x_jmp(l_cond);
            x_bind(l_brk);
        }
        cg->loop_depth--;
        cg->no_ovf_inc_sym = saved_no_ovf;
        if (hoisted) {
            cg->num_hoisted_fconst = 0;
            cg->xmm_eval_limit = 5;
        }
        return;
    }

    case N_LOOP_RANGE:
        cg->loop_depth++;
        gen_range_loop(cg, n);
        cg->loop_depth--;
        return;

    case N_LOOP_ITER:
        cg->loop_depth++;
        gen_iter_loop(cg, n);
        cg->loop_depth--;
        return;

    case N_LOOP_C: {
        int l_cond = x_label(), l_cont = x_label(), l_brk = x_label();
        n->label_continue = l_cont;
        n->label_break    = l_brk;
        gen_stmt(cg, n->init);
        n->defer_depth    = cg->defers.len;
        cg->loop_depth++;
        x_align_loop(16);
        x_bind(l_cond);
        gen_cond_jump(cg, n->cond, l_brk, false);
        gen_block(cg, n->body);
        x_bind(l_cont);
        gen_assign(cg, n->step);
        x_jmp(l_cond);
        x_bind(l_brk);
        cg->loop_depth--;
        return;
    }

    case N_BLOCK:
        gen_block(cg, n);
        return;

    default:
        die("internal error: unhandled statement in codegen");
    }
}

static bool is_reg_scalar_type(Type *t);

static bool is_speculative_safe_expr(CG *cg, Node *n) {
    if (!n) return false;
    if (n->is_const) return true;
    switch (n->kind) {
    case N_INT:
    case N_BOOL:
    case N_NULL:
    case N_FLOAT:
        return true;
    case N_IDENT:
        return !n->implicit_slice && n->sym &&
               (n->sym->kind == SYM_VAR || n->sym->kind == SYM_PARAM || n->sym->kind == SYM_CONST) &&
               is_reg_scalar_type(n->sym->type);
    case N_UNARY:
        return cg->release && n->type->kind != TY_FLOAT &&
               (n->op == T_MINUS || n->op == T_TILDE || n->op == T_BANG) &&
               is_speculative_safe_expr(cg, n->lhs);
    case N_BINARY:
        if (!cg->release || !n->type || n->type->kind != TY_INT) return false;
        if (n->op == T_SLASH || n->op == T_PERCENT || n->op == T_ANDAND || n->op == T_OROR) {
            return false;
        }
        return is_speculative_safe_expr(cg, n->lhs) && is_speculative_safe_expr(cg, n->rhs);
    default:
        return false;
    }
}

static bool try_gen_branchless_return_chain(CG *cg, Node *b) {
    if (!b || cg->defers.len > 0 || !cg->cur_ret_type || !is_reg_scalar_type(cg->cur_ret_type)) {
        return false;
    }
    if (b->list.len < 2 || b->list.len > 5) return false;

    Node *last = b->list.items[b->list.len - 1];
    if (!last || last->kind != N_RETURN || !last->lhs || !is_speculative_safe_expr(cg, last->lhs)) {
        return false;
    }

    for (int i = 0; i < b->list.len - 1; i++) {
        Node *st = b->list.items[i];
        if (!st || st->kind != N_IF || st->els || !st->body || st->body->kind != N_BLOCK ||
            st->body->list.len != 1) {
            return false;
        }
        Node *ret = st->body->list.items[0];
        if (!ret || ret->kind != N_RETURN || !ret->lhs || !is_simple_expr(ret->lhs)) {
            return false;
        }
        Node *cond = st->cond;
        if (!cond || cond->kind != N_BINARY || !cond->lhs || !cond->lhs->type ||
            cond->lhs->type->kind == TY_FLOAT || cond->lhs->type == &ty_str ||
            cond->lhs->type->kind == TY_SLICE ||
            (cond->op != T_EQ && cond->op != T_NE && cond->op != T_LT &&
             cond->op != T_LE && cond->op != T_GT && cond->op != T_GE)) {
            return false;
        }
        int32_t dummy = 0;
        if (!is_simple_expr(cond->lhs) ||
            !(fits_imm32(cond->rhs, &dummy) || is_simple_expr(cond->rhs))) {
            return false;
        }
    }

    if (is_simple_expr(last->lhs)) gen_simple_into_reg(last->lhs, RAX);
    else                             gen_expr(cg, last->lhs);

    for (int i = b->list.len - 2; i >= 0; i--) {
        Node *st = b->list.items[i];
        Node *cond = st->cond;
        Node *val = st->body->list.items[0]->lhs;
        int cc = CC_E;
        bool s = cond->lhs->type->is_signed;
        switch (cond->op) {
        case T_EQ: cc = CC_E; break;
        case T_NE: cc = CC_NE; break;
        case T_LT: cc = s ? CC_L  : CC_B;  break;
        case T_LE: cc = s ? CC_LE : CC_BE; break;
        case T_GT: cc = s ? CC_G  : CC_A;  break;
        case T_GE: cc = s ? CC_GE : CC_AE; break;
        default: break;
        }

        // Load candidate value BEFORE `cmp` because `x_mov_ri(RDX, 0)` emits `xor` (clobbers EFLAGS).
        gen_simple_into_reg(val, RDX);

        int lreg = RCX;
        if (cond->lhs->kind == N_IDENT && !cond->lhs->implicit_slice &&
            !cond->lhs->sym->is_const_alias && cond->lhs->sym->hw_reg >= 0) {
            lreg = cond->lhs->sym->hw_reg;
        } else {
            gen_simple_into_reg(cond->lhs, RCX);
        }

        int32_t imm32 = 0;
        if (fits_imm32(cond->rhs, &imm32)) {
            x_alu_ri(ALU_CMP, 1, lreg, imm32);
        } else if (cond->rhs->kind == N_IDENT && !cond->rhs->implicit_slice &&
                   !cond->rhs->sym->is_const_alias && cond->rhs->sym->hw_reg >= 0) {
            x_alu_rr(ALU_CMP, 1, lreg, cond->rhs->sym->hw_reg);
        } else {
            gen_simple_into_reg(cond->rhs, R8);
            x_alu_rr(ALU_CMP, 1, lreg, R8);
        }
        x_cmovcc(cc, 1, RAX, RDX);
    }
    return true;
}

static void gen_block(CG *cg, Node *b) {
    if (b == cg->cur_top_block && try_gen_branchless_return_chain(cg, b)) {
        return;
    }
    int defer_mark = cg->defers.len;
    for (int i = 0; i < b->list.len; i++) {
        gen_stmt(cg, b->list.items[i]);
    }
    if (cg->defers.len > defer_mark) {
        bool ends_jump = false;
        if (b->list.len > 0) {
            NodeKind lk = b->list.items[b->list.len - 1]->kind;
            if (lk == N_RETURN || lk == N_BREAK || lk == N_CONTINUE) {
                ends_jump = true;
            }
        }
        if (!ends_jump) {
            emit_defers_from(cg, defer_mark);
        }
        cg->defers.len = defer_mark;
    }
}

// ---------------------------------------------------------------------------
// Native AST Function Inlining & Parameter Register/Slot Aliasing
// ---------------------------------------------------------------------------

static bool node_modifies_or_addrs_sym(Node *n, Symbol *s) {
    if (!n) return false;
    if (n->kind == N_ASSIGN) {
        if (n->sym == s) return true;
        Node *base = n->lhs;
        while (base && (base->kind == N_FIELD || base->kind == N_INDEX)) {
            base = base->lhs;
        }
        if (base && base->kind == N_IDENT && base->sym == s) return true;
    }
    if (n->kind == N_ADDR) {
        Node *base = n->lhs;
        while (base && (base->kind == N_FIELD || base->kind == N_INDEX)) {
            base = base->lhs;
        }
        if (base && base->kind == N_IDENT && base->sym == s) return true;
    }
    if (node_modifies_or_addrs_sym(n->lhs, s)) return true;
    if (node_modifies_or_addrs_sym(n->rhs, s)) return true;
    if (node_modifies_or_addrs_sym(n->cond, s)) return true;
    if (node_modifies_or_addrs_sym(n->body, s)) return true;
    if (node_modifies_or_addrs_sym(n->els, s)) return true;
    if (node_modifies_or_addrs_sym(n->lo, s)) return true;
    if (node_modifies_or_addrs_sym(n->hi, s)) return true;
    if (node_modifies_or_addrs_sym(n->by, s)) return true;
    if (node_modifies_or_addrs_sym(n->init, s)) return true;
    if (node_modifies_or_addrs_sym(n->step, s)) return true;
    for (int i = 0; i < n->list.len; i++) {
        if (node_modifies_or_addrs_sym(n->list.items[i], s)) return true;
    }
    return false;
}

static bool check_inline_body(Node *n, int *count, bool allow_loop, int *loop_count, bool *has_call) {
    if (!n) return true;
    int limit = allow_loop ? 60 : 40;
    if (++(*count) > limit) return false;
    if (n->kind == N_DEFER || n->kind == N_TRY ||
        n->kind == N_LOOP_INF || n->kind == N_LOOP_ITER || n->kind == N_LOOP_C) {
        return false;
    }
    if (n->kind == N_LOOP_COND || n->kind == N_LOOP_RANGE) {
        if (!allow_loop || ++(*loop_count) > 1) return false;
    }
    if (n->kind == N_CALL && n->builtin == 0) {
        *has_call = true;
    }
    if (!check_inline_body(n->lhs, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->rhs, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->cond, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->body, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->els, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->lo, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->hi, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->by, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->init, count, allow_loop, loop_count, has_call)) return false;
    if (!check_inline_body(n->step, count, allow_loop, loop_count, has_call)) return false;
    for (int i = 0; i < n->list.len; i++) {
        if (!check_inline_body(n->list.items[i], count, allow_loop, loop_count, has_call)) return false;
    }
    return true;
}

static bool can_inline_fn(CG *cg, Node *callee) {
    if (!callee || callee->is_extern || !callee->body) return false;
    if (cg->scratch_depth > 0) return false;
    if (is_aggregate_type(callee->type)) return false;
    if (callee == cg->cur_fn || cg->inline_depth >= 2) return false;
    for (int i = 0; i < cg->inline_depth; i++) {
        if (cg->inline_stack[i] == callee) return false;
    }
    for (int i = 0; i < callee->list.len; i++) {
        Symbol *ps = callee->list.items[i]->sym;
        if ((ps->type->kind == TY_ARRAY || is_aggregate_type(ps->type)) &&
            node_modifies_or_addrs_sym(callee->body, ps)) {
            return false;
        }
    }
    bool allow_loop = cg->release && cg->inline_depth == 0;
    int count = 0;
    int loop_count = 0;
    bool has_call = false;
    if (!check_inline_body(callee->body, &count, allow_loop, &loop_count, &has_call)) return false;
    if (loop_count > 0 && has_call) {
        // Allow fast-path/slow-path helpers whose first statement is an early-return guard
        // (e.g. `StringBuilder.ensure`, `Vec.reserve`) so callers skip the call on the hot path.
        bool fast_guard = (callee->body->kind == N_BLOCK && callee->body->list.len >= 2 &&
                           callee->body->list.items[0]->kind == N_IF &&
                           !callee->body->list.items[0]->els &&
                           callee->body->list.items[0]->body &&
                           callee->body->list.items[0]->body->kind == N_BLOCK &&
                           callee->body->list.items[0]->body->list.len == 1 &&
                           callee->body->list.items[0]->body->list.items[0]->kind == N_RETURN);
        if (!fast_guard) return false;
    }
    return true;
}

// Conservatively marks every symbol whose address is taken (`&x`, `&x.f`, `&x[i]`) inside `n`.
// Needed before inlining: `addr_taken` is otherwise only computed when the callee itself is
// compiled, which may happen after its callers.
static void mark_addr_taken_syms(Node *n) {
    if (!n) return;
    if (n->kind == N_ADDR) {
        Node *base = n->lhs;
        while (base && (base->kind == N_FIELD || base->kind == N_INDEX)) {
            base = base->lhs;
        }
        if (base && base->kind == N_IDENT && base->sym) base->sym->addr_taken = true;
    }
    mark_addr_taken_syms(n->lhs);
    mark_addr_taken_syms(n->rhs);
    mark_addr_taken_syms(n->cond);
    mark_addr_taken_syms(n->body);
    mark_addr_taken_syms(n->els);
    mark_addr_taken_syms(n->lo);
    mark_addr_taken_syms(n->hi);
    mark_addr_taken_syms(n->by);
    mark_addr_taken_syms(n->init);
    mark_addr_taken_syms(n->step);
    for (int i = 0; i < n->list.len; i++) {
        mark_addr_taken_syms(n->list.items[i]);
    }
}

static bool is_reg_scalar_type(Type *t) {
    return t && (t->kind == TY_INT || (t->kind == TY_ENUM && !t->is_tagged) ||
                 t->kind == TY_BOOL || t->kind == TY_FLOAT || t->kind == TY_PTR || t->kind == TY_FN);
}

static void shift_node_slots(CG *cg, Node *n, int delta) {
    if (!n) return;
    if (n->slot_start > 0) n->slot_start += delta;
    if (n->slot_end > 0)   n->slot_end   += delta;
    if (n->slot_step > 0)  n->slot_step  += delta;

    switch (n->kind) {
    case N_VAR:
        if (n->sym) {
            n->sym->slot += delta;
            n->sym->is_const_alias = false;
            n->sym->alias_of = NULL;
            n->sym->known_nonneg = false;
            n->sym->hw_reg = -1;
            n->sym->xmm_reg = -1;
            if (delta > 0 && cg && !n->sym->addr_taken && is_reg_scalar_type(n->sym->type)) {
                if (n->sym->type == &ty_f64 && cg->num_free_xmm > 0) {
                    n->sym->xmm_reg = cg->free_xmm_regs[--cg->num_free_xmm];
                } else if (cg->num_free_callee > 0 &&
                           (n->sym->type != &ty_f64 || cg->num_free_xmm == 0)) {
                    n->sym->hw_reg = cg->free_callee_regs[--cg->num_free_callee];
                }
            }
        }
        break;
    case N_LOOP_RANGE:
        if (n->sym) {
            n->sym->slot += delta;
            n->sym->hw_reg = -1;
            n->sym->xmm_reg = -1;
            n->sym->alias_of = NULL;
            n->sym->known_nonneg = false;
            n->sym->is_const_alias = false;
            if (delta > 0 && cg && !n->sym->addr_taken && is_reg_scalar_type(n->sym->type) &&
                n->sym->type->kind != TY_FLOAT && cg->num_free_callee > 0) {
                n->sym->hw_reg = cg->free_callee_regs[--cg->num_free_callee];
            }
        }
        break;
    case N_MATCH_ARM:
        if (n->sym) {
            n->sym->slot += delta;
            n->sym->hw_reg = -1;
            n->sym->xmm_reg = -1;
            n->sym->alias_of = NULL;
            n->sym->known_nonneg = false;
            n->sym->is_const_alias = false;
        }
        break;
    case N_LOOP_ITER:
        if (n->sym) {
            n->sym->slot += delta;
            n->sym->hw_reg = -1;
            n->sym->xmm_reg = -1;
            n->sym->alias_of = NULL;
            n->sym->known_nonneg = false;
            n->sym->is_const_alias = false;
        }
        if (n->sym2) {
            n->sym2->slot += delta;
            n->sym2->hw_reg = -1;
            n->sym2->xmm_reg = -1;
            n->sym2->alias_of = NULL;
            n->sym2->known_nonneg = false;
            n->sym2->is_const_alias = false;
        }
        break;
    default:
        break;
    }

    shift_node_slots(cg, n->lhs, delta);
    shift_node_slots(cg, n->rhs, delta);
    shift_node_slots(cg, n->cond, delta);
    shift_node_slots(cg, n->body, delta);
    shift_node_slots(cg, n->els, delta);
    shift_node_slots(cg, n->lo, delta);
    shift_node_slots(cg, n->hi, delta);
    shift_node_slots(cg, n->by, delta);
    shift_node_slots(cg, n->init, delta);
    shift_node_slots(cg, n->step, delta);
    for (int i = 0; i < n->list.len; i++) {
        shift_node_slots(cg, n->list.items[i], delta);
    }
}

static void gen_inline_call(CG *cg, Node *n, Node *callee) {
    int nargs = n->list.len;
    int delta = cg->base_slots + cg->temp_depth;
    cg->temp_depth += callee->num_slots;
    if (cg->temp_depth > cg->max_temp_depth) {
        cg->max_temp_depth = cg->temp_depth;
    }
    int saved_free_callee = cg->num_free_callee;
    int saved_free_xmm    = cg->num_free_xmm;

    int *orig_slot       = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;
    int *orig_hw         = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;
    int *orig_xmm        = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;
    Symbol **orig_alias  = nargs ? xmalloc((size_t)nargs * sizeof(Symbol *)) : NULL;
    bool *orig_nonneg    = nargs ? xmalloc((size_t)nargs * sizeof(bool)) : NULL;
    bool *orig_const     = nargs ? xmalloc((size_t)nargs * sizeof(bool)) : NULL;
    i128 *orig_cval      = nargs ? xmalloc((size_t)nargs * sizeof(i128)) : NULL;
    double *orig_fval    = nargs ? xmalloc((size_t)nargs * sizeof(double)) : NULL;
    bool *aliased        = nargs ? xcalloc((size_t)nargs, sizeof(bool)) : NULL;
    bool *const_aliased  = nargs ? xcalloc((size_t)nargs, sizeof(bool)) : NULL;
    int *param_reg       = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;
    int *param_xmm       = nargs ? xmalloc((size_t)nargs * sizeof(int)) : NULL;

    // 1. Classify arguments (constant-aliased, caller-sym-aliased, or evaluated).
    for (int i = 0; i < nargs; i++) {
        Symbol *ps = callee->list.items[i]->sym;
        Node *arg  = n->list.items[i];
        orig_slot[i]   = ps->slot;
        orig_hw[i]     = ps->hw_reg;
        orig_xmm[i]    = ps->xmm_reg;
        orig_alias[i]  = ps->alias_of;
        orig_nonneg[i] = ps->known_nonneg;
        orig_const[i]  = ps->is_const_alias;
        orig_cval[i]   = ps->cval;
        orig_fval[i]   = ps->fval;
        param_reg[i]   = -1;
        param_xmm[i]   = -1;

        bool unmodified = !node_modifies_or_addrs_sym(callee->body, ps);
        if (unmodified && is_reg_scalar_type(ps->type) &&
            (arg->is_const || (arg->kind == N_IDENT && !arg->implicit_slice && arg->sym && arg->sym->is_const_alias))) {
            const_aliased[i] = true;
            continue;
        }
        if (unmodified && arg->kind == N_IDENT && !arg->implicit_slice && arg->sym) {
            Symbol *as = arg->sym;
            if ((as->kind == SYM_VAR || as->kind == SYM_PARAM) && !as->is_global && !as->addr_taken &&
                as->type == ps->type && ps->type->kind != TY_ARRAY && !is_aggregate_type(ps->type)) {
                aliased[i] = true;
                continue;
            }
        }
    }

    // Evaluate non-aliased arguments (into a free callee-saved XMM/GPR register when safe, or target_slot).
    for (int i = 0; i < nargs; i++) {
        if (aliased[i] || const_aliased[i]) continue;
        Symbol *ps = callee->list.items[i]->sym;
        Node *arg  = n->list.items[i];
        bool unmodified = !node_modifies_or_addrs_sym(callee->body, ps);
        if (unmodified && ps->type == &ty_f64 && cg->num_free_xmm > 0) {
            int xr = cg->free_xmm_regs[--cg->num_free_xmm];
            param_xmm[i] = xr;
            uint64_t fbits = 0;
            if (is_direct_xmm_const(arg, &fbits)) {
                if (fbits == 0) x_xorpd(xr, xr);
                else            x_load_sd_rip(xr, SEC_RDATA, add_f64_const(cg, fbits));
            } else if (is_direct_xmm_reg(arg)) {
                x_movsd_rr(xr, arg->sym->xmm_reg);
            } else if (can_eval_xmm(cg, arg, 0)) {
                gen_float_xmm(cg, arg, 0);
                x_movsd_rr(xr, 0);
            } else {
                gen_expr(cg, arg);
                x_movq_xmm_gpr(xr, RAX);
            }
            continue;
        }
        if (unmodified && is_reg_scalar_type(ps->type) && cg->num_free_callee > 0) {
            int r = cg->free_callee_regs[--cg->num_free_callee];
            param_reg[i] = r;
            if (is_simple_expr(arg)) {
                gen_simple_into_reg(arg, r);
            } else {
                gen_expr(cg, arg);
                x_mov_rr(1, r, RAX);
            }
            continue;
        }
        int target_slot = delta + ps->slot;
        if (ps->type->kind == TY_SLICE || ps->type == &ty_str) {
            gen_collection_ptr_len(cg, arg);
            x_store(RBP, slot_disp(target_slot), RAX);
            x_store(RBP, slot_disp(target_slot) + 8, RDX);
        } else {
            gen_expr(cg, arg);
            x_store(RBP, slot_disp(target_slot), RAX);
        }
    }

    // 2. Shift `callee` parameter & local slots by `+delta` (or bind aliased/constant/register parameters).
    for (int i = 0; i < nargs; i++) {
        Symbol *ps = callee->list.items[i]->sym;
        Node *arg  = n->list.items[i];
        bool unmodified = !node_modifies_or_addrs_sym(callee->body, ps);
        if (const_aliased[i]) {
            ps->is_const_alias = true;
            ps->cval   = arg->is_const ? arg->cval : arg->sym->cval;
            ps->fval   = arg->is_const ? arg->fval : arg->sym->fval;
            ps->hw_reg = -1;
            ps->xmm_reg = -1;
            ps->alias_of = NULL;
            ps->known_nonneg = false;
        } else if (aliased[i]) {
            Symbol *as = arg->sym;
            ps->slot           = as->slot;
            ps->hw_reg         = as->hw_reg;
            ps->xmm_reg        = as->xmm_reg;
            ps->alias_of       = as->alias_of ? as->alias_of : as;
            ps->known_nonneg   = as->known_nonneg || is_nonneg_expr(arg);
            ps->is_const_alias = as->is_const_alias;
            ps->cval           = as->cval;
            ps->fval           = as->fval;
        } else if (param_xmm[i] >= 0) {
            ps->slot           += delta;
            ps->hw_reg          = -1;
            ps->xmm_reg         = param_xmm[i];
            ps->alias_of        = NULL;
            ps->known_nonneg    = false;
            ps->is_const_alias  = false;
        } else if (param_reg[i] >= 0) {
            ps->slot           += delta;
            ps->hw_reg          = param_reg[i];
            ps->xmm_reg         = -1;
            ps->alias_of        = NULL;
            ps->known_nonneg    = is_nonneg_expr(arg);
            ps->is_const_alias  = false;
        } else {
            ps->slot           += delta;
            ps->hw_reg          = -1;
            ps->xmm_reg         = -1;
            ps->alias_of        = NULL;
            ps->known_nonneg    = unmodified && is_nonneg_expr(arg);
            ps->is_const_alias  = false;
        }
    }
    mark_addr_taken_syms(callee->body);
    shift_node_slots(cg, callee->body, delta);

    // 3. Emit `callee->body` inline.
    cg->inline_stack[cg->inline_depth++] = callee;
    if (callee->body->list.len == 1 && callee->body->list.items[0]->kind == N_RETURN) {
        Node *ret_expr = callee->body->list.items[0]->lhs;
        if (ret_expr) {
            if (callee->type == &ty_str || callee->type->kind == TY_SLICE) {
                gen_collection_ptr_len(cg, ret_expr);
            } else {
                gen_expr(cg, ret_expr);
            }
        }
    } else {
        int saved_epilogue = cg->cur_epilogue;
        Type *saved_ret_type = cg->cur_ret_type;
        Node *saved_last_top = cg->last_top_stmt;
        Node *saved_top_block = cg->cur_top_block;
        int saved_cold_base = cg->cold_stub_base;
        int inline_end = x_label();
        cg->cur_epilogue = inline_end;
        cg->cur_ret_type = callee->type;
        cg->cur_top_block = callee->body;
        cg->cold_stub_base = cg->num_cold_ret_stubs;
        cg->last_top_stmt = (callee->body->list.len > 0)
            ? callee->body->list.items[callee->body->list.len - 1]
            : NULL;
        gen_block(cg, callee->body);
        emit_cold_ret_stubs(cg, !(cg->last_top_stmt && cg->last_top_stmt->kind == N_RETURN));
        x_bind(inline_end);
        cg->cur_epilogue = saved_epilogue;
        cg->cur_ret_type = saved_ret_type;
        cg->last_top_stmt = saved_last_top;
        cg->cur_top_block = saved_top_block;
        cg->cold_stub_base = saved_cold_base;
    }
    cg->inline_depth--;

    // 4. Restore `callee` slots and release temporary frame space.
    shift_node_slots(NULL, callee->body, -delta);
    for (int i = 0; i < nargs; i++) {
        Symbol *ps = callee->list.items[i]->sym;
        ps->slot           = orig_slot[i];
        ps->hw_reg         = orig_hw[i];
        ps->xmm_reg        = orig_xmm[i];
        ps->alias_of       = orig_alias[i];
        ps->known_nonneg   = orig_nonneg[i];
        ps->is_const_alias = orig_const[i];
        ps->cval           = orig_cval[i];
        ps->fval           = orig_fval[i];
    }
    free(orig_slot);
    free(orig_hw);
    free(orig_xmm);
    free(orig_alias);
    free(orig_nonneg);
    free(orig_const);
    free(orig_cval);
    free(orig_fval);
    free(aliased);
    free(const_aliased);
    free(param_reg);
    free(param_xmm);
    cg->num_free_callee = saved_free_callee;
    cg->num_free_xmm    = saved_free_xmm;
    cg->temp_depth -= callee->num_slots;
}

// ---------------------------------------------------------------------------
// Live-range graph-coloring callee-saved register allocator
// (GPR: RBX, R12, R14, R15, RDI, RSI, R13; XMM: XMM6..XMM15)
// ---------------------------------------------------------------------------

typedef struct {
    Symbol *sym;
    int start;
    int end;
    bool defer_live;
} LiveVar;

typedef VEC(LiveVar) LiveVec;

static int find_or_add_live(LiveVec *locals, Symbol *s, int tick) {
    if (!s || s->is_global) return -1;
    if (s->kind != SYM_VAR && s->kind != SYM_PARAM) return -1;
    for (int i = 0; i < locals->len; i++) {
        if (locals->items[i].sym == s) return i;
    }
    s->addr_taken   = false;
    s->use_score    = 0;
    s->hw_reg       = -1;
    s->xmm_reg      = -1;
    s->alias_of     = NULL;
    s->known_nonneg = false;
    LiveVar lv = {s, tick, tick, false};
    vec_push(*locals, lv);
    return locals->len - 1;
}

static void touch_live(LiveVec *locals, Symbol *s, int delta, int *tick, bool in_defer) {
    if (!s || s->is_global) return;
    if (s->kind != SYM_VAR && s->kind != SYM_PARAM) return;
    (*tick)++;
    int idx = find_or_add_live(locals, s, *tick);
    if (idx < 0) return;
    if (s->use_score < 100000000) {
        s->use_score += delta;
    }
    if (*tick > locals->items[idx].end) {
        locals->items[idx].end = *tick;
    }
    if (in_defer) {
        locals->items[idx].defer_live = true;
    }
}

static void extend_loop_lives(LiveVec *locals, int loop_start, int loop_end) {
    for (int i = 0; i < locals->len; i++) {
        if (locals->items[i].start < loop_start && locals->items[i].end >= loop_start) {
            if (loop_end > locals->items[i].end) {
                locals->items[i].end = loop_end;
            }
        }
    }
}

static void scan_node_vars(LiveVec *locals, Node *n, int weight, int *tick, bool in_defer) {
    if (!n) return;
    int loop_w = (weight < 100000) ? weight * 8 : weight;

    switch (n->kind) {
    case N_ADDR: {
        Node *base = n->lhs;
        while (base && (base->kind == N_FIELD || base->kind == N_INDEX)) {
            base = base->lhs;
        }
        if (base && base->kind == N_IDENT && base->sym) {
            (*tick)++;
            int idx = find_or_add_live(locals, base->sym, *tick);
            base->sym->addr_taken = true;
            if (idx >= 0 && *tick > locals->items[idx].end) locals->items[idx].end = *tick;
            if (idx >= 0 && in_defer) locals->items[idx].defer_live = true;
        }
        scan_node_vars(locals, n->lhs, weight, tick, in_defer);
        return;
    }
    case N_IDENT:
        touch_live(locals, n->sym, weight, tick, in_defer);
        return;
    case N_VAR: {
        // Record declaration BEFORE scanning rhs so `var y = f(x)` makes y interfere with x.
        (*tick)++;
        int idx = find_or_add_live(locals, n->sym, *tick);
        if (idx >= 0 && in_defer) locals->items[idx].defer_live = true;
        if (n->rhs) {
            scan_node_vars(locals, n->rhs, weight, tick, in_defer);
            touch_live(locals, n->sym, weight, tick, in_defer);
        }
        return;
    }
    case N_ASSIGN:
        scan_node_vars(locals, n->lhs, weight, tick, in_defer);
        scan_node_vars(locals, n->rhs, weight, tick, in_defer);
        if (n->sym) {
            touch_live(locals, n->sym, (n->op == T_ASSIGN ? 1 : 2) * weight, tick, in_defer);
        }
        return;
    case N_DEFER:
        scan_node_vars(locals, n->body, weight, tick, true);
        return;
    case N_MATCH_ARM: {
        if (n->sym) {
            (*tick)++;
            int idx = find_or_add_live(locals, n->sym, *tick);
            if (idx >= 0 && in_defer) locals->items[idx].defer_live = true;
            touch_live(locals, n->sym, weight, tick, in_defer);
        }
        for (int i = 0; i < n->list.len; i++) {
            scan_node_vars(locals, n->list.items[i], weight, tick, in_defer);
        }
        scan_node_vars(locals, n->body, weight, tick, in_defer);
        return;
    }
    case N_CALL: {
        int arg_w = (n->sym && !n->sym->is_extern && n->sym->decl && n->sym->decl->body) ? weight * 2 : weight;
        scan_node_vars(locals, n->lhs, weight, tick, in_defer);
        for (int i = 0; i < n->list.len; i++) {
            scan_node_vars(locals, n->list.items[i], arg_w, tick, in_defer);
        }
        return;
    }
    case N_LOOP_INF: {
        int lstart = *tick + 1;
        scan_node_vars(locals, n->body, loop_w, tick, in_defer);
        extend_loop_lives(locals, lstart, *tick);
        return;
    }
    case N_LOOP_COND: {
        int lstart = *tick + 1;
        scan_node_vars(locals, n->cond, loop_w, tick, in_defer);
        scan_node_vars(locals, n->body, loop_w, tick, in_defer);
        extend_loop_lives(locals, lstart, *tick);
        return;
    }
    case N_LOOP_RANGE: {
        scan_node_vars(locals, n->lo, weight, tick, in_defer);
        scan_node_vars(locals, n->by, weight, tick, in_defer);
        int lstart = *tick + 1;
        scan_node_vars(locals, n->hi, loop_w, tick, in_defer);
        touch_live(locals, n->sym, 2 * loop_w, tick, in_defer);
        scan_node_vars(locals, n->body, loop_w, tick, in_defer);
        // Loop var is also updated & compared at l_cont.
        touch_live(locals, n->sym, 0, tick, in_defer);
        extend_loop_lives(locals, lstart, *tick);
        return;
    }
    case N_LOOP_ITER: {
        scan_node_vars(locals, n->lhs, weight, tick, in_defer);
        int lstart = *tick + 1;
        touch_live(locals, n->sym, loop_w, tick, in_defer);
        if (n->sym2) touch_live(locals, n->sym2, loop_w, tick, in_defer);
        scan_node_vars(locals, n->body, loop_w, tick, in_defer);
        touch_live(locals, n->sym, 0, tick, in_defer);
        if (n->sym2) touch_live(locals, n->sym2, 0, tick, in_defer);
        extend_loop_lives(locals, lstart, *tick);
        return;
    }
    case N_LOOP_C: {
        scan_node_vars(locals, n->init, weight, tick, in_defer);
        int lstart = *tick + 1;
        scan_node_vars(locals, n->cond, loop_w, tick, in_defer);
        scan_node_vars(locals, n->body, loop_w, tick, in_defer);
        scan_node_vars(locals, n->step, loop_w, tick, in_defer);
        extend_loop_lives(locals, lstart, *tick);
        return;
    }
    default:
        scan_node_vars(locals, n->lhs, weight, tick, in_defer);
        scan_node_vars(locals, n->rhs, weight, tick, in_defer);
        scan_node_vars(locals, n->cond, weight, tick, in_defer);
        scan_node_vars(locals, n->body, weight, tick, in_defer);
        scan_node_vars(locals, n->els, weight, tick, in_defer);
        scan_node_vars(locals, n->lo, weight, tick, in_defer);
        scan_node_vars(locals, n->hi, weight, tick, in_defer);
        for (int i = 0; i < n->list.len; i++) {
            scan_node_vars(locals, n->list.items[i], weight, tick, in_defer);
        }
        return;
    }
}

static bool lives_overlap(LiveVar a, LiveVar b) {
    return a.start <= b.end && b.start <= a.end;
}

static int alloc_fn_regs(Node *fn, int out_regs[7], int out_xmms[10], int *out_num_xmm) {
    // Put R13 last so base-register SIB addressing avoids mandatory disp8=0 encoding.
    static const int callee_regs[7]  = {RBX, R12, R14, R15, RDI, RSI, R13};
    static const int callee_xmms[10] = {XMM6, XMM7, XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15};

    LiveVec locals = {0};
    for (int i = 0; i < fn->list.len; i++) {
        find_or_add_live(&locals, fn->list.items[i]->sym, 0);
    }
    int tick = 1;
    scan_node_vars(&locals, fn->body, 1, &tick, false);
    for (int i = 0; i < locals.len; i++) {
        if (locals.items[i].defer_live) {
            locals.items[i].end = tick + 1;
        }
    }

    // Build sorted candidate index lists by descending use_score.
    int nloc = locals.len;
    int *order = nloc ? xmalloc((size_t)nloc * sizeof(int)) : NULL;
    for (int i = 0; i < nloc; i++) order[i] = i;
    for (int i = 1; i < nloc; i++) {
        int key = order[i];
        int kscore = locals.items[key].sym->use_score;
        int j = i - 1;
        while (j >= 0 && locals.items[order[j]].sym->use_score < kscore) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    // Greedy graph coloring for f64 XMM registers (XMM6..XMM15).
    bool used_xmm[10] = {0};
    for (int oi = 0; oi < nloc; oi++) {
        int idx = order[oi];
        Symbol *s = locals.items[idx].sym;
        if (s->addr_taken || s->use_score < 2 || s->type != &ty_f64) continue;
        for (int k = 0; k < 10; k++) {
            int reg = callee_xmms[k];
            bool conflict = false;
            for (int j = 0; j < nloc; j++) {
                if (locals.items[j].sym->xmm_reg == reg &&
                    lives_overlap(locals.items[idx], locals.items[j])) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                s->xmm_reg = reg;
                used_xmm[k] = true;
                break;
            }
        }
    }
    int nxmm = 0;
    for (int k = 0; k < 10; k++) {
        if (used_xmm[k]) out_xmms[nxmm++] = callee_xmms[k];
    }
    *out_num_xmm = nxmm;

    // Greedy graph coloring for GPRs (RBX, R12, R14, R15, RDI, RSI, R13).
    bool used_gpr[7] = {0};
    for (int oi = 0; oi < nloc; oi++) {
        int idx = order[oi];
        Symbol *s = locals.items[idx].sym;
        if (s->xmm_reg >= 0 || s->addr_taken || s->use_score < 2) continue;
        Type *t = s->type;
        if (!t || (t->kind != TY_INT && !(t->kind == TY_ENUM && !t->is_tagged) &&
                   t->kind != TY_BOOL && t->kind != TY_FLOAT && t->kind != TY_PTR &&
                   t->kind != TY_FN &&
                   t->kind != TY_SLICE && t != &ty_str)) continue;
        for (int k = 0; k < 7; k++) {
            int reg = callee_regs[k];
            bool conflict = false;
            for (int j = 0; j < nloc; j++) {
                if (locals.items[j].sym->hw_reg == reg &&
                    lives_overlap(locals.items[idx], locals.items[j])) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                s->hw_reg = reg;
                used_gpr[k] = true;
                break;
            }
        }
    }
    int n_alloc = 0;
    for (int k = 0; k < 7; k++) {
        if (used_gpr[k]) out_regs[n_alloc++] = callee_regs[k];
    }

    free(order);
    free(locals.items);
    return n_alloc;
}

static void count_callee_reg_demand(Node *n, int depth, int *gprs, int *xmms) {
    if (!n || depth > 2) return;
    if (n->kind == N_VAR && n->sym && is_reg_scalar_type(n->sym->type)) {
        if (n->sym->type == &ty_f64) (*xmms)++;
        else                         (*gprs)++;
    } else if (n->kind == N_LOOP_RANGE) {
        (*gprs) += 2; // loop var + optional end reg
    } else if (n->kind == N_CALL && n->sym && !n->sym->is_extern && n->sym->decl && n->sym->decl->body && depth < 2) {
        Node *callee = n->sym->decl;
        for (int i = 0; i < callee->list.len; i++) {
            Symbol *ps = callee->list.items[i]->sym;
            if (ps && is_reg_scalar_type(ps->type)) {
                if (ps->type == &ty_f64) (*xmms)++;
                else                     (*gprs)++;
            }
        }
        count_callee_reg_demand(callee->body, depth + 1, gprs, xmms);
    }
    count_callee_reg_demand(n->lhs, depth, gprs, xmms);
    count_callee_reg_demand(n->rhs, depth, gprs, xmms);
    count_callee_reg_demand(n->cond, depth, gprs, xmms);
    count_callee_reg_demand(n->body, depth, gprs, xmms);
    count_callee_reg_demand(n->els, depth, gprs, xmms);
    count_callee_reg_demand(n->lo, depth, gprs, xmms);
    count_callee_reg_demand(n->hi, depth, gprs, xmms);
    count_callee_reg_demand(n->by, depth, gprs, xmms);
    count_callee_reg_demand(n->init, depth, gprs, xmms);
    count_callee_reg_demand(n->step, depth, gprs, xmms);
    for (int i = 0; i < n->list.len; i++) {
        count_callee_reg_demand(n->list.items[i], depth, gprs, xmms);
    }
}

static void scan_extra_reg_demand(CG *cg, Node *n, int range_depth, int *max_gpr, int *max_xmm) {
    if (!n) return;
    if (n->kind == N_LOOP_RANGE) {
        int rd = range_depth + 1;
        if (rd > *max_gpr) *max_gpr = rd;
        scan_extra_reg_demand(cg, n->lo, range_depth, max_gpr, max_xmm);
        scan_extra_reg_demand(cg, n->hi, range_depth, max_gpr, max_xmm);
        scan_extra_reg_demand(cg, n->by, range_depth, max_gpr, max_xmm);
        scan_extra_reg_demand(cg, n->body, rd, max_gpr, max_xmm);
        return;
    }
    if (n->kind == N_CALL && n->sym && !n->sym->is_extern && can_inline_fn(cg, n->sym->decl)) {
        Node *callee = n->sym->decl;
        int cgpr = range_depth;
        int cxmm = 0;
        for (int i = 0; i < callee->list.len; i++) {
            Symbol *ps = callee->list.items[i]->sym;
            if (ps && is_reg_scalar_type(ps->type)) {
                if (ps->type == &ty_f64) cxmm++;
                else                     cgpr++;
            }
        }
        count_callee_reg_demand(callee->body, 1, &cgpr, &cxmm);
        if (cgpr > *max_gpr) *max_gpr = cgpr;
        if (cxmm > *max_xmm) *max_xmm = cxmm;
    }
    scan_extra_reg_demand(cg, n->lhs, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->rhs, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->cond, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->body, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->els, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->lo, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->hi, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->by, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->init, range_depth, max_gpr, max_xmm);
    scan_extra_reg_demand(cg, n->step, range_depth, max_gpr, max_xmm);
    for (int i = 0; i < n->list.len; i++) {
        scan_extra_reg_demand(cg, n->list.items[i], range_depth, max_gpr, max_xmm);
    }
}

static void gen_fn(CG *cg, Node *fn) {
    static const int callee_regs[7]  = {RBX, R12, R14, R15, RDI, RSI, R13};
    static const int callee_xmms[10] = {XMM6, XMM7, XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15};
    int saved_regs[7];
    int saved_xmms[10];
    int num_saved_xmm = 0;
    int num_saved = alloc_fn_regs(fn, saved_regs, saved_xmms, &num_saved_xmm);

    cg->cur_fn = fn;
    cg->inline_depth = 0;
    cg->scratch_depth = 0;
    cg->num_free_callee = 0;
    cg->num_free_xmm = 0;

    int extra_gpr = 0, extra_xmm = 0;
    scan_extra_reg_demand(cg, fn->body, 0, &extra_gpr, &extra_xmm);
    if (num_saved < 7 && extra_gpr > 0) {
        int want = num_saved + extra_gpr;
        if (want > 7) want = 7;
        for (int k = num_saved; k < want; k++) {
            saved_regs[k] = callee_regs[k];
            cg->free_callee_regs[cg->num_free_callee++] = callee_regs[k];
        }
        num_saved = want;
    }
    if (num_saved_xmm < 10 && extra_xmm > 0) {
        int want = num_saved_xmm + extra_xmm;
        if (want > 10) want = 10;
        for (int k = num_saved_xmm; k < want; k++) {
            saved_xmms[k] = callee_xmms[k];
            cg->free_xmm_regs[cg->num_free_xmm++] = callee_xmms[k];
        }
        num_saved_xmm = want;
    }

    x_bind(fn->sym->label);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    uint32_t patch = x_sub_rsp_patchable();

    cg->last_top_stmt = (fn->body && fn->body->list.len > 0)
        ? fn->body->list.items[fn->body->list.len - 1]
        : NULL;
    cg->cur_top_block = fn->body;
    cg->cur_epilogue = x_label();
    cg->cur_ret_type = fn->type;
    cg->cur_ret_ptr_slot = fn->slot_start;
    cg->base_slots = fn->num_slots + num_saved + num_saved_xmm * 2;
    cg->temp_depth = 0;
    cg->max_temp_depth = 0;
    cg->max_out_stack_args = 0;
    cg->defers.len = 0;
    cg->loop_depth = 0;
    cg->num_cold_ret_stubs = 0;
    cg->cold_stub_base = 0;
    cg->num_hoisted_fconst = 0;
    cg->xmm_eval_limit = 5;
    cg->no_ovf_inc_sym = NULL;

    // Save allocated non-volatile GPRs (RBX, R12..R15, RDI, RSI) and XMMs (XMM6..XMM13).
    for (int k = 0; k < num_saved; k++) {
        x_store(RBP, slot_disp(fn->num_slots + 1 + k), saved_regs[k]);
    }
    for (int k = 0; k < num_saved_xmm; k++) {
        x_movups_store(RBP, slot_disp(fn->num_slots + num_saved + 2 * (k + 1)), saved_xmms[k]);
    }

    // If this function returns a struct or tagged union by value, save the caller's return buffer pointer (in R10).
    if (is_aggregate_type(fn->type)) {
        x_store(RBP, slot_disp(fn->slot_start), R10);
    }

    // Move incoming parameters into their allocated registers or stack slots
    // (Microsoft x64 ABI: RCX, RDX, R8, R9, then [RBP+48+...]).
    static const int arg_regs[4] = {RCX, RDX, R8, R9};
    for (int i = 0; i < fn->list.len; i++) {
        Symbol *ps = fn->list.items[i]->sym;
        if (ps->xmm_reg >= 0 && i >= 4) {
            x_load_sd(ps->xmm_reg, RBP, 48 + (i - 4) * 8);
            continue;
        }
        int reg = RAX;
        if (i < 4) {
            reg = arg_regs[i];
        } else {
            x_load(RAX, RBP, 48 + (i - 4) * 8);
        }
        if (ps->type->kind == TY_SLICE || ps->type == &ty_str) {
            // Parameter register holds pointer to 16-byte `{ptr, len}` descriptor.
            x_load(R10, reg, 0);
            x_load(R11, reg, 8);
            if (ps->hw_reg >= 0) x_mov_rr(1, ps->hw_reg, R10);
            x_store(RBP, slot_disp(ps->slot), R10);
            x_store(RBP, slot_disp(ps->slot) + 8, R11);
        } else {
            store_var(ps, reg);
        }
    }

    gen_block(cg, fn->body);
    cg->cur_top_block = NULL;
    emit_cold_ret_stubs(cg, !(cg->last_top_stmt && cg->last_top_stmt->kind == N_RETURN));

    x_bind(cg->cur_epilogue);
    for (int k = 0; k < num_saved_xmm; k++) {
        x_movups_load(saved_xmms[k], RBP, slot_disp(fn->num_slots + num_saved + 2 * (k + 1)));
    }
    for (int k = 0; k < num_saved; k++) {
        x_load(saved_regs[k], RBP, slot_disp(fn->num_slots + 1 + k));
    }
    x_leave();
    x_ret();

    // Frame size: local slots + saved callee-saved reg slots + expression temp slots +
    // 32-byte shadow space + outgoing stack arguments, rounded up to 16 bytes.
    int total_locals = (cg->base_slots + cg->max_temp_depth) * 8;
    int out_area = 32 + cg->max_out_stack_args * 8;
    int frame = total_locals + out_area;
    if (frame % 16 != 0) frame += 16 - (frame % 16);
    buf_put_u32(&A.code, patch, (uint32_t)frame);

    // Reset register/alias metadata on parameters and locals so subsequent inlining starts clean.
    for (int i = 0; i < fn->list.len; i++) {
        Symbol *ps = fn->list.items[i]->sym;
        ps->hw_reg = -1;
        ps->xmm_reg = -1;
        ps->alias_of = NULL;
        ps->known_nonneg = false;
        ps->is_const_alias = false;
    }
    shift_node_slots(NULL, fn->body, 0);
}

// ---------------------------------------------------------------------------
// Built-in Windows x64 runtime routines (no CRT, only kernel32.dll)
// ---------------------------------------------------------------------------

static void emit_print_nl_wrapper(CG *cg, int nl_lbl, int raw_lbl) {
    x_bind(nl_lbl);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 32);
    x_call(raw_lbl);
    x_call(cg->rt_print_nl);
    x_leave();
    x_ret();
}

static void emit_runtime(CG *cg) {
    cg->rt_write          = x_label();
    cg->rt_print_nl       = x_label();
    cg->rt_print_i64      = x_label();
    cg->rt_print_i64_raw  = x_label();
    cg->rt_print_u64      = x_label();
    cg->rt_print_u64_raw  = x_label();
    cg->rt_print_f64      = x_label();
    cg->rt_print_f64_raw  = x_label();
    cg->rt_print_bool     = x_label();
    cg->rt_print_bool_raw = x_label();
    cg->rt_print_str      = x_label();
    cg->rt_str_eq         = x_label();
    cg->rt_trap           = x_label();

    // rt_write(rcx = buf, rdx = len): writes to cached stdout handle.
    x_bind(cg->rt_write);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 64);
    x_store(RBP, -8, RCX);   // buf
    x_store(RBP, -16, RDX);  // len
    x_load_rip(RCX, SEC_DATA, cg->stdout_off);
    x_load(RDX, RBP, -8);
    x_load(R8, RBP, -16);
    x_lea(R9, RBP, -24);     // &bytes_written
    x_mov_ri(RAX, 0);
    x_store(RSP, 32, RAX);   // lpOverlapped = NULL
    x_call_import(IMP_WRITEFILE);
    x_leave();
    x_ret();

    // rt_print_nl(): writes '\n'.
    uint32_t s_nl = add_string(cg, "\n", 1);
    x_bind(cg->rt_print_nl);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 32);
    x_lea_rip(RCX, SEC_RDATA, s_nl);
    x_mov_ri(RDX, 1);
    x_call(cg->rt_write);
    x_leave();
    x_ret();

    // rt_print_u64_raw(rcx = unsigned 64-bit value): formats into stack buffer (no '\n').
    x_bind(cg->rt_print_u64_raw);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 64);
    x_mov_rr(1, RAX, RCX);
    x_mov_rr(1, R8, RBP);
    x_mov_ri(R9, 10);
    int u_loop = x_label();
    x_bind(u_loop);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_mov_ri(RDX, 0);
    x_f7(6, 1, R9);          // div r9: RAX = quot, RDX = rem
    x_alu_ri(ALU_ADD, 0, RDX, '0');
    x_store8(R8, 0, RDX);
    x_test_rr(1, RAX, RAX);
    x_jcc(CC_NE, u_loop);
    x_mov_rr(1, RCX, R8);
    x_mov_rr(1, RDX, RBP);
    x_alu_rr(ALU_SUB, 1, RDX, R8);
    x_call(cg->rt_write);
    x_leave();
    x_ret();
    emit_print_nl_wrapper(cg, cg->rt_print_u64, cg->rt_print_u64_raw);

    // rt_print_i64_raw(rcx = signed 64-bit value): formats into stack buffer (no '\n').
    x_bind(cg->rt_print_i64_raw);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 64);
    x_mov_rr(1, RAX, RCX);
    x_mov_ri(R10, 0);        // sign flag
    x_test_rr(1, RAX, RAX);
    int pos_lbl = x_label();
    x_jcc(CC_NS, pos_lbl);
    x_f7(3, 1, RAX);         // neg rax (works for INT64_MIN in unsigned arithmetic)
    x_mov_ri(R10, 1);
    x_bind(pos_lbl);
    x_mov_rr(1, R8, RBP);
    x_mov_ri(R9, 10);
    int s_loop = x_label();
    x_bind(s_loop);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_mov_ri(RDX, 0);
    x_f7(6, 1, R9);
    x_alu_ri(ALU_ADD, 0, RDX, '0');
    x_store8(R8, 0, RDX);
    x_test_rr(1, RAX, RAX);
    x_jcc(CC_NE, s_loop);
    x_test_rr(1, R10, R10);
    int no_minus = x_label();
    x_jcc(CC_E, no_minus);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_store8_imm(R8, 0, '-');
    x_bind(no_minus);
    x_mov_rr(1, RCX, R8);
    x_mov_rr(1, RDX, RBP);
    x_alu_rr(ALU_SUB, 1, RDX, R8);
    x_call(cg->rt_write);
    x_leave();
    x_ret();
    emit_print_nl_wrapper(cg, cg->rt_print_i64, cg->rt_print_i64_raw);

    // rt_print_f64_raw(rcx = f64 IEEE-754 bits):
    // Formats with 6 decimal digits (rounded to nearest millionth), trimming trailing
    // zeros up to at least 1 digit after '.', e.g. `3.141593`, `2.5`, `-0.25`.
    x_bind(cg->rt_print_f64_raw);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 64);
    x_mov_rr(1, RAX, RCX);
    x_mov_ri(R10, 0);        // sign flag
    x_test_rr(1, RAX, RAX);  // bit 63 = IEEE-754 sign bit
    int f_pos = x_label();
    x_jcc(CC_NS, f_pos);
    x_mov_ri(RCX, 1ULL << 63);
    x_alu_rr(ALU_XOR, 1, RAX, RCX); // clear sign bit -> abs(x)
    x_mov_ri(R10, 1);
    x_bind(f_pos);

    // Multiply abs(x) by 1,000,000 and add 0.5 for rounding, then cvttsd2si -> RAX.
    x_movq_xmm_gpr(0, RAX);
    uint64_t scale_bits = fval_bits(1000000.0, &ty_f64);
    uint64_t half_bits  = fval_bits(0.5, &ty_f64);
    x_mov_ri(RCX, scale_bits);
    x_movq_xmm_gpr(1, RCX);
    x_sse_sd(0x59, 0, 1);    // mulsd xmm0, 1e6
    x_mov_ri(RCX, half_bits);
    x_movq_xmm_gpr(1, RCX);
    x_sse_sd(0x58, 0, 1);    // addsd xmm0, 0.5
    x_cvttsd2si(RAX, 0);     // RAX = integer millionths

    // Split RAX into integer part (RAX / 1_000_000) and fractional part (RAX % 1_000_000).
    x_mov_ri(RDX, 0);
    x_mov_ri(R9, 1000000);
    x_f7(6, 1, R9);          // RAX = int_part, RDX = frac_part (0..999999)
    x_mov_rr(1, R11, RAX);   // save int_part in R11
    x_mov_rr(1, RAX, RDX);   // RAX = frac_part

    x_mov_rr(1, R8, RBP);
    x_mov_ri(R9, 10);

    // Strip trailing zeros from frac_part (keeping at least 1 fractional digit).
    x_mov_ri(RCX, 6);        // number of fractional digits remaining
    int strip_loop = x_label(), strip_done = x_label();
    x_bind(strip_loop);
    x_alu_ri(ALU_CMP, 1, RCX, 1);
    x_jcc(CC_LE, strip_done);
    x_mov_ri(RDX, 0);
    x_f7(6, 1, R9);          // RAX = quot, RDX = rem
    x_test_rr(1, RDX, RDX);
    int not_zero = x_label();
    x_jcc(CC_NE, not_zero);
    x_alu_ri(ALU_SUB, 1, RCX, 1);
    x_jmp(strip_loop);
    x_bind(not_zero);
    // Restore RAX = RAX * 10 + RDX
    x_imul_rr(1, RAX, R9);
    x_alu_rr(ALU_ADD, 1, RAX, RDX);
    x_bind(strip_done);

    // Emit the `RCX` fractional digits.
    int frac_loop = x_label();
    x_bind(frac_loop);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_mov_ri(RDX, 0);
    x_f7(6, 1, R9);
    x_alu_ri(ALU_ADD, 0, RDX, '0');
    x_store8(R8, 0, RDX);
    x_alu_ri(ALU_SUB, 1, RCX, 1);
    x_jcc(CC_NE, frac_loop);

    // Emit '.'
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_store8_imm(R8, 0, '.');

    // Emit integer part from R11.
    x_mov_rr(1, RAX, R11);
    int fi_loop = x_label();
    x_bind(fi_loop);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_mov_ri(RDX, 0);
    x_f7(6, 1, R9);
    x_alu_ri(ALU_ADD, 0, RDX, '0');
    x_store8(R8, 0, RDX);
    x_test_rr(1, RAX, RAX);
    x_jcc(CC_NE, fi_loop);

    x_test_rr(1, R10, R10);
    int f_no_minus = x_label();
    x_jcc(CC_E, f_no_minus);
    x_alu_ri(ALU_SUB, 1, R8, 1);
    x_store8_imm(R8, 0, '-');
    x_bind(f_no_minus);
    x_mov_rr(1, RCX, R8);
    x_mov_rr(1, RDX, RBP);
    x_alu_rr(ALU_SUB, 1, RDX, R8);
    x_call(cg->rt_write);
    x_leave();
    x_ret();
    emit_print_nl_wrapper(cg, cg->rt_print_f64, cg->rt_print_f64_raw);

    // rt_print_bool_raw(rcx = 0 or 1).
    uint32_t s_true_raw  = add_string(cg, "true", 4);
    uint32_t s_false_raw = add_string(cg, "false", 5);
    x_bind(cg->rt_print_bool_raw);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 32);
    int is_false = x_label(), b_done = x_label();
    x_test_rr(0, RCX, RCX);
    x_jcc(CC_E, is_false);
    x_lea_rip(RCX, SEC_RDATA, s_true_raw);
    x_mov_ri(RDX, 4);
    x_jmp(b_done);
    x_bind(is_false);
    x_lea_rip(RCX, SEC_RDATA, s_false_raw);
    x_mov_ri(RDX, 5);
    x_bind(b_done);
    x_call(cg->rt_write);
    x_leave();
    x_ret();
    emit_print_nl_wrapper(cg, cg->rt_print_bool, cg->rt_print_bool_raw);

    // rt_print_str(rcx = ptr, rdx = len): writes string followed by '\n'.
    emit_print_nl_wrapper(cg, cg->rt_print_str, cg->rt_write);

    // rt_str_eq(rcx = ptr1, rdx = len1, r8 = ptr2, r9 = len2) -> rax = 1 if equal, 0 otherwise.
    x_bind(cg->rt_str_eq);
    int seq_true = x_label(), seq_false = x_label(), seq_qloop = x_label(), seq_loop = x_label();
    x_alu_rr(ALU_CMP, 1, RDX, R9);
    x_jcc(CC_NE, seq_false);
    x_alu_rr(ALU_CMP, 1, RCX, R8);
    x_jcc(CC_E, seq_true);
    x_bind(seq_qloop);
    x_alu_ri(ALU_CMP, 1, RDX, 8);
    x_jcc(CC_B, seq_loop);
    x_load(RAX, RCX, 0);
    x_alu_rm(ALU_CMP, 1, RAX, R8, 0);
    x_jcc(CC_NE, seq_false);
    x_alu_ri(ALU_ADD, 1, RCX, 8);
    x_alu_ri(ALU_ADD, 1, R8, 8);
    x_alu_ri(ALU_SUB, 1, RDX, 8);
    x_jmp(seq_qloop);
    x_bind(seq_loop);
    x_test_rr(1, RDX, RDX);
    x_jcc(CC_E, seq_true);
    x_load_sized(RAX, RCX, 0, 1, false);
    x_load_sized(R10, R8, 0, 1, false);
    x_alu_rr(ALU_CMP, 0, RAX, R10);
    x_jcc(CC_NE, seq_false);
    x_alu_ri(ALU_ADD, 1, RCX, 1);
    x_alu_ri(ALU_ADD, 1, R8, 1);
    x_alu_ri(ALU_SUB, 1, RDX, 1);
    x_jmp(seq_loop);
    x_bind(seq_true);
    x_mov_ri(RAX, 1);
    x_ret();
    x_bind(seq_false);
    x_mov_ri(RAX, 0);
    x_ret();

    // rt_trap(rcx = msg_ptr, rdx = msg_len): writes message to stderr and exits with 101.
    x_bind(cg->rt_trap);
    x_push(RBP);
    x_mov_rr(1, RBP, RSP);
    x_alu_ri(ALU_SUB, 1, RSP, 64);
    x_store(RBP, -8, RCX);
    x_store(RBP, -16, RDX);
    x_mov_ri(RCX, (uint64_t)(uint32_t)-12); // STD_ERROR_HANDLE
    x_call_import(IMP_GETSTDHANDLE);
    x_mov_rr(1, RCX, RAX);
    x_load(RDX, RBP, -8);
    x_load(R8, RBP, -16);
    x_lea(R9, RBP, -24);
    x_mov_ri(RAX, 0);
    x_store(RSP, 32, RAX);
    x_call_import(IMP_WRITEFILE);
    x_mov_ri(RCX, 101);
    x_call_import(IMP_EXITPROCESS);
}

Image codegen(Program *prog, bool release) {
    A = (Asm){0};
    CG cg = {0};
    cg.release = release;

    // Layout .data: [0..8) = stdout handle, [8..16) = CPUID AVX2 flag, followed by global variables.
    cg.stdout_off = 0;
    buf_u64(&cg.data, 0);
    cg.avx2_flag_off = (uint32_t)cg.data.len;
    buf_u64(&cg.data, 0);
    for (int i = 0; i < prog->globals.len; i++) {
        Symbol *g = prog->globals.items[i];
        buf_align(&cg.data, 8);
        g->data_off = (uint32_t)cg.data.len;
        if (g->type->kind == TY_ARRAY) {
            Type *elem_t = g->type->elem;
            Node *rhs = g->decl->rhs;
            int init_n = rhs ? rhs->list.len : 0;
            for (int j = 0; j < g->type->array_len; j++) {
                uint64_t v = 0;
                if (j < init_n) {
                    Node *el = rhs->list.items[j];
                    v = (elem_t->kind == TY_FLOAT) ? fval_bits(el->fval, elem_t)
                                                   : (uint64_t)(int64_t)el->cval;
                }
                if (elem_t->size == 1)      buf_u8(&cg.data, (uint8_t)v);
                else if (elem_t->size == 2) buf_u16(&cg.data, (uint16_t)v);
                else if (elem_t->size == 4) buf_u32(&cg.data, (uint32_t)v);
                else                        buf_u64(&cg.data, v);
            }
        } else if (g->type->kind == TY_STRUCT) {
            size_t base_off = cg.data.len;
            buf_zero(&cg.data, (size_t)g->type->size);
            Node *rhs = g->decl->rhs;
            if (rhs && rhs->kind == N_STRUCT_LIT) {
                for (int j = 0; j < rhs->list.len; j++) {
                    Node *fi = rhs->list.items[j];
                    uint64_t v = (fi->type->kind == TY_FLOAT)
                        ? fval_bits(fi->rhs->fval, fi->type)
                        : (uint64_t)(int64_t)fi->rhs->cval;
                    memcpy(cg.data.data + base_off + fi->field_offset, &v, (size_t)fi->type->size);
                }
            }
        } else if (g->type->kind == TY_FLOAT) {
            buf_u64(&cg.data, fval_bits(g->fval, g->type));
        } else {
            buf_u64(&cg.data, (uint64_t)(int64_t)g->cval);
        }
    }

    emit_runtime(&cg);

    for (int i = 0; i < prog->fns.len; i++) {
        prog->fns.items[i]->sym->label = x_label();
    }
    for (int i = 0; i < prog->fns.len; i++) {
        gen_fn(&cg, prog->fns.items[i]);
    }

    // Program entry point `_start`: cache stdout handle, detect AVX2, call `main()`, ExitProcess(0).
    uint32_t entry = x_here();
    x_alu_ri(ALU_SUB, 1, RSP, 40); // align stack to 16 bytes + 32-byte shadow space
    x_mov_ri(RCX, (uint64_t)(uint32_t)-11); // STD_OUTPUT_HANDLE
    x_call_import(IMP_GETSTDHANDLE);
    x_store_rip(SEC_DATA, cg.stdout_off, RAX);

    // Runtime CPUID check for OS+CPU AVX2 support -> byte at [rip + avx2_flag_off].
    int l_no_avx2 = x_label();
    x_mov_ri(RAX, 0);
    x_cpuid();
    x_alu_ri(ALU_CMP, 0, RAX, 7);
    x_jcc(CC_B, l_no_avx2);
    x_mov_ri(RAX, 1);
    x_cpuid();
    x_alu_ri(ALU_AND, 0, RCX, 0x18000000); // OSXSAVE (27) + AVX (28)
    x_alu_ri(ALU_CMP, 0, RCX, 0x18000000);
    x_jcc(CC_NE, l_no_avx2);
    x_mov_ri(RCX, 0);
    x_xgetbv();
    x_alu_ri(ALU_AND, 0, RAX, 6);          // XMM (1) + YMM (2) OS state enabled
    x_alu_ri(ALU_CMP, 0, RAX, 6);
    x_jcc(CC_NE, l_no_avx2);
    x_mov_ri(RAX, 7);
    x_mov_ri(RCX, 0);
    x_cpuid();
    x_alu_ri(ALU_AND, 0, RBX, 0x20);       // AVX2 (EBX bit 5)
    x_jcc(CC_E, l_no_avx2);
    x_mov_ri(RAX, 1);
    x_store8_rip(SEC_DATA, cg.avx2_flag_off, RAX);
    x_bind(l_no_avx2);

    x_call(prog->main_fn->label);
    x_mov_ri(RCX, 0);
    x_call_import(IMP_EXITPROCESS);

    x_resolve_labels();
    for (int i = 0; i < cg.num_jtbl_fixups; i++) {
        int tpos = x_label_pos(cg.jtbl_fixups[i].target_label);
        int bpos = x_label_pos(cg.jtbl_fixups[i].base_label);
        if (tpos < 0 || bpos < 0) die("internal error: unbound jump table label");
        buf_put_u32(&cg.strings, cg.jtbl_fixups[i].rdata_off, (uint32_t)(int32_t)(tpos - bpos));
    }
    free(cg.jtbl_fixups);

    Image img = {0};
    img.text            = A.code;
    img.strings         = cg.strings;
    img.data            = cg.data;
    img.data_size       = (uint32_t)cg.data.len;
    img.fixups          = A.rip.items;
    img.nfixups         = A.rip.len;
    img.entry           = entry;
    img.dll_imports     = prog->dll_imports;
    img.total_iat_slots = prog->total_iat_slots;
    return img;
}
