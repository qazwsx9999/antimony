// x64.c - native x86-64 machine-code encoder.
#include "sb.h"

Asm A;

int x_label(void) {
    int id = A.label_pos.len;
    vec_push(A.label_pos, -1);
    return id;
}

void x_bind(int label) {
    // Peephole: eliminate an unconditional near jump directly to the immediately following label.
    if (A.fixups.len > 0) {
        LabelFixup last = A.fixups.items[A.fixups.len - 1];
        if (last.label == label && last.pos + 4 == A.code.len &&
            last.pos >= 1 && A.code.data[last.pos - 1] == 0xE9) {
            A.fixups.len--;
            A.code.len -= 5;
        }
    }
    A.label_pos.items[label] = (int)A.code.len;
}

uint32_t x_here(void) {
    return (uint32_t)A.code.len;
}

static void emit8(uint8_t b)   { buf_u8(&A.code, b); }
static void emit32(uint32_t v) { buf_u32(&A.code, v); }
static void emit64(uint64_t v) { buf_u64(&A.code, v); }

static void emit_rex(int w, int r, int x, int b) {
    uint8_t rex = 0x40 | ((w & 1) << 3) | (((r >> 3) & 1) << 2) |
                  (((x >> 3) & 1) << 1) | ((b >> 3) & 1);
    if (rex != 0x40) emit8(rex);
}

static void emit_rex_byte(int r, int b) {
    uint8_t rex = 0x40 | (((r >> 3) & 1) << 2) | ((b >> 3) & 1);
    if (rex != 0x40 || (r & 7) >= 4 || (b & 7) >= 4) emit8(rex);
}

static void modrm(int mod, int reg, int rm) {
    emit8((uint8_t)(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7)));
}

static void mem_disp(int reg, int base, int32_t disp) {
    int b = base & 7;
    if (disp == 0 && b != RBP) {
        modrm(0, reg, b);
        if (b == RSP) emit8(0x24);
    } else if (disp >= -128 && disp <= 127) {
        modrm(1, reg, b);
        if (b == RSP) emit8(0x24);
        emit8((uint8_t)(int8_t)disp);
    } else {
        modrm(2, reg, b);
        if (b == RSP) emit8(0x24);
        emit32((uint32_t)disp);
    }
}

static void mem_sib_disp(int reg, int base, int index, int scale, int32_t disp) {
    int ss = (scale == 8) ? 3 : (scale == 4) ? 2 : (scale == 2) ? 1 : 0;
    int b = base & 7;
    int x = index & 7;
    uint8_t sib = (uint8_t)((ss << 6) | (x << 3) | b);
    if (disp == 0 && b != RBP) {
        modrm(0, reg, 4);
        emit8(sib);
    } else if (disp >= -128 && disp <= 127) {
        modrm(1, reg, 4);
        emit8(sib);
        emit8((uint8_t)(int8_t)disp);
    } else {
        modrm(2, reg, 4);
        emit8(sib);
        emit32((uint32_t)disp);
    }
}

static void rip_rel(int reg, int sec, uint32_t off, int addend) {
    modrm(0, reg, 5); // [RIP + disp32]
    uint32_t pos = x_here();
    emit32(0);
    RipFixup fx = {pos, sec, off, addend};
    vec_push(A.rip, fx);
}

void x_mov_rr(int w, int dst, int src) {
    if (w && dst == src) return;
    emit_rex(w, src, 0, dst);
    emit8(0x89);
    modrm(3, src, dst);
}

void x_mov_ri(int dst, uint64_t imm) {
    if (imm == 0) {
        emit_rex(0, dst, 0, dst);
        emit8(0x31);
        modrm(3, dst, dst);
        return;
    }
    if (imm <= UINT32_MAX) {
        emit_rex(0, 0, 0, dst);
        emit8((uint8_t)(0xB8 + (dst & 7)));
        emit32((uint32_t)imm);
        return;
    }
    if ((int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
        emit_rex(1, 0, 0, dst);
        emit8(0xC7);
        modrm(3, 0, dst);
        emit32((uint32_t)(int32_t)(int64_t)imm);
        return;
    }
    emit_rex(1, 0, 0, dst);
    emit8((uint8_t)(0xB8 + (dst & 7)));
    emit64(imm);
}

void x_load(int dst, int base, int32_t disp) {
    emit_rex(1, dst, 0, base);
    emit8(0x8B);
    mem_disp(dst, base, disp);
}

void x_load_sized(int dst, int base, int32_t disp, int size, bool is_signed) {
    if (size == 8) {
        x_load(dst, base, disp);
    } else if (size == 4) {
        if (is_signed) {
            emit_rex(1, dst, 0, base);
            emit8(0x63); // movsxd r64, m32
            mem_disp(dst, base, disp);
        } else {
            emit_rex(0, dst, 0, base);
            emit8(0x8B); // mov r32, m32 (zero-extends to 64-bit)
            mem_disp(dst, base, disp);
        }
    } else if (size == 2) {
        emit_rex(1, dst, 0, base);
        emit8(0x0F);
        emit8(is_signed ? 0xBF : 0xB7); // movsx/movzx r64, m16
        mem_disp(dst, base, disp);
    } else {
        emit_rex(1, dst, 0, base);
        emit8(0x0F);
        emit8(is_signed ? 0xBE : 0xB6); // movsx/movzx r64, m8
        mem_disp(dst, base, disp);
    }
}

void x_load_sib_disp_sized(int dst, int base, int index, int scale, int32_t disp, int size, bool is_signed) {
    if (size == 8) {
        emit_rex(1, dst, index, base);
        emit8(0x8B);
    } else if (size == 4) {
        emit_rex(is_signed ? 1 : 0, dst, index, base);
        emit8(is_signed ? 0x63 : 0x8B); // movsxd / mov r32, [base+index*scale+disp]
    } else if (size == 2) {
        emit_rex(1, dst, index, base);
        emit8(0x0F);
        emit8(is_signed ? 0xBF : 0xB7);
    } else {
        emit_rex(1, dst, index, base);
        emit8(0x0F);
        emit8(is_signed ? 0xBE : 0xB6);
    }
    mem_sib_disp(dst, base, index, scale, disp);
}

void x_load_sib_sized(int dst, int base, int index, int scale, int size, bool is_signed) {
    x_load_sib_disp_sized(dst, base, index, scale, 0, size, is_signed);
}

void x_store(int base, int32_t disp, int src) {
    emit_rex(1, src, 0, base);
    emit8(0x89);
    mem_disp(src, base, disp);
}

void x_store_sized(int base, int32_t disp, int src, int size) {
    if (size == 8) {
        x_store(base, disp, src);
    } else if (size == 4) {
        emit_rex(0, src, 0, base);
        emit8(0x89); // mov m32, r32
        mem_disp(src, base, disp);
    } else if (size == 2) {
        emit8(0x66); // 16-bit operand size prefix
        emit_rex(0, src, 0, base);
        emit8(0x89); // mov m16, r16
        mem_disp(src, base, disp);
    } else {
        x_store8(base, disp, src);
    }
}

void x_store_imm_sized(int base, int32_t disp, int32_t imm, int size) {
    if (size == 8) {
        emit_rex(1, 0, 0, base);
        emit8(0xC7);
        mem_disp(0, base, disp);
        emit32((uint32_t)imm);
    } else if (size == 4) {
        emit_rex(0, 0, 0, base);
        emit8(0xC7);
        mem_disp(0, base, disp);
        emit32((uint32_t)imm);
    } else if (size == 2) {
        emit8(0x66);
        emit_rex(0, 0, 0, base);
        emit8(0xC7);
        mem_disp(0, base, disp);
        buf_u16(&A.code, (uint16_t)imm);
    } else {
        x_store8_imm(base, disp, (uint8_t)imm);
    }
}

void x_store_sib_disp_sized(int base, int index, int scale, int32_t disp, int src, int size) {
    if (size == 8) {
        emit_rex(1, src, index, base);
        emit8(0x89);
    } else if (size == 4) {
        emit_rex(0, src, index, base);
        emit8(0x89);
    } else if (size == 2) {
        emit8(0x66);
        emit_rex(0, src, index, base);
        emit8(0x89);
    } else {
        uint8_t rex = 0x40 | (((src >> 3) & 1) << 2) | (((index >> 3) & 1) << 1) | ((base >> 3) & 1);
        if (rex != 0x40 || (src & 7) >= 4) emit8(rex);
        emit8(0x88);
    }
    mem_sib_disp(src, base, index, scale, disp);
}

void x_store_sib_disp_imm_sized(int base, int index, int scale, int32_t disp, int32_t imm, int size) {
    if (size == 8) {
        emit_rex(1, 0, index, base);
        emit8(0xC7);
        mem_sib_disp(0, base, index, scale, disp);
        emit32((uint32_t)imm);
    } else if (size == 4) {
        emit_rex(0, 0, index, base);
        emit8(0xC7);
        mem_sib_disp(0, base, index, scale, disp);
        emit32((uint32_t)imm);
    } else if (size == 2) {
        emit8(0x66);
        emit_rex(0, 0, index, base);
        emit8(0xC7);
        mem_sib_disp(0, base, index, scale, disp);
        buf_u16(&A.code, (uint16_t)imm);
    } else {
        emit_rex(0, 0, index, base);
        emit8(0xC6);
        mem_sib_disp(0, base, index, scale, disp);
        emit8((uint8_t)imm);
    }
}

void x_store8(int base, int32_t disp, int src) {
    emit_rex_byte(src, base);
    emit8(0x88);
    mem_disp(src, base, disp);
}

void x_store8_imm(int base, int32_t disp, uint8_t imm) {
    emit_rex(0, 0, 0, base);
    emit8(0xC6);
    mem_disp(0, base, disp);
    emit8(imm);
}

void x_load_rip(int dst, int sec, uint32_t off) {
    emit_rex(1, dst, 0, 0);
    emit8(0x8B);
    rip_rel(dst, sec, off, 0);
}

void x_store_rip(int sec, uint32_t off, int src) {
    emit_rex(1, src, 0, 0);
    emit8(0x89);
    rip_rel(src, sec, off, 0);
}

void x_lea_rip(int dst, int sec, uint32_t off) {
    emit_rex(1, dst, 0, 0);
    emit8(0x8D);
    rip_rel(dst, sec, off, 0);
}

void x_lea_label(int dst, int label) {
    emit_rex(1, dst, 0, 0);
    emit8(0x8D);
    modrm(0, dst, 5); // [RIP + disp32]
    uint32_t pos = x_here();
    emit32(0);
    LabelFixup fx = {pos, label};
    vec_push(A.fixups, fx);
}

void x_lea(int dst, int base, int32_t disp) {
    emit_rex(1, dst, 0, base);
    emit8(0x8D);
    mem_disp(dst, base, disp);
}

void x_lea_sib_disp(int dst, int base, int index, int scale, int32_t disp) {
    emit_rex(1, dst, index, base);
    emit8(0x8D);
    mem_sib_disp(dst, base, index, scale, disp);
}

void x_lea_sib(int dst, int base, int index, int scale) {
    x_lea_sib_disp(dst, base, index, scale, 0);
}

// alu: ADD=0 OR=1 AND=4 SUB=5 XOR=6 CMP=7
void x_alu_rr(int alu, int w, int dst, int src) {
    emit_rex(w, src, 0, dst);
    emit8((uint8_t)((alu << 3) | 1));
    modrm(3, src, dst);
}

void x_alu_ri(int alu, int w, int dst, int32_t imm) {
    emit_rex(w, 0, 0, dst);
    if (imm >= -128 && imm <= 127) {
        emit8(0x83);
        modrm(3, alu, dst);
        emit8((uint8_t)(int8_t)imm);
    } else {
        emit8(0x81);
        modrm(3, alu, dst);
        emit32((uint32_t)imm);
    }
}

void x_alu_rm(int alu, int w, int dst, int base, int32_t disp) {
    emit_rex(w, dst, 0, base);
    emit8((uint8_t)((alu << 3) | 3));
    mem_disp(dst, base, disp);
}

void x_alu_rm_sib_disp(int alu, int w, int dst, int base, int index, int scale, int32_t disp) {
    emit_rex(w, dst, index, base);
    emit8((uint8_t)((alu << 3) | 3));
    mem_sib_disp(dst, base, index, scale, disp);
}

void x_alu_mr(int alu, int w, int base, int32_t disp, int src) {
    emit_rex(w, src, 0, base);
    emit8((uint8_t)((alu << 3) | 1));
    mem_disp(src, base, disp);
}

void x_alu_mr_sib_disp(int alu, int w, int base, int index, int scale, int32_t disp, int src) {
    emit_rex(w, src, index, base);
    emit8((uint8_t)((alu << 3) | 1));
    mem_sib_disp(src, base, index, scale, disp);
}

void x_alu_mi(int alu, int w, int base, int32_t disp, int32_t imm) {
    emit_rex(w, 0, 0, base);
    if (imm >= -128 && imm <= 127) {
        emit8(0x83);
        mem_disp(alu, base, disp);
        emit8((uint8_t)(int8_t)imm);
    } else {
        emit8(0x81);
        mem_disp(alu, base, disp);
        emit32((uint32_t)imm);
    }
}

void x_alu_mi_sib_disp(int alu, int w, int base, int index, int scale, int32_t disp, int32_t imm) {
    emit_rex(w, 0, index, base);
    if (imm >= -128 && imm <= 127) {
        emit8(0x83);
        mem_sib_disp(alu, base, index, scale, disp);
        emit8((uint8_t)(int8_t)imm);
    } else {
        emit8(0x81);
        mem_sib_disp(alu, base, index, scale, disp);
        emit32((uint32_t)imm);
    }
}

void x_cmp_m8_imm(int base, int32_t disp, uint8_t imm) {
    emit_rex(0, 0, 0, base);
    emit8(0x80);
    mem_disp(7, base, disp);
    emit8(imm);
}

void x_cmp_sib_imm8(int base, int index, int scale, int32_t disp, uint8_t imm) {
    emit_rex(0, 0, index, base);
    emit8(0x80);
    mem_sib_disp(7, base, index, scale, disp);
    emit8(imm);
}

void x_alu_mr_rip(int alu, int sec, uint32_t off, int src) {
    emit_rex(1, src, 0, 0);
    emit8((uint8_t)((alu << 3) | 1));
    rip_rel(src, sec, off, 0);
}

void x_test_rr(int w, int a, int b) {
    emit_rex(w, b, 0, a);
    emit8(0x85);
    modrm(3, b, a);
}

void x_test_rip8(int sec, uint32_t off, uint8_t imm) {
    emit8(0xF6);
    rip_rel(0, sec, off, 1);
    emit8(imm);
}

void x_imul_rr(int w, int dst, int src) {
    emit_rex(w, dst, 0, src);
    emit8(0x0F);
    emit8(0xAF);
    modrm(3, dst, src);
}

void x_imul_rri(int w, int dst, int src, int32_t imm) {
    emit_rex(w, dst, 0, src);
    if (imm >= -128 && imm <= 127) {
        emit8(0x6B);
        modrm(3, dst, src);
        emit8((uint8_t)(int8_t)imm);
    } else {
        emit8(0x69);
        modrm(3, dst, src);
        emit32((uint32_t)imm);
    }
}

void x_f7(int ext, int w, int r) {
    emit_rex(w, 0, 0, r);
    emit8(0xF7);
    modrm(3, ext, r);
}

void x_cqo(void) { emit8(0x48); emit8(0x99); }
void x_cdq(void) { emit8(0x99); }

void x_shift_cl(int ext, int w, int r) {
    emit_rex(w, 0, 0, r);
    emit8(0xD3);
    modrm(3, ext, r);
}

void x_shift_imm(int ext, int w, int r, uint8_t imm) {
    emit_rex(w, 0, 0, r);
    emit8(0xC1);
    modrm(3, ext, r);
    emit8(imm);
}

void x_movsx8(int dst, int src) {
    uint8_t rex = 0x48 | (((dst >> 3) & 1) << 2) | ((src >> 3) & 1);
    emit8(rex);
    emit8(0x0F);
    emit8(0xBE);
    modrm(3, dst, src);
}

void x_movsx16(int dst, int src) {
    emit_rex(1, dst, 0, src);
    emit8(0x0F);
    emit8(0xBF);
    modrm(3, dst, src);
}

void x_movsxd(int dst, int src) {
    emit_rex(1, dst, 0, src);
    emit8(0x63);
    modrm(3, dst, src);
}

void x_movzx8(int dst, int src) {
    emit_rex_byte(dst, src);
    emit8(0x0F);
    emit8(0xB6);
    modrm(3, dst, src);
}

void x_movzx16(int dst, int src) {
    emit_rex(0, dst, 0, src);
    emit8(0x0F);
    emit8(0xB7);
    modrm(3, dst, src);
}

void x_setcc(int cc, int r) {
    emit_rex_byte(0, r);
    emit8(0x0F);
    emit8((uint8_t)(0x90 + cc));
    modrm(3, 0, r);
}

void x_cmovcc(int cc, int w, int dst, int src) {
    emit_rex(w, dst, 0, src);
    emit8(0x0F);
    emit8((uint8_t)(0x40 + cc));
    modrm(3, dst, src);
}

static void emit_rel32_to(int label) {
    uint32_t pos = x_here();
    emit32(0);
    LabelFixup fx = {pos, label};
    vec_push(A.fixups, fx);
}

void x_jmp(int label) {
    int target = A.label_pos.items[label];
    if (target >= 0) {
        int rel = target - (int)(A.code.len + 2);
        if (rel >= -128 && rel <= 127) {
            emit8(0xEB);
            emit8((uint8_t)(int8_t)rel);
            return;
        }
    }
    emit8(0xE9);
    emit_rel32_to(label);
}

void x_jmp_reg(int reg) {
    emit_rex(0, 0, 0, reg);
    emit8(0xFF);
    modrm(3, 4, reg);
}

int x_label_pos(int label) {
    return A.label_pos.items[label];
}

void x_jcc(int cc, int label) {
    int target = A.label_pos.items[label];
    if (target >= 0) {
        int rel = target - (int)(A.code.len + 2);
        if (rel >= -128 && rel <= 127) {
            emit8((uint8_t)(0x70 + cc));
            emit8((uint8_t)(int8_t)rel);
            return;
        }
    }
    emit8(0x0F);
    emit8((uint8_t)(0x80 + cc));
    emit_rel32_to(label);
}

void x_align_loop(int align) {
    if (align <= 1) return;
    size_t rem = A.code.len & (size_t)(align - 1);
    if (rem == 0) return;
    size_t pad = (size_t)align - rem;
    static const uint8_t n1[] = {0x90};
    static const uint8_t n2[] = {0x66, 0x90};
    static const uint8_t n3[] = {0x0F, 0x1F, 0x00};
    static const uint8_t n4[] = {0x0F, 0x1F, 0x40, 0x00};
    static const uint8_t n5[] = {0x0F, 0x1F, 0x44, 0x00, 0x00};
    static const uint8_t n6[] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    static const uint8_t n7[] = {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t n8[] = {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t n9[] = {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t *const nops[10] = {NULL, n1, n2, n3, n4, n5, n6, n7, n8, n9};
    while (pad > 0) {
        size_t chunk = pad > 9 ? 9 : pad;
        buf_bytes(&A.code, nops[chunk], chunk);
        pad -= chunk;
    }
}

void x_call(int label) {
    emit8(0xE8);
    emit_rel32_to(label);
}

void x_call_reg(int reg) {
    if (reg >= 8) emit8(0x41);
    emit8(0xFF);
    modrm(3, 2, reg);
}

void x_xchg_mr(int base, int src) {
    emit_rex(1, src, 0, base);
    emit8(0x87); // xchg [base], src (implicitly LOCKed on x86-64)
    mem_disp(src, base, 0);
}

void x_lock_xadd(int base, int src_dst) {
    emit8(0xF0); // LOCK prefix
    emit_rex(1, src_dst, 0, base);
    emit8(0x0F);
    emit8(0xC1); // lock xadd [base], src_dst
    mem_disp(src_dst, base, 0);
}

void x_lock_cmpxchg(int base, int desired_reg) {
    emit8(0xF0); // LOCK prefix
    emit_rex(1, desired_reg, 0, base);
    emit8(0x0F);
    emit8(0xB1); // lock cmpxchg [base], desired_reg (compares RAX with [base])
    mem_disp(desired_reg, base, 0);
}

void x_call_import(int imp) {
    emit8(0xFF);
    rip_rel(2, SEC_IAT, (uint32_t)imp * 8, 0);
}

void x_push(int r) {
    if (r >= 8) emit8(0x41);
    emit8((uint8_t)(0x50 + (r & 7)));
}

void x_pop(int r) {
    if (r >= 8) emit8(0x41);
    emit8((uint8_t)(0x58 + (r & 7)));
}

void x_ret(void)   { emit8(0xC3); }
void x_leave(void) { emit8(0xC9); }

uint32_t x_sub_rsp_patchable(void) {
    emit8(0x48);
    emit8(0x81);
    emit8(0xEC);
    uint32_t pos = x_here();
    emit32(0);
    return pos;
}

void x_rep_movsb(void) {
    emit8(0xF3);
    emit8(0xA4);
}

void x_rep_movsq(void) {
    emit8(0xF3);
    emit8(0x48);
    emit8(0xA5);
}

void x_rep_stosb(void) {
    emit8(0xF3);
    emit8(0xAA);
}

void x_rep_stosq(void) {
    emit8(0xF3);
    emit8(0x48);
    emit8(0xAB);
}

void x_cpuid(void) {
    emit8(0x0F);
    emit8(0xA2);
}

void x_xgetbv(void) {
    emit8(0x0F);
    emit8(0x01);
    emit8(0xD0);
}

void x_store8_rip(int sec, uint32_t off, int src) {
    emit_rex_byte(src, 0);
    emit8(0x88);
    rip_rel(src, sec, off, 0);
}

// movq xmm, gpr: 66 REX.W 0F 6E /r
void x_movq_xmm_gpr(int xmm, int gpr) {
    emit8(0x66);
    emit_rex(1, xmm, 0, gpr);
    emit8(0x0F);
    emit8(0x6E);
    modrm(3, xmm, gpr);
}

// movq gpr, xmm: 66 REX.W 0F 7E /r
void x_movq_gpr_xmm(int gpr, int xmm) {
    emit8(0x66);
    emit_rex(1, xmm, 0, gpr);
    emit8(0x0F);
    emit8(0x7E);
    modrm(3, xmm, gpr);
}

// xorpd xmm_dst, xmm_src: 66 0F 57 /r
void x_xorpd(int xmm_dst, int xmm_src) {
    emit8(0x66);
    emit_rex(0, xmm_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(0x57);
    modrm(3, xmm_dst, xmm_src);
}

// movapd xmm_dst, xmm_src: 66 0F 28 /r (breaks partial-register false dependencies & enables 0-cycle move elimination)
void x_movsd_rr(int xmm_dst, int xmm_src) {
    if (xmm_dst == xmm_src) return;
    emit8(0x66);
    emit_rex(0, xmm_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(0x28);
    modrm(3, xmm_dst, xmm_src);
}

// movsd xmm_dst, [base+disp]: F2 0F 10 /r
void x_load_sd(int xmm_dst, int base, int32_t disp) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, 0, base);
    emit8(0x0F);
    emit8(0x10);
    mem_disp(xmm_dst, base, disp);
}

// movsd [base+disp], xmm_src: F2 0F 11 /r
void x_store_sd(int base, int32_t disp, int xmm_src) {
    emit8(0xF2);
    emit_rex(0, xmm_src, 0, base);
    emit8(0x0F);
    emit8(0x11);
    mem_disp(xmm_src, base, disp);
}

// movsd xmm_dst, [rip+disp32]: F2 0F 10 /r
void x_load_sd_rip(int xmm_dst, int sec, uint32_t off) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, 0, 0);
    emit8(0x0F);
    emit8(0x10);
    rip_rel(xmm_dst, sec, off, 0);
}

// Scalar double op with RIP-relative m64 operand: F2 0F <op> /r
void x_sse_sd_rip(uint8_t op, int xmm_dst, int sec, uint32_t off) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, 0, 0);
    emit8(0x0F);
    emit8(op);
    rip_rel(xmm_dst, sec, off, 0);
}

// ucomisd xmm_a, [rip+disp32]: 66 0F 2E /r
void x_ucomisd_rip(int xmm_a, int sec, uint32_t off) {
    emit8(0x66);
    emit_rex(0, xmm_a, 0, 0);
    emit8(0x0F);
    emit8(0x2E);
    rip_rel(xmm_a, sec, off, 0);
}

// movups xmm_dst, [base+disp]: 0F 10 /r
void x_movups_load(int xmm_dst, int base, int32_t disp) {
    emit_rex(0, xmm_dst, 0, base);
    emit8(0x0F);
    emit8(0x10);
    mem_disp(xmm_dst, base, disp);
}

// movups [base+disp], xmm_src: 0F 11 /r
void x_movups_store(int base, int32_t disp, int xmm_src) {
    emit_rex(0, xmm_src, 0, base);
    emit8(0x0F);
    emit8(0x11);
    mem_disp(xmm_src, base, disp);
}

// movsd xmm_dst, [base+index*scale+disp]: F2 0F 10 /r
void x_load_sd_sib_disp(int xmm_dst, int base, int index, int scale, int32_t disp) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, index, base);
    emit8(0x0F);
    emit8(0x10);
    mem_sib_disp(xmm_dst, base, index, scale, disp);
}

// movsd [base+index*scale+disp], xmm_src: F2 0F 11 /r
void x_store_sd_sib_disp(int base, int index, int scale, int32_t disp, int xmm_src) {
    emit8(0xF2);
    emit_rex(0, xmm_src, index, base);
    emit8(0x0F);
    emit8(0x11);
    mem_sib_disp(xmm_src, base, index, scale, disp);
}

// cvtss2sd xmm_dst, xmm_src: F3 0F 5A /r
void x_cvtss2sd(int xmm_dst, int xmm_src) {
    emit8(0xF3);
    emit_rex(0, xmm_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(0x5A);
    modrm(3, xmm_dst, xmm_src);
}

// cvtsd2ss xmm_dst, xmm_src: F2 0F 5A /r
void x_cvtsd2ss(int xmm_dst, int xmm_src) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(0x5A);
    modrm(3, xmm_dst, xmm_src);
}

// cvtsi2sd xmm_dst, gpr_src (64-bit signed int -> double): F2 REX.W 0F 2A /r
// Preceded by xorpd xmm_dst, xmm_dst to break Intel partial-register false dependency.
void x_cvtsi2sd(int xmm_dst, int gpr_src) {
    x_xorpd(xmm_dst, xmm_dst);
    emit8(0xF2);
    emit_rex(1, xmm_dst, 0, gpr_src);
    emit8(0x0F);
    emit8(0x2A);
    modrm(3, xmm_dst, gpr_src);
}

// cvttsd2si gpr_dst, xmm_src (double -> 64-bit signed int, truncating): F2 REX.W 0F 2C /r
void x_cvttsd2si(int gpr_dst, int xmm_src) {
    emit8(0xF2);
    emit_rex(1, gpr_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(0x2C);
    modrm(3, gpr_dst, xmm_src);
}

// Scalar double arithmetic: F2 0F <op> /r (addsd=0x58, mulsd=0x59, subsd=0x5C, divsd=0x5E)
void x_sse_sd(uint8_t op, int xmm_dst, int xmm_src) {
    emit8(0xF2);
    emit_rex(0, xmm_dst, 0, xmm_src);
    emit8(0x0F);
    emit8(op);
    modrm(3, xmm_dst, xmm_src);
}

// ucomisd xmm_a, xmm_b: 66 0F 2E /r
void x_ucomisd(int xmm_a, int xmm_b) {
    emit8(0x66);
    emit_rex(0, xmm_a, 0, xmm_b);
    emit8(0x0F);
    emit8(0x2E);
    modrm(3, xmm_a, xmm_b);
}

// ---------------------------------------------------------------------------
// SSE2 128-bit integer vector helpers (baseline x86-64)
// ---------------------------------------------------------------------------

void x_movdqu_load(int xmm_dst, int base, int32_t disp) {
    emit8(0xF3);
    emit_rex(0, xmm_dst, 0, base);
    emit8(0x0F);
    emit8(0x6F);
    mem_disp(xmm_dst, base, disp);
}

void x_movdqu_store(int base, int32_t disp, int xmm_src) {
    emit8(0xF3);
    emit_rex(0, xmm_src, 0, base);
    emit8(0x0F);
    emit8(0x7F);
    mem_disp(xmm_src, base, disp);
}

void x_movdqu_rip(int xmm_dst, int sec, uint32_t off) {
    emit8(0xF3);
    emit_rex(0, xmm_dst, 0, 0);
    emit8(0x0F);
    emit8(0x6F);
    rip_rel(xmm_dst, sec, off, 0);
}

static void emit_sse_66_0f_rr(uint8_t op, int dst, int src) {
    emit8(0x66);
    emit_rex(0, dst, 0, src);
    emit8(0x0F);
    emit8(op);
    modrm(3, dst, src);
}

void x_movdqa_rr(int xmm_dst, int xmm_src) {
    if (xmm_dst == xmm_src) return;
    emit_sse_66_0f_rr(0x6F, xmm_dst, xmm_src);
}

void x_pxor(int xmm_dst, int xmm_src)       { emit_sse_66_0f_rr(0xEF, xmm_dst, xmm_src); }
void x_pand(int xmm_dst, int xmm_src)       { emit_sse_66_0f_rr(0xDB, xmm_dst, xmm_src); }
void x_pandn(int xmm_dst, int xmm_src)      { emit_sse_66_0f_rr(0xDF, xmm_dst, xmm_src); }
void x_por(int xmm_dst, int xmm_src)        { emit_sse_66_0f_rr(0xEB, xmm_dst, xmm_src); }
void x_paddq(int xmm_dst, int xmm_src)      { emit_sse_66_0f_rr(0xD4, xmm_dst, xmm_src); }
void x_psubq(int xmm_dst, int xmm_src)      { emit_sse_66_0f_rr(0xFB, xmm_dst, xmm_src); }
void x_pminsw(int xmm_dst, int xmm_src)     { emit_sse_66_0f_rr(0xEA, xmm_dst, xmm_src); }
void x_pmaxsw(int xmm_dst, int xmm_src)     { emit_sse_66_0f_rr(0xEE, xmm_dst, xmm_src); }
void x_pcmpgtd(int xmm_dst, int xmm_src)    { emit_sse_66_0f_rr(0x66, xmm_dst, xmm_src); }
void x_pcmpeqd(int xmm_dst, int xmm_src)    { emit_sse_66_0f_rr(0x76, xmm_dst, xmm_src); }
void x_punpcklqdq(int xmm_dst, int xmm_src) { emit_sse_66_0f_rr(0x6C, xmm_dst, xmm_src); }

void x_psllq_imm(int xmm_dst, uint8_t imm) {
    emit8(0x66);
    emit_rex(0, 0, 0, xmm_dst);
    emit8(0x0F);
    emit8(0x73);
    modrm(3, 6, xmm_dst);
    emit8(imm);
}

void x_psrlq_imm(int xmm_dst, uint8_t imm) {
    emit8(0x66);
    emit_rex(0, 0, 0, xmm_dst);
    emit8(0x0F);
    emit8(0x73);
    modrm(3, 2, xmm_dst);
    emit8(imm);
}

void x_pshufd(int xmm_dst, int xmm_src, uint8_t imm) {
    emit_sse_66_0f_rr(0x70, xmm_dst, xmm_src);
    emit8(imm);
}

// SSE2 128-bit packed double helpers
void x_addpd(int xmm_dst, int xmm_src) { emit_sse_66_0f_rr(0x58, xmm_dst, xmm_src); }
void x_mulpd(int xmm_dst, int xmm_src) { emit_sse_66_0f_rr(0x59, xmm_dst, xmm_src); }
void x_subpd(int xmm_dst, int xmm_src) { emit_sse_66_0f_rr(0x5C, xmm_dst, xmm_src); }
void x_divpd(int xmm_dst, int xmm_src) { emit_sse_66_0f_rr(0x5E, xmm_dst, xmm_src); }
void x_cmppd(int xmm_dst, int xmm_src, uint8_t pred) {
    emit_sse_66_0f_rr(0xC2, xmm_dst, xmm_src);
    emit8(pred);
}
void x_movmskpd(int gpr_dst, int xmm_src) {
    emit_sse_66_0f_rr(0x50, gpr_dst, xmm_src);
}

// ---------------------------------------------------------------------------
// AVX2 256-bit vector helpers (VEX 3-byte encoding, CPUID-guarded at runtime)
// ---------------------------------------------------------------------------

static void emit_vex3(int mm, int w, int r, int x, int b, int vvvv, int l, int pp) {
    emit8(0xC4);
    uint8_t b1 = (uint8_t)(((((r >> 3) & 1) ^ 1) << 7) |
                           ((((x >> 3) & 1) ^ 1) << 6) |
                           ((((b >> 3) & 1) ^ 1) << 5) |
                           (mm & 0x1F));
    uint8_t b2 = (uint8_t)(((w & 1) << 7) |
                           (((~vvvv) & 0x0F) << 3) |
                           ((l & 1) << 2) |
                           (pp & 3));
    emit8(b1);
    emit8(b2);
}

void x_vzeroupper(void) {
    emit8(0xC5);
    emit8(0xF8);
    emit8(0x77);
}

static void emit_vex_y_rr(int mm, uint8_t op, int dst, int s1, int s2) {
    emit_vex3(mm, 0, dst, 0, s2, s1, 1, 1);
    emit8(op);
    modrm(3, dst, s2);
}

void x_vmovapd_y(int dst, int src) {
    if (dst == src) return;
    emit_vex3(1, 0, dst, 0, src, 0, 1, 1);
    emit8(0x28);
    modrm(3, dst, src);
}

void x_vpxor_y(int dst, int s1, int s2)    { emit_vex_y_rr(1, 0xEF, dst, s1, s2); }
void x_vpand_y(int dst, int s1, int s2)    { emit_vex_y_rr(1, 0xDB, dst, s1, s2); }
void x_vpandn_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0xDF, dst, s1, s2); }
void x_vpor_y(int dst, int s1, int s2)     { emit_vex_y_rr(1, 0xEB, dst, s1, s2); }
void x_vpaddq_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0xD4, dst, s1, s2); }
void x_vpsubq_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0xFB, dst, s1, s2); }
void x_vpcmpeqd_y(int dst, int s1, int s2) { emit_vex_y_rr(1, 0x76, dst, s1, s2); }
void x_vaddpd_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0x58, dst, s1, s2); }
void x_vmulpd_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0x59, dst, s1, s2); }
void x_vsubpd_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0x5C, dst, s1, s2); }
void x_vdivpd_y(int dst, int s1, int s2)   { emit_vex_y_rr(1, 0x5E, dst, s1, s2); }
void x_vcmppd_y(int dst, int s1, int s2, uint8_t pred) {
    emit_vex_y_rr(1, 0xC2, dst, s1, s2);
    emit8(pred);
}
void x_vmovmskpd_y(int gpr_dst, int ymm_src) {
    emit_vex3(1, 0, gpr_dst, 0, ymm_src, 0, 1, 1);
    emit8(0x50);
    modrm(3, gpr_dst, ymm_src);
}
void x_vpminuw_y(int dst, int s1, int s2)  { emit_vex_y_rr(2, 0x3A, dst, s1, s2); }
void x_vpmaxuw_y(int dst, int s1, int s2)  { emit_vex_y_rr(2, 0x3E, dst, s1, s2); }
void x_vpcmpgtq_y(int dst, int s1, int s2) { emit_vex_y_rr(2, 0x37, dst, s1, s2); }

void x_vpaddq_ym(int dst, int s1, int base, int32_t disp) {
    emit_vex3(1, 0, dst, 0, base, s1, 1, 1);
    emit8(0xD4);
    mem_disp(dst, base, disp);
}

void x_vmovdqu_load_y(int dst, int base, int32_t disp) {
    emit_vex3(1, 0, dst, 0, base, 0, 1, 2);
    emit8(0x6F);
    mem_disp(dst, base, disp);
}

void x_vmovdqu_rip_y(int dst, int sec, uint32_t off) {
    emit_vex3(1, 0, dst, 0, 0, 0, 1, 2);
    emit8(0x6F);
    rip_rel(dst, sec, off, 0);
}

void x_vpbroadcastq_y(int dst, int xmm_src) {
    emit_vex3(2, 0, dst, 0, xmm_src, 0, 1, 1);
    emit8(0x59);
    modrm(3, dst, xmm_src);
}

void x_vpbroadcastq_rip_y(int dst, int sec, uint32_t off) {
    emit_vex3(2, 0, dst, 0, 0, 0, 1, 1);
    emit8(0x59);
    rip_rel(dst, sec, off, 0);
}

void x_vpsllq_imm_y(int dst, int src, uint8_t imm) {
    emit_vex3(1, 0, 0, 0, src, dst, 1, 1);
    emit8(0x73);
    modrm(3, 6, src);
    emit8(imm);
}

void x_vpsrlq_imm_y(int dst, int src, uint8_t imm) {
    emit_vex3(1, 0, 0, 0, src, dst, 1, 1);
    emit8(0x73);
    modrm(3, 2, src);
    emit8(imm);
}

void x_vpblendvb_y(int dst, int s1, int s2, int mask) {
    emit_vex3(3, 0, dst, 0, s2, s1, 1, 1);
    emit8(0x4C);
    modrm(3, dst, s2);
    emit8((uint8_t)((mask & 0x0F) << 4));
}

void x_vextracti128(int xmm_dst, int ymm_src, uint8_t imm) {
    emit_vex3(3, 0, ymm_src, 0, xmm_dst, 0, 1, 1);
    emit8(0x39);
    modrm(3, ymm_src, xmm_dst);
    emit8(imm);
}

void x_resolve_labels(void) {
    for (int i = 0; i < A.fixups.len; i++) {
        uint32_t pos = A.fixups.items[i].pos;
        int lbl = A.fixups.items[i].label;
        int target = A.label_pos.items[lbl];
        if (target < 0) die("internal error: unbound code label %d", lbl);
        int32_t rel = (int32_t)(target - (int)(pos + 4));
        buf_put_u32(&A.code, pos, (uint32_t)rel);
    }
}
