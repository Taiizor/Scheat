#ifndef SCHEAT_CODE_H
#define SCHEAT_CODE_H
#include "common.h"
/* x86: where does an address follow, and what does the next byte of the code mean? Shared by the layer that
 * removes the addresses and the model for what is left. */

/* Opcodes that are often followed by a ModRM byte and an address. 1: one-byte opcodes, 2: after 0x0f */
static inline void address_opcodes(u8 op[256]) {
    static const u8 one[] = { 0x03, 0x0b, 0x23, 0x2b, 0x33, 0x38, 0x39, 0x3a, 0x3b, 0x63, 0x80, 0x81, 0x83, 0x85, 0x88, 0x89,
                              0x8a, 0x8b, 0x8d, 0xc6, 0xc7, 0xf6, 0xff };
    static const u8 two[] = { 0x10, 0x11, 0x12, 0x16, 0x28, 0x29, 0x2e, 0x2f, 0x54, 0x57, 0x58, 0x59, 0x5c, 0x5e, 0x6e, 0x6f,
                              0x7f, 0xaf, 0xb1, 0xb6, 0xb7, 0xbe, 0xbf, 0xc1, 0xef };
    memset(op, 0, 256);
    for (size_t i = 0; i < sizeof one; i++) op[one[i]] |= 1;
    for (size_t i = 0; i < sizeof two; i++) op[two[i]] |= 2;
}

/* A light parser. It does not know all instructions; after a mistake it is soon back on track. */
enum { X_OPCODE, X_0F, X_0F3, X_VEX, X_MODRM, X_SIB, X_OFFSET, X_NUMBER };
typedef struct {
    u32 insn[5];            /* this and the last four instructions: map << 24 | opcode << 16 | ModRM << 8 | prefixes */
    u32 hash;               /* of the bytes of this instruction so far */
    u8 state, left, number; /* bytes left of this part; bytes of the number at the end */
} X86;
#define X_MODRM_FOLLOWS 128u
#define X_OPERAND 5u        /* 4 bytes, or 2 after the prefix 0x66 */
/* what follows an opcode: X_MODRM_FOLLOWS, and the number of bytes at the end */
static inline void x86_opcodes(u8 one[256], u8 two[256]) {
    static const u8 plain[] = { 0x05, 0x06, 0x07, 0x08, 0x09, 0x0b, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x77, 0xa0, 0xa1, 0xa2, 0xa8, 0xa9, 0xaa };
    static const u8 number[] = { 0x70, 0x71, 0x72, 0x73, 0xa4, 0xac, 0xba, 0xc2, 0xc4, 0xc5, 0xc6 };
    for (u32 i = 0; i < 256; i++) {
        const u32 low = i & 7;
        u32 v = 0;
        if (i < 0x40) v = low < 4 ? X_MODRM_FOLLOWS : low == 4 ? 1 : low == 5 ? X_OPERAND : 0;
        else if (i == 0x62 || i == 0x63 || (i >= 0x84 && i < 0x90) || (i >= 0xd0 && i < 0xd4) || (i >= 0xd8 && i < 0xe0) || (i >= 0xf6 && i < 0xf8) || i >= 0xfe) v = X_MODRM_FOLLOWS;
        else if (i == 0x6b || i == 0x80 || i == 0x82 || i == 0x83 || i == 0xc0 || i == 0xc1 || i == 0xc6) v = X_MODRM_FOLLOWS | 1;
        else if (i == 0x69 || i == 0x81 || i == 0xc7) v = X_MODRM_FOLLOWS | X_OPERAND;
        else if (i == 0x68 || i == 0xa9 || (i >= 0xb8 && i < 0xc0)) v = X_OPERAND;
        else if (i == 0x6a || (i >= 0x70 && i < 0x80) || i == 0xa8 || (i >= 0xb0 && i < 0xb8) || i == 0xcd || (i >= 0xe0 && i < 0xe8) || i == 0xeb) v = 1;
        else if (i >= 0xa0 && i < 0xa4) v = 4;
        else if (i == 0xc2) v = 2;
        else if (i == 0xc8) v = 3;
        one[i] = (u8)v;
        two[i] = (i >= 0x80 && i < 0x90) || (i >= 0xc8 && i < 0xd0) ? 0 : X_MODRM_FOLLOWS;
    }
    for (size_t i = 0; i < sizeof plain; i++) two[plain[i]] = 0;
    for (size_t i = 0; i < sizeof number; i++) two[number[i]] |= 1;
}
static inline void x86_rest(X86 *x) { /* ModRM, SIB and offset are complete */
    x->left = x->number;
    x->state = X_NUMBER;
    if (x->left) return;
    for (int i = 4; i; i--) x->insn[i] = x->insn[i - 1];
    x->insn[0] = x->hash = 0;
    x->state = X_OPCODE;
}
static inline void x86_opcode(X86 *x, u32 b, u32 follows) {
    const u32 k = follows & 7;
    x->insn[0] |= b << 16;
    x->number = (u8)(k == X_OPERAND ? (x->insn[0] & 1 ? 2 : 4) : k);
    if (follows & X_MODRM_FOLLOWS) x->state = X_MODRM;
    else x86_rest(x);
}
/* b: the next byte, which comes after q and p */
static inline void x86_next(X86 *x, u32 q, u32 p, u32 b, int x64, const u8 one[256], const u8 two[256], const u8 address[256]) {
    x->hash = (x->hash + b + 1) * 0x2F0B4C47u;
    u32 *const in = &x->insn[0];
    switch (x->state) {
    case X_OPCODE:
        if (b == 0x66) { *in |= 1; return; }
        if (b == 0xf2 || b == 0xf3) { *in |= b == 0xf2 ? 2 : 4; return; }
        if (b == 0xf0 || b == 0x2e || b == 0x3e || b == 0x26 || b == 0x36 || b == 0x64 || b == 0x65) return;
        if (x64 && (b & 0xf0) == 0x40) { *in = (*in & 7) | (b & 15) << 3 | 128; return; } /* REX */
        if (b == 0x0f) { x->state = X_0F; return; }
        if (x64 && (b == 0xc4 || b == 0xc5)) { x->state = X_VEX; x->left = b == 0xc4 ? 2 : 1; return; }
        x86_opcode(x, b, one[b]);
        if (x64 && b >= 0xb8 && b < 0xc0 && *in & 64) x->left = 8; /* the only long number */
        return;
    case X_VEX:
        if (--x->left) return;
        *in |= 4u << 24;
        x->state = X_0F;
        return;
    case X_0F:
        if (*in >> 24) { x86_opcode(x, b, two[b] | X_MODRM_FOLLOWS); return; }
        if (b == 0x38 || b == 0x3a) { *in |= (b == 0x38 ? 2u : 3u) << 24; x->state = X_0F3; return; }
        *in |= 1u << 24;
        x86_opcode(x, b, two[b]);
        return;
    case X_0F3:
        x86_opcode(x, b, X_MODRM_FOLLOWS | (*in >> 24 == 3));
        return;
    case X_MODRM: {
        const u32 mod = b >> 6, rm = b & 7;
        *in |= b << 8;
        if ((*in >> 17) == 0xf6 >> 1 && !(b >> 4 & 3)) x->number = (u8)(!(*in >> 16 & 1) ? 1 : *in & 1 ? 2 : 4); /* TEST */
        x->left = mod == 1 ? 1 : mod == 2 ? 4 : 0;
        if (!mod && rm == 5) x->left = x64 && address[p] & (q == 0x0f ? 3 : 1) ? 0 : 4; /* 0: it was removed */
        if (mod != 3 && rm == 4) { x->state = X_SIB; return; }
        break;
    }
    case X_SIB:
        if ((*in & 0xc000) == 0 && (b & 7) == 5) x->left = 4;
        break;
    case X_OFFSET:
        x->left--;
        break;
    default:
        if (--x->left) return;
        x->number = 0;
        x86_rest(x);
        return;
    }
    if (x->left) x->state = X_OFFSET;
    else x86_rest(x);
}
#endif
