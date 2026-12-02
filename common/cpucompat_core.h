// cpucompat_core.h - portable part of the AMD-only instruction workaround (no Windows headers,
// so it can be unit-tested on Linux: tools/test_cpucompat.cpp).
//
// The Xbox Series CPU is AMD Zen 2. The game exe uses four instructions that Intel CPUs
// do not have, and each one raises ILLEGAL_INSTRUCTION (0xC000001D) on an Intel laptop:
//   CLZERO   0F 01 FC          zero the 64-byte cache line holding [rax]   (memset fast path)
//   INSERTQ  F2 [REX] 0F 78 /r len idx   SSE4a bit-field insert into the low qword
//   MONITORX 0F 01 FA / MWAITX 0F 01 FB  spin-wait hints
// The fix rewrites each site at startup into equivalent ordinary x86-64 code (a jump to a
// small stub), and keeps an exception-time emulator as a fallback for any site not patched.
#pragma once
#include <cstdint>
#include <cstring>

namespace lh::cpucompat {

struct Emitter {
    uint8_t* p;
    void b(uint8_t x) { *p++ = x; }
    void bs(const uint8_t* s, size_t n) { memcpy(p, s, n); p += n; }
    void u32(uint32_t v) { memcpy(p, &v, 4); p += 4; }
    void u64(uint64_t v) { memcpy(p, &v, 8); p += 8; }
    // E9 rel32 to an absolute target; false if out of range.
    bool jmp(const uint8_t* target) {
        int64_t rel = (int64_t)(target - (p + 5));
        if (rel != (int32_t)rel) return false;
        b(0xE9); u32((uint32_t)(int32_t)rel);
        return true;
    }
    bool jb(const uint8_t* target) {
        int64_t rel = (int64_t)(target - (p + 6));
        if (rel != (int32_t)rel) return false;
        b(0x0F); b(0x82); u32((uint32_t)(int32_t)rel);
        return true;
    }
};

inline bool is_clzero(const uint8_t* c) { return c[0] == 0x0F && c[1] == 0x01 && c[2] == 0xFC; }
inline bool is_monitorx(const uint8_t* c) { return c[0] == 0x0F && c[1] == 0x01 && c[2] == 0xFA; }
inline bool is_mwaitx(const uint8_t* c) { return c[0] == 0x0F && c[1] == 0x01 && c[2] == 0xFB; }

// Register-to-register forms only (ModRM mod == 3), 64-bit operand size (REX.W).
inline bool is_rexw(uint8_t r) { return (r & 0xF8) == 0x48; }
inline int len_add_imm8(const uint8_t* c) {  // add r64, imm8
    return is_rexw(c[0]) && c[1] == 0x83 && (c[2] & 0xF8) == 0xC0 ? 4 : 0;
}
inline int len_cmp_rr(const uint8_t* c) {  // cmp r64, r64
    return is_rexw(c[0]) && (c[1] == 0x39 || c[1] == 0x3B) && (c[2] & 0xC0) == 0xC0 ? 3 : 0;
}
inline int len_mov_rr(const uint8_t* c) {  // mov r64, r64
    return is_rexw(c[0]) && (c[1] == 0x89 || c[1] == 0x8B) && (c[2] & 0xC0) == 0xC0 ? 3 : 0;
}

// The game's memset uses CLZERO only inside tight loops of exactly these shapes:
//   A:  L: clzero; add rax,64; cmp rax,end; jb L
//   B:  L: mov rax,p; add p,64; clzero; cmp p,end; jb L
// Recognise the loop around a CLZERO at c. On success *start/*end bound the loop bytes.
inline bool find_clzero_loop(const uint8_t* c, const uint8_t** start, const uint8_t** end) {
    if (!is_clzero(c)) return false;
    const uint8_t* q = c + 3;
    // The instruction right after CLZERO must write the flags (add or cmp), so the stub's
    // own flag changes are invisible.
    int n = len_add_imm8(q);
    if (!n && !len_cmp_rr(q)) return false;
    q += n;
    n = len_cmp_rr(q);
    if (!n) return false;
    q += n;
    if (q[0] != 0x72) return false;  // jb rel8
    const uint8_t* e = q + 2;
    const uint8_t* t = e + (int8_t)q[1];
    if (t > c || c - t > 16) return false;
    // Everything between the loop head and CLZERO must be plain mov/add (position independent).
    for (const uint8_t* s = t; s < c;) {
        int k = len_mov_rr(s);
        if (!k) k = len_add_imm8(s);
        if (!k) return false;
        s += k;
        if (s > c) return false;
    }
    if (e - t < 5) return false;
    *start = t;
    *end = e;
    return true;
}

// Equivalent of CLZERO: zero the 64-byte line containing [rax]. Clobbers flags only.
inline void emit_zero_line(Emitter& e) {
    e.b(0x51);                                  // push rcx
    e.b(0x48); e.b(0x89); e.b(0xC1);            // mov rcx, rax
    e.b(0x48); e.b(0x83); e.b(0xE1); e.b(0xC0); // and rcx, -64
    for (int i = 0; i < 8; i++) {               // mov qword [rcx+8i], 0
        e.b(0x48); e.b(0xC7);
        if (i == 0) { e.b(0x01); }
        else { e.b(0x41); e.b((uint8_t)(i * 8)); }
        e.u32(0);
    }
    e.b(0x59);                                  // pop rcx
}

// Writes the replacement loop at `stub` (executable, within +-2 GB of the loop).
// Returns the stub length, or 0 on failure. *resume_offset gets the stub offset that
// corresponds to the CLZERO itself (for redirecting a thread that faulted there).
inline size_t build_clzero_stub(const uint8_t* c, uint8_t* stub, size_t* resume_offset = nullptr) {
    const uint8_t *s, *e;
    if (!find_clzero_loop(c, &s, &e)) return 0;
    Emitter em{stub};
    em.bs(s, (size_t)(c - s));
    if (resume_offset) *resume_offset = (size_t)(em.p - stub);
    emit_zero_line(em);
    em.bs(c + 3, (size_t)(e - 2 - (c + 3)));  // add/cmp after CLZERO
    if (!em.jb(stub)) return 0;
    if (!em.jmp(e)) return 0;
    return (size_t)(em.p - stub);
}

// --- INSERTQ ---------------------------------------------------------------------------
struct Insertq {
    int dst, src;      // xmm register numbers
    unsigned len, idx; // bit-field length (0 means 64) and position
    int size;          // instruction length in bytes
};

inline bool decode_insertq(const uint8_t* c, Insertq* out) {
    if (c[0] != 0xF2) return false;
    int i = 1;
    uint8_t rex = 0;
    if ((c[i] & 0xF0) == 0x40) rex = c[i++];
    if (c[i] != 0x0F || c[i + 1] != 0x78) return false;
    uint8_t m = c[i + 2];
    if ((m & 0xC0) != 0xC0) return false;
    out->dst = ((m >> 3) & 7) | ((rex & 4) ? 8 : 0);
    out->src = (m & 7) | ((rex & 1) ? 8 : 0);
    out->len = c[i + 3] & 63;
    out->idx = c[i + 4] & 63;
    out->size = i + 5;
    return true;
}

inline uint64_t insertq_mask(unsigned len) { return len == 0 ? ~0ull : ((1ull << len) - 1); }

// Reference semantics (AMD APM vol. 4): dst[idx+len-1:idx] = src[len-1:0], other low bits kept.
inline uint64_t insertq_value(uint64_t dst, uint64_t src, unsigned len, unsigned idx) {
    const uint64_t mask = insertq_mask(len);
    return (dst & ~(mask << idx)) | ((src & mask) << idx);
}

inline size_t build_insertq_stub(const uint8_t* c, uint8_t* stub) {
    Insertq q;
    if (!decode_insertq(c, &q)) return 0;
    const uint64_t mask = insertq_mask(q.len);
    Emitter e{stub};
    e.b(0x9C); e.b(0x50); e.b(0x51); e.b(0x52);                 // pushfq; push rax; push rcx; push rdx
    e.b(0x66); e.b((uint8_t)(0x48 | ((q.dst >> 3) << 2))); e.b(0x0F); e.b(0x7E);
    e.b((uint8_t)(0xC0 | ((q.dst & 7) << 3) | 0));              // movq rax, xmm<dst>
    e.b(0x66); e.b((uint8_t)(0x48 | ((q.src >> 3) << 2))); e.b(0x0F); e.b(0x7E);
    e.b((uint8_t)(0xC0 | ((q.src & 7) << 3) | 1));              // movq rcx, xmm<src>
    e.b(0x48); e.b(0xBA); e.u64(mask);                          // mov rdx, mask
    e.b(0x48); e.b(0x21); e.b(0xD1);                            // and rcx, rdx
    if (q.idx) { e.b(0x48); e.b(0xC1); e.b(0xE1); e.b((uint8_t)q.idx); }  // shl rcx, idx
    e.b(0x48); e.b(0xBA); e.u64(~(mask << q.idx));              // mov rdx, ~(mask << idx)
    e.b(0x48); e.b(0x21); e.b(0xD0);                            // and rax, rdx
    e.b(0x48); e.b(0x09); e.b(0xC8);                            // or rax, rcx
    e.b(0x66); e.b((uint8_t)(0x48 | ((q.dst >> 3) << 2))); e.b(0x0F); e.b(0x3A); e.b(0x22);
    e.b((uint8_t)(0xC0 | ((q.dst & 7) << 3) | 0)); e.b(0x00);  // pinsrq xmm<dst>, rax, 0
    e.b(0x5A); e.b(0x59); e.b(0x58); e.b(0x9D);                 // pop rdx; pop rcx; pop rax; popfq
    if (!e.jmp(c + q.size)) return 0;
    return (size_t)(e.p - stub);
}

// Overwrite a site with "jmp stub" and pad the rest of the replaced bytes with int3.
inline bool write_jump(uint8_t* site, size_t replaced, const uint8_t* stub) {
    if (replaced < 5) return false;
    Emitter e{site};
    if (!e.jmp(stub)) return false;
    while ((size_t)(e.p - site) < replaced) e.b(0xCC);
    return true;
}

}  // namespace lh::cpucompat
